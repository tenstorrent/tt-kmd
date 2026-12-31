// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Host-to-device DMA on Blackhole's HDMA read channel 1. Firmware keeps
// channel 0 for its own DMA messages.
//
// The engine runs in linked-list mode. Its list lives in host memory that the
// driver allocates, and the engine reads it through a 2M TLB window pointed at
// the chip's own PCIe tile, at NOC address (0 << 58) | IOVA, which bypasses the
// outbound iATU. Data goes out through BH_DMA_DATA_TLBS more 2M windows, each
// bound to one region: an endpoint plus a 2M-aligned address range.
//
// Only host-to-device transfers are implemented. Requests from every fd share one
// FIFO. The first one on it runs as one or
// more chains, each touching as many regions as there are data windows. The
// engine's stop or abort MSI ends a chain, and the handler starts the next.

#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/msi.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "blackhole.h"
#include "blackhole_dma.h"
#include "chardev_private.h"
#include "memory.h"

// One element of the engine's linked list (DesignWare HDMA v0 layout).
struct bh_hdma_lli {
	__le32 control;
	__le32 size;
	__le64 sar;
	__le64 dar;
} __packed;

#define LLI_CB	BIT(0)	// Cycle bit: the engine runs an element only if it matches its CCS

// Most data elements in a chain. The handler builds chains, so this also
// bounds the time it takes.
#define BH_DMA_CHAIN_LEN 1024

// Room for a full chain plus the element that ends it. A coherent buffer is
// aligned to its size when that is a power of two, so the list never crosses a
// 2M boundary and one window covers it.
#define BH_DMA_LIST_SIZE SZ_32K

static_assert((BH_DMA_CHAIN_LEN + 1) * sizeof(struct bh_hdma_lli) <= BH_DMA_LIST_SIZE);

#define DMA_WINDOW_SIZE SZ_2M
#define DMA_WINDOW_MASK ((u64)DMA_WINDOW_SIZE - 1)

// Engine (AXI) address of 2M window i.
#define TLB_2M_AXI_ADDR(i) ((u64)(i) * DMA_WINDOW_SIZE)

// HDMA read channel 1 registers, in BAR2.
#define HDMA_RDCH1		0x300
#define HDMA_EN			0x00
#define HDMA_DOORBELL		0x04
#define HDMA_ELEM_PF		0x08
#define HDMA_LLP_LOW		0x10
#define HDMA_LLP_HIGH		0x14
#define HDMA_CYCLE_SYNC		0x18
#define HDMA_CONTROL1		0x34
#define HDMA_CH_STAT		0x80
#define HDMA_INT_STAT		0x84
#define HDMA_INT_SETUP		0x88
#define HDMA_INT_CLEAR		0x8C
#define HDMA_MSI_STOP_LOW	0x90
#define HDMA_MSI_STOP_HIGH	0x94
#define HDMA_MSI_ABORT_LOW	0xA0
#define HDMA_MSI_ABORT_HIGH	0xA4
#define HDMA_MSI_MSGD		0xA8

#define HDMA_EN_ENABLE		BIT(0)
#define HDMA_DOORBELL_START	BIT(0)
#define HDMA_DOORBELL_STOP	BIT(1)
#define HDMA_CYCLE_SYNC_CB	BIT(0)
#define HDMA_CYCLE_SYNC_CCS	BIT(1)
#define HDMA_CONTROL1_LLEN	BIT(0)
#define HDMA_CH_STAT_MASK	GENMASK(1, 0)
#define HDMA_CH_STAT_RUNNING	1
#define HDMA_INT_STOP		BIT(0)
#define HDMA_INT_ABORT		BIT(2)
#define HDMA_INT_ALL		(HDMA_INT_STOP | BIT(1) | HDMA_INT_ABORT)
// Bits 0-2 mask the local interrupt pin, which isn't ours. Stop and abort
// must also be enabled locally (LSIE, LAIE) for INT_STAT to latch them.
#define HDMA_INT_SETUP_MASK_LOCAL	GENMASK(2, 0)
#define HDMA_INT_SETUP_RSIE	BIT(3)	// MSI on stop
#define HDMA_INT_SETUP_LSIE	BIT(4)
#define HDMA_INT_SETUP_RAIE	BIT(5)	// MSI on abort
#define HDMA_INT_SETUP_LAIE	BIT(6)
#define HDMA_INT_SETUP_VALUE	(HDMA_INT_SETUP_MASK_LOCAL | HDMA_INT_SETUP_RSIE | HDMA_INT_SETUP_LSIE | \
				 HDMA_INT_SETUP_RAIE | HDMA_INT_SETUP_LAIE)

