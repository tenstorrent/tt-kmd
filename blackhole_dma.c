// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Host-to-device DMA on Blackhole's HDMA read channel 1. Firmware keeps
// channel 0 for its own DMA messages.
//
// The engine runs in linked-list mode. Its list lives in host memory that the
// driver allocates, and the engine reads it through a 2M TLB window pointed at
// the chip's own PCIe tile, at NOC address (0 << 58) | IOVA, which bypasses the
// outbound iATU. That window is the caller's work_tlb, programmed when its
// chain starts. Data goes out through windows the caller owns and has
// configured; the driver programs none of them.
//
// TENSTORRENT_IOCTL_DMA_WRITE blocks. Requests from every fd share one FIFO
// and run one at a time: each is one chain, with one list element per
// descriptor. The engine's stop or abort MSI ends the chain; the handler wakes
// the caller and starts the next chain.

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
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
#include "tlb.h"

// One element of the engine's linked list (DesignWare HDMA v0 layout).
struct bh_hdma_lli {
	__le32 control;
	__le32 size;
	__le64 sar;
	__le64 dar;
} __packed;

#define LLI_CB	BIT(0)	// Cycle bit: the engine runs an element only if it matches its CCS

// Room for a full request plus the element that ends the chain. A coherent
// buffer is aligned to its size when that is a power of two, so the list never
// crosses a 2M boundary and one window covers it.
//
// Experiment (DMA_WRITE_XY): a chain may also carry one retarget per
// descriptor, each up to three elements, and the register words they write,
// which sit at BH_DMA_IMG_OFFSET in the same buffer.
#define BH_DMA_LIST_SIZE SZ_256K
#define BH_DMA_IMG_OFFSET SZ_128K
#define BH_DMA_IMG_SIZE 12

static_assert((4 * TENSTORRENT_DMA_MAX_DESCS + 1) * sizeof(struct bh_hdma_lli) <= BH_DMA_IMG_OFFSET);
static_assert(BH_DMA_IMG_OFFSET + TENSTORRENT_DMA_MAX_DESCS * BH_DMA_IMG_SIZE <= BH_DMA_LIST_SIZE);

// Engine (AXI) address of 2M window i's configuration register.
#define TLB_CFG_AXI_ADDR(i) (0x1FC00000ull + (u64)(i) * BH_DMA_IMG_SIZE)

// Experiment: how the engine writes a window's configuration. 12: one
// 12-byte element. 4: three 4-byte elements.
static unsigned int dma_cfg_elem_bytes = 12;
module_param(dma_cfg_elem_bytes, uint, 0644);
#define DMA_WINDOW_MASK ((u64)SZ_2M - 1)

#define DMA_WINDOW_SIZE SZ_2M

// Engine (AXI) address of the BAR4 (4G) windows. 0 refuses 4G windows: the
// address is unconfirmed, so it has to be given to try them.
static unsigned long long dma_4g_base;
module_param(dma_4g_base, ullong, 0644);
MODULE_PARM_DESC(dma_4g_base, "Engine address of the 4G TLB windows for DMA_WRITE (0 = refuse 4G windows)");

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

// How long a channel reset waits for a stopped chain to drain.
#define HDMA_STOP_TIMEOUT_US	100

// Timeout for one chain: 2 s plus four times what the bytes take at the
// link's nominal rate.
#define DMA_TIMEOUT_BASE_MS	2000
#define DMA_TIMEOUT_SLACK	4

// TAG_FW_ACTIVE_CONFIG_0 bit: firmware uses only HDMA channel 0, keeps its
// PF_DEPTH fixed, and leaves channel 1 to the host.
#define FW_ACTIVE_CONFIG_0_HDMA_HOST_CHANNEL_1 BIT(3)