// Read channel 0's PF_DEPTH, which firmware sets, is the prefetch depth of
// every read channel: channel i owns PF_DEPTH + 1 of the engine's 16 prefetch
// entries, starting at entry i * (PF_DEPTH + 1). The driver only reads it.
#define HDMA_RDCH0_QOS		0x13C
#define HDMA_QOS_PF_DEPTH	GENMASK(25, 16)
#define HDMA_PF_ENTRIES		16
#define HDMA_CHANNEL		1

// How long to wait for the channel to stop. Giving up costs the whole chip its
// DMA until a reset, so wait longer than the 50 ms that PCIe's default completion
// timeout can take to fail a read the engine has outstanding.
#define HDMA_STOP_TIMEOUT_MS	100

// Timeout for one chain: 2 s plus 1 ms per MiB. A chain is at most 2 GiB, so
// at most about 4 s. The slowest link, Gen5 x1, takes about 0.3 ms per MiB.
#define DMA_TIMEOUT_BASE_MS	2000

// Allocated by the submitting ioctl, which frees it once done completes.
struct bh_dma_request {
	struct list_head node;		// In bh_dma.queue; empty once the request has ended
	struct chardev_private *priv;
	struct completion done;
	int result;			// Set before done completes
	bool cancelled;			// Start no more chains
	u32 next;			// First descriptor not entirely in a chain yet
	u32 offset;			// Bytes of it that are
	u32 count;
	struct tenstorrent_dma_desc descs[];
};

static void __iomem *hdma_reg(struct blackhole_device *bh, u32 reg)
{
	return bh->bar2_mapping + HDMA_RDCH1 + reg;
}

static void hdma_write(struct blackhole_device *bh, u32 reg, u32 value)
{
	iowrite32(value, hdma_reg(bh, reg));
}

static u32 hdma_read(struct blackhole_device *bh, u32 reg)
{
	return ioread32(hdma_reg(bh, reg));
}

// Make a channel that isn't running ready for the next chain.
static void hdma_setup_channel(struct blackhole_device *bh)
{
	hdma_write(bh, HDMA_EN, 0);
	hdma_write(bh, HDMA_INT_CLEAR, HDMA_INT_ALL);
	hdma_write(bh, HDMA_EN, HDMA_EN_ENABLE);
	// List elements the engine reads ahead. More than channel 0's PF_DEPTH
	// overruns the channel's prefetch entries and hangs it.
	hdma_write(bh, HDMA_ELEM_PF, bh->dma.pf_depth);
	hdma_write(bh, HDMA_INT_SETUP, HDMA_INT_SETUP_VALUE);
	hdma_write(bh, HDMA_CONTROL1, HDMA_CONTROL1_LLEN);
}

// Returns 0 if the channel has stopped, -EBUSY if it is running, or -EIO if the
// chip didn't answer, which says nothing about the engine.
static int hdma_check_stopped(struct blackhole_device *bh)
{
	u32 status = hdma_read(bh, HDMA_CH_STAT);

	if (status == U32_MAX)
		return -EIO;

	return FIELD_GET(HDMA_CH_STAT_MASK, status) == HDMA_CH_STAT_RUNNING ? -EBUSY : 0;
}

// Wait for a channel that has been told to stop. Returns false if it doesn't, or
// at once if the chip doesn't answer. Sleeps.
static bool hdma_wait_stopped(struct blackhole_device *bh)
{
	ktime_t end = ktime_add_ms(ktime_get(), HDMA_STOP_TIMEOUT_MS);

	for (;;) {
		bool expired = ktime_after(ktime_get(), end);
		int r = hdma_check_stopped(bh);

		if (r != -EBUSY)
			return r == 0;
		if (expired)
			return false;

		usleep_range(50, 100);
	}
}

// Set up the channel and the list window if DMA is off: before the first transfer,
// and again after anything that may have reset the chip or changed its
// firmware. Caller holds reset_rwsem, on an fd with DMA enabled.
static int dma_turn_on(struct blackhole_device *bh)
{
	struct tenstorrent_device *tt_dev = &bh->tt;
	struct bh_dma *dma = &bh->dma;
	struct tenstorrent_noc_tlb_config config = { 0 };
	unsigned int list_tlb = bh->dma_tlbs[BH_DMA_DATA_TLBS];
	u32 pf_depth;
	u32 pcie_x;
	bool enabled;
	bool stuck;
	int ret;

	lockdep_assert_held(&tt_dev->chardev_mutex);

	spin_lock_irq(&dma->lock);
	enabled = dma->enabled;
	stuck = dma->stuck;
	spin_unlock_irq(&dma->lock);

	if (enabled)
		return 0;

	if (stuck)
		return -ENXIO;

	if (!blackhole_dma_supported(bh))
		return -EOPNOTSUPP;

	// Channel 1 has prefetch entries only if two channels' worth fit.
	pf_depth = FIELD_GET(HDMA_QOS_PF_DEPTH, ioread32(bh->bar2_mapping + HDMA_RDCH0_QOS));
	if ((HDMA_CHANNEL + 1) * (pf_depth + 1) > HDMA_PF_ENTRIES) {
		dev_warn_ratelimited(&tt_dev->pdev->dev, "HDMA PF_DEPTH %u leaves channel %u no prefetch entries\n",
				     pf_depth, HDMA_CHANNEL);
		return -ENXIO;
	}
	dma->pf_depth = pf_depth;

	// Never reprogram a channel that is running, or one that can't be read.
	if (hdma_check_stopped(bh) != 0)
		return -ENXIO;

	if (!blackhole_detect_pcie_noc_x(bh, &pcie_x))
		return -ENXIO;

	if (!dma->list) {
		dma->list = tenstorrent_dma_alloc_coherent(&tt_dev->pdev->dev, BH_DMA_LIST_SIZE,
							   &dma->list_iova, &dma->list_pages);
		if (!dma->list)
			return -ENOMEM;
	}

	// The list window reaches host memory at its IOVA, bypassing the iATU.
	config.addr = dma->list_iova & ~DMA_WINDOW_MASK;
	config.x_end = pcie_x;
	config.y_end = 0;
	ret = blackhole_configure_tlb_2M(bh, list_tlb, &config);
	if (ret)
		return ret;
	dma->list_axi = TLB_2M_AXI_ADDR(list_tlb) + (dma->list_iova & DMA_WINDOW_MASK);

	hdma_setup_channel(bh);

	spin_lock_irq(&dma->lock);
	dma->enabled = true;
	spin_unlock_irq(&dma->lock);

	return 0;
}

// Turn as much of a request as fits into the next chain: in order, until the
// data windows or the list run out. Points the windows at the regions it
// touches. Returns the size of the chain in bytes.
static u64 dma_build_chain_locked(struct blackhole_device *bh, struct bh_dma_request *req)
{
	struct tenstorrent_noc_tlb_config region[BH_DMA_DATA_TLBS];
	struct bh_hdma_lli *list = bh->dma.list;
	u32 nregions = 0;
	u64 bytes = 0;
	u32 n, r;

	for (n = 0; n < BH_DMA_CHAIN_LEN && req->next < req->count; n++) {
		const struct tenstorrent_dma_desc *d = &req->descs[req->next];
		u64 addr = d->noc_addr + req->offset;
		u64 base = addr & ~DMA_WINDOW_MASK;
		u32 offset = addr & DMA_WINDOW_MASK;
		u32 size = min_t(u32, d->size - req->offset, DMA_WINDOW_SIZE - offset);

		for (r = 0; r < nregions; r++) {
			if (region[r].addr == base && region[r].x_end == d->x &&
			    region[r].y_end == d->y && region[r].noc == d->noc)
				break;
		}

		if (r == nregions) {
			if (r == BH_DMA_DATA_TLBS)
				break;

			// As user space's DMA window: relaxed ordering on the
			// unicast-write static VC. Can't fail: base is aligned.
			region[r] = (struct tenstorrent_noc_tlb_config) {
				.addr = base,
				.x_end = d->x,
				.y_end = d->y,
				.noc = d->noc,
				.static_vc = 1,
			};
			blackhole_configure_tlb_2M(bh, bh->dma_tlbs[r], &region[r]);
			nregions++;
		}

		list[n].control = cpu_to_le32(LLI_CB);
		list[n].size = cpu_to_le32(size);
		list[n].sar = cpu_to_le64(d->host_addr + req->offset);
		list[n].dar = cpu_to_le64(TLB_2M_AXI_ADDR(bh->dma_tlbs[r]) + offset);
		bytes += size;

		req->offset += size;
		if (req->offset == d->size) {
			req->next++;
			req->offset = 0;
		}
	}

	// The element after the last one has a cycle bit that doesn't match, so
	// the engine stops there and raises the stop MSI.
	memset(&list[n], 0, sizeof(*list));

	// The engine, not the CPU, uses the windows, so make sure their
	// configuration has landed before it can start.
	ioread32(bh->tlb_regs);

	return bytes;
}