struct bh_dma_request {
	struct list_head node;		// In bh_dma.queue
	struct completion done;		// The submitter sleeps on this and then frees the request
	struct chardev_private *priv;	// Submitter; inside the ioctl until done
	int result;			// Set before done
	u64 bytes;
	u32 count;			// List elements
	u32 work_tlb;			// The submitter's 2M window for the list
	u32 nimg;			// Register images the list's retargets read
	__le32 (*img)[3];
	struct bh_hdma_lli lli[];	// One data element per descriptor
};

static void dma_timeout_work(struct work_struct *work);

// Allocate the list. Failing to leaves DMA unavailable but is not fatal for
// the device. No TLB window is taken: callers bring their own.
void bh_dma_init(struct blackhole_device *bh)
{
	struct tenstorrent_device *tt_dev = &bh->tt;
	struct bh_dma *dma = &bh->dma;

	spin_lock_init(&dma->lock);
	INIT_LIST_HEAD(&dma->queue);
	INIT_DELAYED_WORK(&dma->timeout_work, dma_timeout_work);

	if (!tt_dev->dma_capable)
		return;

	dma->list = dma_alloc_coherent(&tt_dev->pdev->dev, BH_DMA_LIST_SIZE, &dma->list_iova, GFP_KERNEL);
	if (!dma->list)
		dev_warn(&tt_dev->pdev->dev, "Can't allocate the DMA list; DMA is unavailable\n");
}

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

// Channel settings that outlive a chain. Also restores them after a channel
// reset.
static void hdma_setup_channel(struct blackhole_device *bh)
{
	hdma_write(bh, HDMA_EN, HDMA_EN_ENABLE);
	// List elements the engine reads ahead. More than channel 0's PF_DEPTH
	// overruns the channel's prefetch entries and hangs it.
	hdma_write(bh, HDMA_ELEM_PF, bh->dma.pf_depth);
	hdma_write(bh, HDMA_INT_SETUP, HDMA_INT_SETUP_VALUE);
	hdma_write(bh, HDMA_CONTROL1, HDMA_CONTROL1_LLEN);
}

// Nominal payload rate of a link, in bytes per ms, from its LNKSTA.
static u64 dma_link_bytes_per_ms(u16 lnksta)
{
	// MB/s per lane for Gen1 to Gen6, after line coding.
	static const u32 lane_mbps[] = { 250, 500, 985, 1969, 3938, 7563 };
	u32 speed = FIELD_GET(PCI_EXP_LNKSTA_CLS, lnksta);
	u32 width = FIELD_GET(PCI_EXP_LNKSTA_NLW, lnksta);

	speed = clamp_t(u32, speed, 1, ARRAY_SIZE(lane_mbps));
	width = max(width, 1u);

	return (u64)lane_mbps[speed - 1] * width * 1000;
}

static bool hdma_running(struct blackhole_device *bh)
{
	return FIELD_GET(HDMA_CH_STAT_MASK, hdma_read(bh, HDMA_CH_STAT)) == HDMA_CH_STAT_RUNNING;
}

// Stop whatever the channel is doing and leave it ready for the next chain.
// Returns false if it wouldn't stop.
static bool hdma_reset_channel(struct blackhole_device *bh)
{
	unsigned int us;

	hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_STOP);

	for (us = 0; us < HDMA_STOP_TIMEOUT_US && hdma_running(bh); us++)
		udelay(1);

	if (hdma_running(bh))
		return false;

	hdma_write(bh, HDMA_EN, 0);
	hdma_write(bh, HDMA_INT_CLEAR, HDMA_INT_ALL);
	hdma_setup_channel(bh);
	return true;
}

// Run when firmware is ready, from init_hardware: at probe, after a reset
// and at resume. DMA stays off unless firmware has left channel 1 to us.
void bh_dma_enable(struct blackhole_device *bh)
{
	struct tenstorrent_device *tt_dev = &bh->tt;
	struct bh_dma *dma = &bh->dma;
	struct device *dev = &tt_dev->pdev->dev;
	u32 active_config;
	u16 lnksta;
	u32 pf_depth;
	u32 pcie_x;
	bool stuck;

	if (!dma->list)
		return;

	// The chip may have been reset behind the driver's back (RESTORE_STATE
	// after a reset that didn't go through RESET_DEVICE), so start over.
	bh_dma_quiesce(tt_dev, true);

	// A channel that wouldn't stop is usable again only once it has
	// stopped, which a chip reset does. This can also run without one
	// (RESTORE_STATE), so look rather than assume.
	spin_lock_irq(&dma->lock);
	if (dma->stuck && hdma_reset_channel(bh))
		dma->stuck = false;
	stuck = dma->stuck;
	spin_unlock_irq(&dma->lock);

	if (stuck) {
		dev_warn(dev, "DMA channel still won't stop; DMA stays off\n");
		return;
	}

	if (blackhole_read_fw_active_config(bh, &active_config) != 0 ||
	    !(active_config & FW_ACTIVE_CONFIG_0_HDMA_HOST_CHANNEL_1))
		return;

	// Channel 1 has prefetch entries only if two channels' worth fit.
	pf_depth = FIELD_GET(HDMA_QOS_PF_DEPTH, ioread32(bh->bar2_mapping + HDMA_RDCH0_QOS));
	if ((HDMA_CHANNEL + 1) * (pf_depth + 1) > HDMA_PF_ENTRIES) {
		dev_info(dev, "HDMA PF_DEPTH %u leaves channel %u no prefetch entries; DMA is unavailable\n",
			 pf_depth, HDMA_CHANNEL);
		return;
	}
	dma->pf_depth = pf_depth;

	// The engine signals completion with an MSI it writes itself.
	if (!tt_dev->interrupt_enabled || !tt_dev->pdev->msi_enabled) {
		dev_info(dev, "DMA needs MSI interrupts; DMA is unavailable\n");
		return;
	}

	if (!blackhole_detect_pcie_noc_x(bh, &pcie_x)) {
		dev_warn(dev, "Can't find the PCIe tile; DMA is unavailable\n");
		return;
	}

	dma->pcie_x = pcie_x;

	// For the timeout: the link's nominal payload rate in bytes per ms.
	pcie_capability_read_word(tt_dev->pdev, PCI_EXP_LNKSTA, &lnksta);
	dma->link_bytes_per_ms = dma_link_bytes_per_ms(lnksta);

	// With one vector, completions share vector 0 with firmware.
	dma->vector = tt_dev->interrupt_vectors > BH_HDMA_MSI_VECTOR ? BH_HDMA_MSI_VECTOR : 0;

	hdma_write(bh, HDMA_INT_CLEAR, HDMA_INT_ALL);
	hdma_setup_channel(bh);

	spin_lock_irq(&dma->lock);
	dma->enabled = true;
	spin_unlock_irq(&dma->lock);

	dev_info(dev, "DMA available, completions on vector %u\n", dma->vector);
}