// Run the next chain of the first request on the queue, if there is one.
static void dma_start_locked(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;
	struct msi_msg msg;
	unsigned long timeout;
	u64 bytes;

	lockdep_assert_held(&dma->lock);

	if (!dma->enabled)
		return;

	req = list_first_entry_or_null(&dma->queue, struct bh_dma_request, node);
	if (!req)
		return;

	bytes = dma_build_chain_locked(bh, req);

	// The MSI's address and data can change with its affinity, so take
	// them fresh. If firmware's MSIs on a shared vector complete such a move
	// while the chain runs, the chain's own MSI can get lost; dma_work() then
	// finds it finished. Multi-message MSI puts the vector in the low data bits.
	get_cached_msi_msg(bh->tt.irq_base, &msg);

	hdma_write(bh, HDMA_MSI_STOP_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_STOP_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_ABORT_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_ABORT_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_MSGD, msg.data | blackhole_dma_vector(bh));

	hdma_write(bh, HDMA_LLP_LOW, lower_32_bits(dma->list_axi));
	hdma_write(bh, HDMA_LLP_HIGH, upper_32_bits(dma->list_axi));
	hdma_write(bh, HDMA_CYCLE_SYNC, HDMA_CYCLE_SYNC_CCS | HDMA_CYCLE_SYNC_CB);

	// The list must be in memory before the doorbell.
	dma_wmb();
	hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_START);

	dma->running = true;
	timeout = msecs_to_jiffies(DMA_TIMEOUT_BASE_MS + DIV_ROUND_UP_ULL(bytes, SZ_1M));
	dma->deadline = jiffies + timeout;
	mod_delayed_work(system_wq, &dma->work, timeout);
}

// The submitter may free req as soon as this returns.
static void dma_end_request_locked(struct bh_dma_request *req, int result)
{
	list_del_init(&req->node);
	req->result = result;

	// The engine is done with the sources, so the fd may unpin them once its
	// ioctl returns.
	atomic_dec(&req->priv->dma_inflight);
	complete(&req->done);
}

// End every request on the queue. None has started: no chain is running.
static void dma_fail_queued_locked(struct bh_dma *dma, int result)
{
	struct bh_dma_request *req, *tmp;

	lockdep_assert_held(&dma->lock);

	list_for_each_entry_safe(req, tmp, &dma->queue, node)
		dma_end_request_locked(req, result);
}

// End the request whose chain has stopped, starting the next one first so that
// the engine doesn't wait for the wakeup.
static void dma_next_request_locked(struct blackhole_device *bh, int result)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req = list_first_entry(&dma->queue, struct bh_dma_request, node);

	dma->running = false;
	list_del_init(&req->node);
	dma_start_locked(bh);
	dma_end_request_locked(req, result);
}

// The running chain is done: go on with the request, or with the next one.
static void dma_finish_chain_locked(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req = list_first_entry(&dma->queue, struct bh_dma_request, node);

	if (req->next == req->count) {
		dma_next_request_locked(bh, 0);
	} else if (req->cancelled) {
		dma_next_request_locked(bh, -EINTR);
	} else {
		dma->running = false;
		dma_start_locked(bh);
	}
}