// Program the engine for the request at the head of the queue and start it.
static void dma_start_locked(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;
	struct bh_hdma_lli *list = dma->list;
	struct tenstorrent_noc_tlb_config config = { 0 };
	struct msi_msg msg;
	u64 timeout_ms;
	u64 list_axi;
	u32 data;

	lockdep_assert_held(&dma->lock);

	if (dma->active || list_empty(&dma->queue))
		return;

	req = list_first_entry(&dma->queue, struct bh_dma_request, node);
	list_del(&req->node);
	dma->active = req;

	// Point the submitter's work window at the list: it reaches host
	// memory at its IOVA through the PCIe tile, bypassing the iATU. The
	// arguments were checked at submission, so this can't fail.
	config.addr = dma->list_iova & ~DMA_WINDOW_MASK;
	config.x_end = dma->pcie_x;
	config.y_end = 0;
	blackhole_configure_tlb_2M(bh, req->work_tlb, &config);
	list_axi = (u64)req->work_tlb * DMA_WINDOW_SIZE + (dma->list_iova & DMA_WINDOW_MASK);

	// The engine, not the CPU, uses the window, so make sure its
	// configuration has landed before it can start.
	ioread32(bh->tlb_regs);

	memcpy(list, req->lli, req->count * sizeof(*list));
	if (req->nimg)
		memcpy(dma->list + BH_DMA_IMG_OFFSET, req->img, req->nimg * BH_DMA_IMG_SIZE);

	// The element after the last one has a cycle bit that doesn't match, so
	// the engine stops there and raises the stop MSI.
	memset(&list[req->count], 0, sizeof(*list));

	// The MSI's address and data can change with its affinity, so take
	// them fresh. Multi-message MSI puts the vector in the low data bits.
	get_cached_msi_msg(bh->tt.irq_base, &msg);
	data = msg.data | dma->vector;

	hdma_write(bh, HDMA_MSI_STOP_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_STOP_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_ABORT_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_ABORT_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_MSGD, data);

	hdma_write(bh, HDMA_LLP_LOW, lower_32_bits(list_axi));
	hdma_write(bh, HDMA_LLP_HIGH, upper_32_bits(list_axi));
	hdma_write(bh, HDMA_CYCLE_SYNC, HDMA_CYCLE_SYNC_CCS | HDMA_CYCLE_SYNC_CB);

	// The list must be in memory before the doorbell.
	dma_wmb();
	hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_START);

	timeout_ms = DMA_TIMEOUT_BASE_MS +
		     div64_u64(req->bytes * DMA_TIMEOUT_SLACK, dma->link_bytes_per_ms);
	dma->deadline = jiffies + msecs_to_jiffies(timeout_ms);
	mod_delayed_work(system_wq, &dma->timeout_work, msecs_to_jiffies(timeout_ms));
}

// Wake the submitter of a request that is off the queue, leaving it counted
// as in flight. The submitter frees the request, so it must not be touched
// after this. Safe from any context.
static void dma_post_cqe(struct bh_dma_request *req, int result)
{
	req->result = result;
	complete(&req->done);
}

// End a request that is off the queue. Safe from any context.
static void dma_end_request(struct bh_dma_request *req, int result)
{
	// The engine is done with the sources and windows: the fd may unpin
	// and free them once the ioctl returns.
	atomic_dec(&req->priv->dma_inflight);
	dma_post_cqe(req, result);
}

// End the active request and start the next.
static void dma_finish_active_locked(struct blackhole_device *bh, int result)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req = dma->active;

	lockdep_assert_held(&dma->lock);

	dma->active = NULL;
	dma_end_request(req, result);
	dma_start_locked(bh);
}

// End the active request after the engine stopped it or ran out of time:
// reset the channel and go on with the next. A channel that won't stop is
// beyond the driver until the device is reset, so DMA goes off and what is
// queued fails.
static void dma_abort_active_locked(struct blackhole_device *bh, int result)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req, *tmp;

	lockdep_assert_held(&dma->lock);

	if (hdma_reset_channel(bh)) {
		dma_finish_active_locked(bh, result);
		return;
	}

	dev_err(&bh->tt.pdev->dev, "DMA channel won't stop; DMA is off until the device is reset\n");
	dma->enabled = false;
	dma->stuck = true;

	// The engine may still be reading this request's sources, so the fd
	// can't unpin anything until it is closed or the device reset.
	req = dma->active;
	dma->active = NULL;
	dma_post_cqe(req, result);

	list_for_each_entry_safe(req, tmp, &dma->queue, node) {
		list_del(&req->node);
		dma_end_request(req, result);
	}
}

// Act on the channel's interrupt status. Returns false if the chain is still
// running.
static bool dma_handle_status_locked(struct blackhole_device *bh, u32 status)
{
	struct bh_dma *dma = &bh->dma;

	if (!(status & (HDMA_INT_STOP | HDMA_INT_ABORT)))
		return false;

	hdma_write(bh, HDMA_INT_CLEAR, status);

	if (status & HDMA_INT_ABORT) {
		dev_warn_ratelimited(&bh->tt.pdev->dev, "DMA aborted (status 0x%x)\n", status);
		dma_abort_active_locked(bh, -EIO);
	} else {
		dma_finish_active_locked(bh, 0);
	}

	if (!dma->active)
		cancel_delayed_work(&dma->timeout_work);

	return true;
}

// From the MSI handler, for the vector completions arrive on.
void bh_dma_interrupt(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	unsigned long flags;
	u32 status;

	// While DMA is off, the channel may not be ours or the chip may be
	// mid-reset, so leave it alone.
	if (!READ_ONCE(dma->enabled))
		return;

	spin_lock_irqsave(&dma->lock, flags);

	if (!dma->enabled || !dma->active)
		goto out;

	// Vector 0 is shared with firmware, so the MSI may not be ours.
	status = hdma_read(bh, HDMA_INT_STAT);
	dma_handle_status_locked(bh, status);

out:
	spin_unlock_irqrestore(&dma->lock, flags);
}

static void dma_timeout_work(struct work_struct *work)
{
	struct bh_dma *dma = container_of(to_delayed_work(work), struct bh_dma, timeout_work);
	struct blackhole_device *bh = container_of(dma, struct blackhole_device, dma);

	spin_lock_irq(&dma->lock);

	if (!dma->enabled || !dma->active)
		goto out;

	// The work was armed for an earlier chain; wait for this one's deadline.
	if (time_before(jiffies, dma->deadline)) {
		mod_delayed_work(system_wq, &dma->timeout_work, dma->deadline - jiffies);
		goto out;
	}

	// The chain may have ended with its MSI lost on the way.
	if (dma_handle_status_locked(bh, hdma_read(bh, HDMA_INT_STAT)))
		goto out;

	dev_warn_ratelimited(&bh->tt.pdev->dev, "DMA timed out (channel status 0x%x)\n",
			     hdma_read(bh, HDMA_CH_STAT));
	dma_abort_active_locked(bh, -ETIMEDOUT);

out:
	spin_unlock_irq(&dma->lock);
}

// Stop DMA and fail everything queued or running with -ENODEV. DMA stays off
// until bh_dma_enable(). Called with reset_rwsem held for write, before a
// reset, suspend or removal; reachable says whether the chip can be touched.
void bh_dma_quiesce(struct tenstorrent_device *tt_dev, bool reachable)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req, *tmp;
	LIST_HEAD(failed);

	spin_lock_irq(&dma->lock);

	// A channel that won't stop is handled as in dma_abort_active_locked().
	if (dma->active && reachable && !hdma_reset_channel(bh)) {
		dev_err(&tt_dev->pdev->dev, "DMA channel won't stop; DMA is off until the device is reset\n");
		dma->stuck = true;
		dma_post_cqe(dma->active, -ENODEV);
		dma->active = NULL;
	}
	dma->enabled = false;

	if (dma->active)
		list_add(&dma->active->node, &failed);
	dma->active = NULL;
	list_splice_tail_init(&dma->queue, &failed);

	spin_unlock_irq(&dma->lock);

	cancel_delayed_work_sync(&dma->timeout_work);

	list_for_each_entry_safe(req, tmp, &failed, node) {
		list_del(&req->node);
		dma_end_request(req, -ENODEV);
	}
}

// Whether id is a window the fd owns, and where it is. Caller holds
// priv->tlb_mutex.
static bool dma_own_tlb(struct chardev_private *priv, u32 id, struct tlb_descriptor *desc)
{
	struct tenstorrent_device *tt_dev = priv->device;

	if (id >= TENSTORRENT_MAX_INBOUND_TLBS || !test_bit(id, priv->tlbs))
		return false;

	return tt_dev->dev_class->describe_tlb(tt_dev, id, desc) == 0;
}