// Tell the engine to stop the running chain, to end its request with result. From
// here until dma_finish_stop(), the interrupt handler leaves the channel alone.
static void dma_stop_locked(struct blackhole_device *bh, int result, bool reachable)
{
	struct bh_dma *dma = &bh->dma;

	lockdep_assert_held(&dma->lock);

	dma->stopping = true;
	dma->stop_result = result;
	if (reachable)
		hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_STOP);
}

// End the request whose chain dma_stop_locked() stopped. If the channel did stop,
// go on with the next one; otherwise turn DMA off.
static void dma_finish_stop(struct blackhole_device *bh, bool stopped)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;

	spin_lock_irq(&dma->lock);

	dma->stopping = false;

	if (stopped) {
		if (dma->enabled)
			hdma_setup_channel(bh);
	} else {
		dev_err(&bh->tt.pdev->dev, "DMA channel won't stop; DMA is off until the device is reset\n");
		dma->enabled = false;
		dma->stuck = true;

		// The engine may still be reading this request's sources. The
		// extra count keeps the fd's memory in place, even across
		// close(), until bh_dma_recover() or removal.
		req = list_first_entry(&dma->queue, struct bh_dma_request, node);
		atomic_inc(&req->priv->dma_inflight);
	}

	dma_next_request_locked(bh, dma->stop_result);

	if (!stopped)
		dma_fail_queued_locked(dma, -ENXIO);

	spin_unlock_irq(&dma->lock);
}

// Act on the interrupt status of a chain that isn't being stopped. Returns false
// if it is still running.
static bool dma_handle_status_locked(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	u32 status = hdma_read(bh, HDMA_INT_STAT);

	if (!(status & (HDMA_INT_STOP | HDMA_INT_ABORT)))
		return false;

	hdma_write(bh, HDMA_INT_CLEAR, status);

	if (status & HDMA_INT_ABORT) {
		dev_warn_ratelimited(&bh->tt.pdev->dev, "DMA aborted (status 0x%x)\n", status);
		dma_stop_locked(bh, -EIO, true);
		mod_delayed_work(system_wq, &dma->work, 0);
	} else {
		dma_finish_chain_locked(bh);
	}

	if (!dma->running)
		cancel_delayed_work(&dma->work);

	return true;
}

// From the MSI handler.
void bh_dma_interrupt(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	unsigned long flags;

	// Interrupts are on before bh_dma_init() has set up the lock.
	if (!READ_ONCE(dma->enabled))
		return;

	spin_lock_irqsave(&dma->lock, flags);
	if (dma->running && !dma->stopping)
		dma_handle_status_locked(bh);
	spin_unlock_irqrestore(&dma->lock, flags);
}

// Runs when a chain is out of time, and to finish stopping one.
static void dma_work(struct work_struct *work)
{
	struct bh_dma *dma = container_of(to_delayed_work(work), struct bh_dma, work);
	struct blackhole_device *bh = container_of(dma, struct blackhole_device, dma);
	unsigned long now = jiffies;

	spin_lock_irq(&dma->lock);

	if (!dma->running)
		goto out;

	if (!dma->stopping) {
		// The work was armed for an earlier chain; wait for this one's
		// deadline.
		if (time_before(now, dma->deadline)) {
			mod_delayed_work(system_wq, &dma->work, dma->deadline - now);
			goto out;
		}

		// The chain may have ended with its MSI lost on the way.
		if (dma_handle_status_locked(bh))
			goto out;

		dev_warn_ratelimited(&bh->tt.pdev->dev, "DMA timed out (channel status 0x%x)\n",
				     hdma_read(bh, HDMA_CH_STAT));
		dma_stop_locked(bh, -ETIMEDOUT, true);
	}

	spin_unlock_irq(&dma->lock);

	dma_finish_stop(bh, hdma_wait_stopped(bh));
	return;

out:
	spin_unlock_irq(&dma->lock);
}

// Give up on a request whose submitter is being killed. A chain that is running
// is left to finish, which the timeout bounds; no other is started.
static void dma_cancel(struct bh_dma *dma, struct bh_dma_request *req)
{
	spin_lock_irq(&dma->lock);

	if (!list_empty(&req->node)) {
		if (dma->running && list_first_entry(&dma->queue, struct bh_dma_request, node) == req)
			req->cancelled = true;
		else
			dma_end_request_locked(req, -EINTR);
	}

	spin_unlock_irq(&dma->lock);
}

static bool dma_desc_valid(const struct tenstorrent_dma_desc *d)
{
	u64 end;

	return d->size != 0 && d->x <= 63 && d->y <= 63 && d->noc <= 1 &&
	       !memchr_inv(d->reserved, 0, sizeof(d->reserved)) &&
	       !check_add_overflow(d->noc_addr, (u64)d->size - 1, &end);
}

// Copy in a request, check everything about it that doesn't depend on the fd's
// memory, and return it, or an ERR_PTR.
static struct bh_dma_request *dma_create_request(struct chardev_private *priv,
						 const struct tenstorrent_dma_transfer *args, u32 *error_index)
{
	struct bh_dma_request *req;
	u64 total = 0;
	long ret;
	u32 i;

	if (args->count == 0 || args->count > TENSTORRENT_DMA_MAX_DESCS)
		return ERR_PTR(-EINVAL);

	req = kvzalloc(struct_size(req, descs, args->count), GFP_KERNEL_ACCOUNT);
	if (!req)
		return ERR_PTR(-ENOMEM);

	init_completion(&req->done);
	req->priv = priv;
	req->count = args->count;

	if (copy_from_user(req->descs, u64_to_user_ptr(args->descs), args->count * sizeof(req->descs[0]))) {
		ret = -EFAULT;
		goto out_free;
	}

	for (i = 0; i < req->count; i++) {
		if (!dma_desc_valid(&req->descs[i])) {
			*error_index = i;
			ret = -EINVAL;
			goto out_free;
		}
		total += req->descs[i].size;
	}

	if (total > TENSTORRENT_DMA_MAX_BYTES) {
		ret = -E2BIG;
		goto out_free;
	}

	return req;

out_free:
	kvfree(req);
	return ERR_PTR(ret);
}

// The engine may read only the fd's own pinned or allocated memory. Check that,
// and count the request, under the mutex UNPIN_PAGES takes, so that nothing the
// request reads can be unpinned before it ends.
static int dma_hold_sources(struct bh_dma_request *req, u32 *error_index)
{
	struct chardev_private *priv = req->priv;
	int ret = 0;
	u32 i;

	mutex_lock(&priv->mutex);

	for (i = 0; i < req->count; i++) {
		if (!tenstorrent_is_dma_source(priv, req->descs[i].host_addr, req->descs[i].size)) {
			*error_index = i;
			ret = -EINVAL;
			goto out;
		}
		cond_resched();
	}
	atomic_inc(&priv->dma_inflight);

out:
	mutex_unlock(&priv->mutex);
	return ret;
}

// Queue a request whose sources are held. Doesn't sleep. Once this returns 0,
// dma_end_request_locked() reports the result, possibly before it returns and
// possibly from the interrupt handler.
static int dma_submit(struct blackhole_device *bh, struct bh_dma_request *req)
{
	struct bh_dma *dma = &bh->dma;
	int ret = 0;

	spin_lock_irq(&dma->lock);

	// Only a channel that won't stop turns DMA off under reset_rwsem.
	if (dma->enabled) {
		list_add_tail(&req->node, &dma->queue);
		if (!dma->running)
			dma_start_locked(bh);
	} else {
		atomic_dec(&req->priv->dma_inflight);
		ret = -ENXIO;
	}

	spin_unlock_irq(&dma->lock);
	return ret;
}