// Check a request and turn it into list elements. Nothing is split. Caller
// holds priv->tlb_mutex. On a descriptor's error, *error_index is its index.
static int dma_build_request(struct chardev_private *priv, struct bh_dma_request *req,
			     const struct tenstorrent_dma_desc *descs, u32 *error_index)
{
	struct tlb_descriptor window;
	u32 i;

	// The list window is a 2M window: the engine reaches the list at
	// its offset within one.
	if (!dma_own_tlb(priv, req->work_tlb, &window) || window.bar != 0)
		return -EINVAL;

	for (i = 0; i < req->count; i++) {
		const struct tenstorrent_dma_desc *d = &descs[i];
		u64 base;
		u64 end;

		*error_index = i;

		if (d->size == 0)
			return -EINVAL;

		if (d->tlb_id == req->work_tlb || !dma_own_tlb(priv, d->tlb_id, &window))
			return -EINVAL;

		if (check_add_overflow(d->offset, (u64)d->size, &end) || end > window.size)
			return -EINVAL;

		if (window.bar == 0) {
			base = window.bar_offset;
		} else {
			if (!dma_4g_base)
				return -EINVAL;
			base = dma_4g_base + window.bar_offset;
		}

		req->lli[i].control = cpu_to_le32(LLI_CB);
		req->lli[i].size = cpu_to_le32(d->size);
		req->lli[i].sar = cpu_to_le64(d->host_addr);
		req->lli[i].dar = cpu_to_le64(base + d->offset);
		req->bytes += d->size;
	}

	*error_index = U32_MAX;
	return 0;
}

// TENSTORRENT_IOCTL_DMA_WRITE. Called with reset_rwsem held shared on a
// current fd; returns with it held, but sleeps without it so that a reset can
// get in, fail the request and wake this.
long bh_dma_write(struct chardev_private *priv, struct tenstorrent_dma_write __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct bh_dma *dma = &bh->dma;
	struct tenstorrent_dma_desc *descs;
	struct tenstorrent_dma_write args;
	struct bh_dma_request *req;
	u32 error_index = U32_MAX;
	unsigned long flags;
	long ret;
	u32 i;

	if (copy_from_user(&args, arg, sizeof(args)))
		return -EFAULT;

	if (args.argsz != sizeof(args) || args.flags != 0 || args.reserved != 0)
		return -EINVAL;

	if (!READ_ONCE(dma->enabled))
		return -EOPNOTSUPP;

	if (args.count == 0 || args.count > TENSTORRENT_DMA_MAX_DESCS)
		return -EINVAL;

	// Charged to the submitter, as user space decides how many there are.
	req = kvzalloc(struct_size(req, lli, args.count), GFP_KERNEL_ACCOUNT);
	if (!req)
		return -ENOMEM;

	init_completion(&req->done);
	req->priv = priv;
	req->count = args.count;
	req->work_tlb = args.work_tlb;

	// Everything is checked and run from this copy.
	descs = kvmalloc_array(args.count, sizeof(*descs), GFP_KERNEL_ACCOUNT);
	if (!descs) {
		ret = -ENOMEM;
		goto err_free_req;
	}

	if (copy_from_user(descs, u64_to_user_ptr(args.descs), args.count * sizeof(*descs))) {
		ret = -EFAULT;
		goto err_free_descs;
	}

	// The engine may write only through the fd's own windows and read only
	// its own pinned or allocated memory. Check both and count the request
	// under the mutexes FREE_TLB, CONFIGURE_TLB and UNPIN_PAGES take, so
	// nothing the request uses can go away or move before it ends.
	mutex_lock(&priv->tlb_mutex);

	ret = dma_build_request(priv, req, descs, &error_index);
	if (ret)
		goto err_unlock_tlb;

	mutex_lock(&priv->mutex);

	for (i = 0; i < req->count; i++) {
		if (!tenstorrent_is_dma_source(priv, descs[i].host_addr, descs[i].size)) {
			mutex_unlock(&priv->mutex);
			error_index = i;
			ret = -EFAULT;
			goto err_unlock_tlb;
		}
	}

	atomic_inc(&priv->dma_inflight);
	mutex_unlock(&priv->mutex);
	mutex_unlock(&priv->tlb_mutex);

	kvfree(descs);

	spin_lock_irqsave(&dma->lock, flags);

	if (!dma->enabled) {
		spin_unlock_irqrestore(&dma->lock, flags);
		atomic_dec(&priv->dma_inflight);
		ret = -EOPNOTSUPP;
		goto err_free_req;
	}

	list_add_tail(&req->node, &dma->queue);
	dma_start_locked(bh);
	spin_unlock_irqrestore(&dma->lock, flags);

	// Not interruptible: a chain that has started can't be taken back,
	// and the timeout bounds the wait. The fd and with it priv stay while
	// this is in the ioctl.
	up_read(&tt_dev->reset_rwsem);
	wait_for_completion(&req->done);
	down_read(&tt_dev->reset_rwsem);

	ret = req->result;
	kvfree(req);
	return ret;

err_unlock_tlb:
	mutex_unlock(&priv->tlb_mutex);
	if (error_index != U32_MAX && put_user(error_index, &arg->error_index))
		ret = -EFAULT;
err_free_descs:
	kvfree(descs);
err_free_req:
	kvfree(req);
	return ret;
}