// Called with reset_rwsem held shared, which it drops while it waits: a reset
// or removal then ends the request through bh_dma_quiesce(). The caller's open
// file keeps the fd, and so its reservation, in place.
long bh_dma_transfer(struct chardev_private *priv, const struct tenstorrent_dma_transfer *args, u32 *error_index)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;
	long ret;

	req = dma_create_request(priv, args, error_index);
	if (IS_ERR(req))
		return PTR_ERR(req);

	if (!READ_ONCE(dma->enabled)) {
		mutex_lock(&tt_dev->chardev_mutex);
		ret = dma_turn_on(bh);
		mutex_unlock(&tt_dev->chardev_mutex);
		if (ret)
			goto out_free;
	}

	ret = dma_hold_sources(req, error_index);
	if (ret)
		goto out_free;

	ret = dma_submit(bh, req);
	if (ret)
		goto out_free;

	// The wait can take as long as everything queued ahead. Holding
	// reset_rwsem across it would hold up a reset, and with it every other
	// user of the device.
	up_read(&tt_dev->reset_rwsem);
	if (wait_for_completion_killable(&req->done)) {
		dma_cancel(dma, req);
		wait_for_completion(&req->done);
	}
	down_read(&tt_dev->reset_rwsem);

	ret = req->result;

out_free:
	kvfree(req);
	return ret;
}

// Stop DMA: end the running request with -EIO, as part of it may have been
// transferred, and those behind it with -ENODEV. The next transfer turns DMA back
// on. Called before a reset, suspend or removal, with new requests kept out;
// reachable says whether the chip can be touched. Sleeps.
void bh_dma_quiesce(struct tenstorrent_device *tt_dev, bool reachable)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct bh_dma *dma = &bh->dma;
	bool running;

	// With enabled clear and a running chain being stopped, nothing starts
	// another chain, so nothing arms the work again.
	spin_lock_irq(&dma->lock);
	dma->enabled = false;
	if (dma->running && !dma->stopping)
		dma_stop_locked(bh, -EIO, reachable);
	spin_unlock_irq(&dma->lock);

	cancel_delayed_work_sync(&dma->work);

	// The work may have finished the stop already. If not, it no longer will.
	spin_lock_irq(&dma->lock);
	running = dma->running;
	spin_unlock_irq(&dma->lock);

	if (running)
		dma_finish_stop(bh, !reachable || hdma_wait_stopped(bh));

	spin_lock_irq(&dma->lock);
	dma_fail_queued_locked(dma, -ENODEV);
	spin_unlock_irq(&dma->lock);
}

// Make sure that the channel isn't still running for an earlier binding of the
// driver, before the chip may read host memory again: what it was reading has been
// freed since. Returns false if it may be.
bool bh_dma_stop_leftover(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	bool leaves;
	int r;

	r = hdma_check_stopped(bh);
	if (r != -EBUSY)
		return r == 0;

	// A chip whose NOC hung is a likely one to have a stuck channel, and it
	// can't say what its firmware does.
	if (blackhole_fw_leaves_hdma_channel(bh, &leaves) != 0)
		return false;

	// Older firmware uses this channel itself.
	if (!leaves)
		return true;

	hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_STOP);
	return hdma_wait_stopped(bh);
}

// The last fd with DMA enabled is gone, so nothing is queued. The next one may
// get other windows. Returns false if the engine may still be using these.
// Doesn't touch the hardware.
bool bh_dma_turn_off(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	bool stuck;

	spin_lock_irq(&dma->lock);
	dma->enabled = false;
	stuck = dma->stuck;
	spin_unlock_irq(&dma->lock);

	return !stuck;
}

// Called when the hardware is initialized again. Returns true if a channel that
// wouldn't stop now has, which a chip reset does. This can also run without
// one (RESTORE_STATE), so look rather than assume.
bool bh_dma_recover(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	bool recovered = false;

	spin_lock_irq(&dma->lock);
	if (dma->stuck && hdma_check_stopped(bh) == 0) {
		dma->stuck = false;
		recovered = true;
	}
	spin_unlock_irq(&dma->lock);

	return recovered;
}

void bh_dma_init(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;

	spin_lock_init(&dma->lock);
	INIT_LIST_HEAD(&dma->queue);
	INIT_DELAYED_WORK(&dma->work, dma_work);
}

void bh_dma_cleanup(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;

	if (dma->list)
		tenstorrent_dma_free_coherent(&bh->tt.pdev->dev, BH_DMA_LIST_SIZE, dma->list,
					      dma->list_iova, dma->list_pages);
	dma->list = NULL;
}