// EXPERIMENT. DMA_WRITE_XY: see ioctl.h. Called and returns as bh_dma_write.
long bh_dma_write_xy(struct chardev_private *priv, void __user *uarg)
{
	struct tenstorrent_dma_write_xy __user *arg = uarg;
	struct tenstorrent_device *tt_dev = priv->device;
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct bh_dma *dma = &bh->dma;
	struct tenstorrent_noc_tlb_config cur = { 0 };
	struct tenstorrent_dma_desc_xy *descs;
	struct tenstorrent_dma_write_xy args;
	struct tlb_descriptor window;
	struct bh_dma_request *req;
	unsigned int per = dma_cfg_elem_bytes == 4 ? 3 : 1;
	bool have_cur = false;
	unsigned long flags;
	u32 n = 0;
	long ret;
	u32 i, k;

	if (copy_from_user(&args, arg, sizeof(args)))
		return -EFAULT;

	if (args.argsz != sizeof(args) || args.flags != 0)
		return -EINVAL;

	if (!READ_ONCE(dma->enabled))
		return -EOPNOTSUPP;

	if (args.count == 0 || args.count > TENSTORRENT_DMA_MAX_DESCS)
		return -EINVAL;

	// Room for every descriptor to need a retarget.
	req = kvzalloc(struct_size(req, lli, (size_t)args.count * (1 + per)), GFP_KERNEL_ACCOUNT);
	if (!req)
		return -ENOMEM;

	init_completion(&req->done);
	req->priv = priv;
	req->work_tlb = args.work_tlb;

	req->img = kvmalloc_array(args.count, BH_DMA_IMG_SIZE, GFP_KERNEL_ACCOUNT);
	descs = kvmalloc_array(args.count, sizeof(*descs), GFP_KERNEL_ACCOUNT);
	if (!req->img || !descs) {
		ret = -ENOMEM;
		goto err_free;
	}

	if (copy_from_user(descs, u64_to_user_ptr(args.descs), args.count * sizeof(*descs))) {
		ret = -EFAULT;
		goto err_free;
	}

	mutex_lock(&priv->tlb_mutex);

	ret = -EINVAL;
	if (args.data_tlb == args.work_tlb ||
	    !dma_own_tlb(priv, args.work_tlb, &window) || window.bar != 0 ||
	    !dma_own_tlb(priv, args.data_tlb, &window) || window.bar != 0)
		goto err_unlock_tlb;

	for (i = 0; i < args.count; i++) {
		const struct tenstorrent_dma_desc_xy *d = &descs[i];
		u64 base = d->noc_addr & ~DMA_WINDOW_MASK;
		u64 offset = d->noc_addr & DMA_WINDOW_MASK;

		if (d->size == 0 || offset + d->size > DMA_WINDOW_SIZE)
			goto err_unlock_tlb;

		if (!have_cur || cur.addr != base || cur.x_end != d->x || cur.y_end != d->y) {
			u64 img_iova = dma->list_iova + BH_DMA_IMG_OFFSET + (u64)req->nimg * BH_DMA_IMG_SIZE;

			cur.addr = base;
			cur.x_end = d->x;
			cur.y_end = d->y;
			cur.static_vc = 1;
			have_cur = true;
			blackhole_tlb_2M_image(&cur, req->img[req->nimg]);
			req->nimg++;

			for (k = 0; k < per; k++) {
				u32 bytes = BH_DMA_IMG_SIZE / per;

				req->lli[n].control = cpu_to_le32(LLI_CB);
				req->lli[n].size = cpu_to_le32(bytes);
				req->lli[n].sar = cpu_to_le64(img_iova + k * bytes);
				req->lli[n].dar = cpu_to_le64(TLB_CFG_AXI_ADDR(args.data_tlb) + k * bytes);
				n++;
			}
		}

		req->lli[n].control = cpu_to_le32(LLI_CB);
		req->lli[n].size = cpu_to_le32(d->size);
		req->lli[n].sar = cpu_to_le64(d->host_addr);
		req->lli[n].dar = cpu_to_le64((u64)window.bar_offset + offset);
		req->bytes += d->size;
		n++;
	}
	req->count = n;

	mutex_lock(&priv->mutex);

	for (i = 0; i < args.count; i++) {
		if (!tenstorrent_is_dma_source(priv, descs[i].host_addr, descs[i].size)) {
			mutex_unlock(&priv->mutex);
			ret = -EFAULT;
			goto err_unlock_tlb;
		}
	}

	atomic_inc(&priv->dma_inflight);
	mutex_unlock(&priv->mutex);
	mutex_unlock(&priv->tlb_mutex);

	kvfree(descs);
	descs = NULL;

	spin_lock_irqsave(&dma->lock, flags);

	if (!dma->enabled) {
		spin_unlock_irqrestore(&dma->lock, flags);
		atomic_dec(&priv->dma_inflight);
		ret = -EOPNOTSUPP;
		goto err_free;
	}

	list_add_tail(&req->node, &dma->queue);
	dma_start_locked(bh);
	spin_unlock_irqrestore(&dma->lock, flags);

	up_read(&tt_dev->reset_rwsem);
	wait_for_completion(&req->done);
	down_read(&tt_dev->reset_rwsem);

	ret = req->result;
	if (put_user(req->nimg, &arg->retargets))
		ret = -EFAULT;
	goto err_free;

err_unlock_tlb:
	mutex_unlock(&priv->tlb_mutex);
err_free:
	kvfree(descs);
	kvfree(req->img);
	kvfree(req);
	return ret;
}

bool bh_dma_available(struct tenstorrent_device *tt_dev)
{
	return READ_ONCE(tt_dev_to_bh_dev(tt_dev)->dma.enabled);
}

// Turn DMA back on after a reset that left the chip and its firmware running,
// such as a PCIe link reset.
void bh_dma_resume(struct tenstorrent_device *tt_dev)
{
	bh_dma_enable(tt_dev_to_bh_dev(tt_dev));
}

void bh_dma_cleanup(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;

	if (dma->list)
		dma_free_coherent(&bh->tt.pdev->dev, BH_DMA_LIST_SIZE, dma->list, dma->list_iova);
	dma->list = NULL;
}
