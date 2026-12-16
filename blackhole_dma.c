// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Host-to-device DMA on Blackhole's HDMA read channel 1. Firmware keeps
// channel 0 for its own DMA messages.
//
// The engine runs in linked-list mode. Its list lives in host memory that the
// driver allocates, and the engine reads it through a 2M TLB window pointed at
// the chip's own PCIe tile, at NOC address (0 << 58) | IOVA, which bypasses the
// outbound iATU. Data goes out through TENSTORRENT_DMA_WINDOWS more 2M windows,
// each bound to one region (endpoint plus 2M-aligned range) of a request.
//
// Requests from every fd share one FIFO and run one at a time, in order: each
// is one chain, with one list element per descriptor. The engine's stop or
// abort MSI ends the chain, on vector 1 when the device got two vectors and on
// vector 0 otherwise. The handler starts the next chain and posts the CQE from
// task context, as io_uring_cmd_done() can't be called from an interrupt.

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/msi.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "blackhole.h"
#include "blackhole_dma.h"
#include "chardev_private.h"
#include "memory.h"
#include "uring_compat.h"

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
#define BH_DMA_LIST_SIZE SZ_32K

static_assert((TENSTORRENT_DMA_MAX_DESCS + 1) * sizeof(struct bh_hdma_lli) <= BH_DMA_LIST_SIZE);
static_assert(BH_DMA_LIST_SIZE <= TENSTORRENT_DMA_WINDOW_SIZE);

#define DMA_WINDOW_MASK ((u64)TENSTORRENT_DMA_WINDOW_SIZE - 1)

// Engine (AXI) address of 2M window i.
#define TLB_2M_AXI_ADDR(i) ((u64)(i) * TENSTORRENT_DMA_WINDOW_SIZE)

// HDMA read channel 1 registers, in BAR2.
#define HDMA_RDCH1		0x300
#define HDMA_EN			0x00
#define HDMA_DOORBELL		0x04
#define HDMA_ELEM_PF		0x08
#define HDMA_LLP_LOW		0x10
#define HDMA_LLP_HIGH		0x14
#define HDMA_CYCLE_SYNC		0x18
#define HDMA_XFERSIZE		0x1C
#define HDMA_SAR_LOW		0x20
#define HDMA_SAR_HIGH		0x24
#define HDMA_DAR_LOW		0x28
#define HDMA_DAR_HIGH		0x2C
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
// Polled: status latches, but the engine sends no MSI.
#define HDMA_INT_SETUP_POLLED	(HDMA_INT_SETUP_MASK_LOCAL | HDMA_INT_SETUP_LSIE | HDMA_INT_SETUP_LAIE)

// REVIEW EXPERIMENT: how the engine is driven.
//   0  linked list, one chain per request, stop MSI per chain (the stack as posted)
//   1  SAR/DAR/size registers, one transfer per descriptor, stop MSI per descriptor
//   2  SAR/DAR/size registers, polled in the submitter's context, one data window
//   3  as 2, but an io_uring submission is punted to an io-wq worker first
//   4  linked list, one chain per request, polled in the submitter's context
//   5  as 4, but an io_uring submission is punted to an io-wq worker first
unsigned int bh_dma_mode;
module_param_named(dma_mode, bh_dma_mode, uint, 0644);
MODULE_PARM_DESC(dma_mode, "Review experiment: 0 linked list, 1 register+IRQ, 2 register polled, 3 polled in io-wq, 4 linked list polled, 5 linked list polled in io-wq");

// How long a polled transfer may take before the channel is reset.
#define DMA_POLL_TIMEOUT_MS	1000

// Read channel 0's PF_DEPTH, which firmware sets, is the prefetch depth of
// every read channel: channel i owns PF_DEPTH + 1 of the engine's 16 prefetch
// entries, starting at entry i * (PF_DEPTH + 1). The driver only reads it.
#define HDMA_RDCH0_QOS		0x13C
#define HDMA_QOS_PF_DEPTH	GENMASK(25, 16)
#define HDMA_PF_ENTRIES		16
#define HDMA_CHANNEL		1

// How long a channel reset waits for a stopped chain to drain.
#define HDMA_STOP_TIMEOUT_US	100

// Timeout for one chain: 2 s plus 1 ms per MiB, at most 10 s. The size is
// the caller's claim, so the cap keeps one hung chain from holding the engine
// for long.
#define DMA_TIMEOUT_BASE_MS	2000
#define DMA_TIMEOUT_MAX_MS	10000

// TAG_FW_ACTIVE_CONFIG_0 bit: firmware uses only HDMA channel 0, keeps its
// PF_DEPTH fixed, and leaves channel 1 to the host.
#define FW_ACTIVE_CONFIG_0_HDMA_HOST_CHANNEL_1 BIT(3)

struct bh_dma_request {
	struct list_head node;		// In bh_dma.queue
	struct io_uring_cmd *cmd;
	struct completion *done;	// REVIEW: blocking ioctl waiter, instead of a CQE
	struct chardev_private *priv;	// Submitter; io_uring holds its file until the CQE
	int result;			// CQE res, set when the request ends
	u64 bytes;
	u32 count;
	u32 nregions;
	u32 mode;			// bh_dma_mode when the request was built
	u32 next;			// Mode 1: descriptor the engine runs next
	struct tenstorrent_noc_tlb_config region[TENSTORRENT_DMA_WINDOWS];
	struct bh_hdma_lli lli[];	// One data element per descriptor
};

#if TT_HAVE_URING_CMD
static void dma_timeout_work(struct work_struct *work);
#endif

// Take the DMA windows out of the pool and allocate the list. Failing to
// allocate the list leaves DMA unavailable but is not fatal for the device.
void bh_dma_init(struct blackhole_device *bh, unsigned int first_tlb)
{
	struct tenstorrent_device *tt_dev = &bh->tt;
	struct bh_dma *dma = &bh->dma;
	unsigned int i;

	spin_lock_init(&dma->lock);
	mutex_init(&dma->poll_mutex);
	INIT_LIST_HEAD(&dma->queue);
#if TT_HAVE_URING_CMD
	INIT_DELAYED_WORK(&dma->timeout_work, dma_timeout_work);
#endif

	for (i = 0; i < TENSTORRENT_DMA_WINDOWS; i++)
		dma->data_tlb[i] = first_tlb + i;
	dma->list_tlb = first_tlb + TENSTORRENT_DMA_WINDOWS;

	for (i = 0; i < BH_DMA_TLB_COUNT; i++)
		set_bit(first_tlb + i, tt_dev->tlbs);

	if (!tt_dev->dma_capable)
		return;

	dma->list = dma_alloc_coherent(&tt_dev->pdev->dev, BH_DMA_LIST_SIZE, &dma->list_iova, GFP_KERNEL);
	if (!dma->list)
		dev_warn(&tt_dev->pdev->dev, "Can't allocate the DMA list; DMA is unavailable\n");
}

#if TT_HAVE_URING_CMD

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
	struct tenstorrent_noc_tlb_config config = { 0 };
	struct device *dev = &tt_dev->pdev->dev;
	u32 active_config;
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

	// The list window reaches host memory at its IOVA, bypassing the iATU.
	config.addr = dma->list_iova & ~DMA_WINDOW_MASK;
	config.x_end = pcie_x;
	config.y_end = 0;
	blackhole_configure_tlb_2M(bh, dma->list_tlb, &config);
	dma->list_axi = TLB_2M_AXI_ADDR(dma->list_tlb) + (dma->list_iova & DMA_WINDOW_MASK);

	// With one vector, completions share vector 0 with firmware.
	dma->vector = tt_dev->interrupt_vectors > BH_HDMA_MSI_VECTOR ? BH_HDMA_MSI_VECTOR : 0;

	hdma_write(bh, HDMA_INT_CLEAR, HDMA_INT_ALL);
	hdma_setup_channel(bh);

	spin_lock_irq(&dma->lock);
	dma->enabled = true;
	spin_unlock_irq(&dma->lock);

	dev_info(dev, "DMA available, completions on vector %u\n", dma->vector);
}

// Mode 1: run one descriptor as a register-mode transfer.
static void dma_start_reg_xfer(struct blackhole_device *bh, const struct bh_hdma_lli *e)
{
	hdma_write(bh, HDMA_XFERSIZE, le32_to_cpu(e->size));
	hdma_write(bh, HDMA_SAR_LOW, lower_32_bits(le64_to_cpu(e->sar)));
	hdma_write(bh, HDMA_SAR_HIGH, upper_32_bits(le64_to_cpu(e->sar)));
	hdma_write(bh, HDMA_DAR_LOW, lower_32_bits(le64_to_cpu(e->dar)));
	hdma_write(bh, HDMA_DAR_HIGH, upper_32_bits(le64_to_cpu(e->dar)));
	hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_START);
}

// Program the engine for the request at the head of the queue and start it.
static void dma_start_locked(struct blackhole_device *bh)
{
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;
	struct bh_hdma_lli *list = dma->list;
	struct msi_msg msg;
	unsigned int timeout_ms;
	u32 data;
	u32 i;

	lockdep_assert_held(&dma->lock);

	if (dma->active || list_empty(&dma->queue))
		return;

	req = list_first_entry(&dma->queue, struct bh_dma_request, node);
	list_del(&req->node);
	dma->nqueued--;
	dma->active = req;

	for (i = 0; i < req->nregions; i++)
		blackhole_configure_tlb_2M(bh, dma->data_tlb[i], &req->region[i]);

	// The engine, not the CPU, uses the windows, so make sure their
	// configuration has landed before it can start.
	ioread32(bh->tlb_regs);

	if (req->mode == 0) {
		memcpy(list, req->lli, req->count * sizeof(*list));

		// The element after the last one has a cycle bit that doesn't
		// match, so the engine stops there and raises the stop MSI.
		memset(&list[req->count], 0, sizeof(*list));
	}

	// The MSI's address and data can change with its affinity, so take
	// them fresh. Multi-message MSI puts the vector in the low data bits.
	get_cached_msi_msg(bh->tt.irq_base, &msg);
	data = msg.data | dma->vector;

	hdma_write(bh, HDMA_MSI_STOP_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_STOP_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_ABORT_LOW, msg.address_lo);
	hdma_write(bh, HDMA_MSI_ABORT_HIGH, msg.address_hi);
	hdma_write(bh, HDMA_MSI_MSGD, data);

	hdma_write(bh, HDMA_INT_SETUP, HDMA_INT_SETUP_VALUE);

	if (req->mode == 0) {
		hdma_write(bh, HDMA_CONTROL1, HDMA_CONTROL1_LLEN);
		hdma_write(bh, HDMA_LLP_LOW, lower_32_bits(dma->list_axi));
		hdma_write(bh, HDMA_LLP_HIGH, upper_32_bits(dma->list_axi));
		hdma_write(bh, HDMA_CYCLE_SYNC, HDMA_CYCLE_SYNC_CCS | HDMA_CYCLE_SYNC_CB);

		// The list must be in memory before the doorbell.
		dma_wmb();
		hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_START);
	} else {
		hdma_write(bh, HDMA_CONTROL1, 0);
		req->next = 1;
		dma_start_reg_xfer(bh, &req->lli[0]);
	}

	timeout_ms = min_t(u64, DMA_TIMEOUT_BASE_MS + DIV_ROUND_UP_ULL(req->bytes, SZ_1M),
			   DMA_TIMEOUT_MAX_MS);
	dma->deadline = jiffies + msecs_to_jiffies(timeout_ms);
	mod_delayed_work(system_wq, &dma->timeout_work, msecs_to_jiffies(timeout_ms));
}

static void dma_complete_cmd(struct io_uring_cmd *cmd, unsigned int issue_flags)
{
	struct bh_dma_request *req = *(struct bh_dma_request **)cmd->pdu;
	int result = req->result;

	kvfree(req);
	tt_uring_cmd_done(cmd, result, issue_flags);
}

TT_URING_CMD_TASK_WORK(dma_complete_task_work, dma_complete_cmd)

// Post the CQE of a request that is off the queue, leaving it counted as in
// flight. Safe from any context.
static void dma_post_cqe(struct bh_dma_request *req, int result)
{
	req->result = result;
	// The waiter frees req as soon as it wakes: don't touch it after.
	if (req->done) {
		complete(req->done);
		return;
	}
	io_uring_cmd_complete_in_task(req->cmd, dma_complete_task_work);
}

// End a request that is off the queue. Safe from any context.
static void dma_end_request(struct bh_dma_request *req, int result)
{
	// The engine is done with the sources: the fd may unpin them once
	// it sees the CQE.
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
	dma->nqueued = 0;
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
	} else if (dma->active->mode == 1 && dma->active->next < dma->active->count) {
		// Mode 1: the next descriptor of the same request.
		dma_start_reg_xfer(bh, &dma->active->lli[dma->active->next++]);
		return true;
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
	dma->nqueued = 0;

	spin_unlock_irq(&dma->lock);

	cancel_delayed_work_sync(&dma->timeout_work);

	list_for_each_entry_safe(req, tmp, &failed, node) {
		list_del(&req->node);
		dma_end_request(req, -ENODEV);
	}
}

// Check a request and turn it into list elements. Nothing is split: a request
// that doesn't fit the windows as given is rejected with -ENOSPC.
static int dma_build_request(struct bh_dma *dma, struct bh_dma_request *req,
			     const struct tenstorrent_dma_desc *descs)
{
	u32 i, r;

	for (i = 0; i < req->count; i++) {
		const struct tenstorrent_dma_desc *d = &descs[i];
		struct tenstorrent_noc_tlb_config *region;
		u64 base = d->addr & ~DMA_WINDOW_MASK;
		u64 offset = d->addr & DMA_WINDOW_MASK;

		if (memchr_inv(d->reserved, 0, sizeof(d->reserved)))
			return -EINVAL;

		if (d->size == 0)
			return -EINVAL;

		if (offset + d->size > TENSTORRENT_DMA_WINDOW_SIZE)
			return -ENOSPC;

		for (r = 0; r < req->nregions; r++) {
			region = &req->region[r];
			if (region->addr == base && region->x_end == d->x &&
			    region->y_end == d->y && region->noc == d->noc)
				break;
		}

		if (r == req->nregions) {
			if (r == TENSTORRENT_DMA_WINDOWS)
				return -ENOSPC;

			// As user space's DMA window: relaxed ordering on the
			// unicast-write static VC.
			region = &req->region[r];
			region->addr = base;
			region->x_end = d->x;
			region->y_end = d->y;
			region->noc = d->noc;
			region->static_vc = 1;
			req->nregions++;
		}

		if (req->mode == 2 || req->mode == 3) {
			// Polled: one data window, pointed at region r when the
			// descriptor runs.
			req->lli[i].control = cpu_to_le32(r);
			req->lli[i].dar = cpu_to_le64(TLB_2M_AXI_ADDR(dma->data_tlb[0]) + offset);
		} else {
			req->lli[i].control = cpu_to_le32(LLI_CB);
			req->lli[i].dar = cpu_to_le64(TLB_2M_AXI_ADDR(dma->data_tlb[r]) + offset);
		}
		req->lli[i].size = cpu_to_le32(d->size);
		req->lli[i].sar = cpu_to_le64(d->src);
		req->bytes += d->size;
	}

	return 0;
}

// Modes 2 and 3: run a request in the caller's context, one register-mode
// transfer per descriptor, polling for each to end. The caller holds
// reset_rwsem shared for the whole request, so no reset, suspend or removal
// can start under it and there is nothing to quiesce.
static int dma_run_polled(struct blackhole_device *bh, struct bh_dma_request *req)
{
	struct bh_dma *dma = &bh->dma;
	u32 cur = U32_MAX;
	int ret = 0;
	u32 i;

	mutex_lock(&dma->poll_mutex);

	if (!READ_ONCE(dma->enabled)) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	hdma_write(bh, HDMA_INT_SETUP, HDMA_INT_SETUP_POLLED);

	if (req->mode >= 4) {
		// The whole request as one chain, as mode 0 builds it, but
		// waited for here instead of by MSI.
		struct bh_hdma_lli *list = dma->list;
		ktime_t deadline;
		unsigned int spins = 0;
		u32 status;

		for (i = 0; i < req->nregions; i++)
			blackhole_configure_tlb_2M(bh, dma->data_tlb[i], &req->region[i]);
		ioread32(bh->tlb_regs);

		memcpy(list, req->lli, req->count * sizeof(*list));
		memset(&list[req->count], 0, sizeof(*list));

		hdma_write(bh, HDMA_CONTROL1, HDMA_CONTROL1_LLEN);
		hdma_write(bh, HDMA_LLP_LOW, lower_32_bits(dma->list_axi));
		hdma_write(bh, HDMA_LLP_HIGH, upper_32_bits(dma->list_axi));
		hdma_write(bh, HDMA_CYCLE_SYNC, HDMA_CYCLE_SYNC_CCS | HDMA_CYCLE_SYNC_CB);
		dma_wmb();
		hdma_write(bh, HDMA_DOORBELL, HDMA_DOORBELL_START);

		deadline = ktime_add_ms(ktime_get(), DMA_TIMEOUT_BASE_MS + DIV_ROUND_UP_ULL(req->bytes, SZ_1M));
		for (;;) {
			status = hdma_read(bh, HDMA_INT_STAT);
			if (status & (HDMA_INT_STOP | HDMA_INT_ABORT))
				break;
			if ((++spins & 0xff) == 0) {
				if (ktime_after(ktime_get(), deadline)) {
					status = 0;
					break;
				}
				cond_resched();
			}
			cpu_relax();
		}

		if (status)
			hdma_write(bh, HDMA_INT_CLEAR, status);

		if (!(status & HDMA_INT_STOP) || (status & HDMA_INT_ABORT)) {
			ret = status ? -EIO : -ETIMEDOUT;
			dev_warn_ratelimited(&bh->tt.pdev->dev, "Polled DMA chain failed (status 0x%x)\n", status);
			spin_lock_irq(&dma->lock);
			if (!hdma_reset_channel(bh)) {
				dma->enabled = false;
				dma->stuck = true;
			}
			spin_unlock_irq(&dma->lock);
		}
		goto out;
	}

	hdma_write(bh, HDMA_CONTROL1, 0);

	for (i = 0; i < req->count; i++) {
		const struct bh_hdma_lli *e = &req->lli[i];
		u32 r = le32_to_cpu(e->control);
		ktime_t deadline;
		unsigned int spins = 0;
		u32 status;

		if (r != cur) {
			blackhole_configure_tlb_2M(bh, dma->data_tlb[0], &req->region[r]);
			ioread32(bh->tlb_regs);
			cur = r;
		}

		dma_start_reg_xfer(bh, e);

		deadline = ktime_add_ms(ktime_get(), DMA_POLL_TIMEOUT_MS);
		for (;;) {
			status = hdma_read(bh, HDMA_INT_STAT);
			if (status & (HDMA_INT_STOP | HDMA_INT_ABORT))
				break;
			if ((++spins & 0xff) == 0) {
				if (ktime_after(ktime_get(), deadline)) {
					status = 0;
					break;
				}
				cond_resched();
			}
			cpu_relax();
		}

		if (status)
			hdma_write(bh, HDMA_INT_CLEAR, status);

		if (!(status & HDMA_INT_STOP) || (status & HDMA_INT_ABORT)) {
			ret = status ? -EIO : -ETIMEDOUT;
			dev_warn_ratelimited(&bh->tt.pdev->dev, "Polled DMA failed (status 0x%x, descriptor %u)\n",
					     status, i);
			spin_lock_irq(&dma->lock);
			if (!hdma_reset_channel(bh)) {
				dma->enabled = false;
				dma->stuck = true;
			}
			spin_unlock_irq(&dma->lock);
			break;
		}

		if ((i & 31) == 31)
			cond_resched();
	}

out:
	mutex_unlock(&dma->poll_mutex);
	return ret;
}

// Check a request from user space and build it, counted as in flight for its
// fd. Called with reset_rwsem held shared on a current fd.
static struct bh_dma_request *dma_prepare(struct chardev_private *priv, const struct tenstorrent_dma_write *args)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(priv->device);
	struct bh_dma *dma = &bh->dma;
	struct tenstorrent_dma_desc *descs;
	struct bh_dma_request *req;
	u32 i;
	int ret;

	if (!READ_ONCE(dma->enabled))
		return ERR_PTR(-EOPNOTSUPP);

	if (args->flags != 0 || args->count == 0 || args->count > TENSTORRENT_DMA_MAX_DESCS)
		return ERR_PTR(-EINVAL);

	// Charged to the submitter, as user space decides how many there are.
	req = kvzalloc(struct_size(req, lli, args->count), GFP_KERNEL_ACCOUNT);
	if (!req)
		return ERR_PTR(-ENOMEM);

	req->priv = priv;
	req->count = args->count;
	req->mode = READ_ONCE(bh_dma_mode);

	// Everything is checked and run from this copy.
	descs = kvmalloc_array(args->count, sizeof(*descs), GFP_KERNEL_ACCOUNT);
	if (!descs) {
		ret = -ENOMEM;
		goto err_free_req;
	}

	if (copy_from_user(descs, u64_to_user_ptr(args->descs), args->count * sizeof(*descs))) {
		ret = -EFAULT;
		goto err_free_descs;
	}

	ret = dma_build_request(dma, req, descs);
	if (ret)
		goto err_free_descs;

	// The engine may read only the fd's own pinned or allocated memory.
	// Check it and count the request under the mutex UNPIN_PAGES takes,
	// so nothing the request reads can be unpinned before it ends.
	mutex_lock(&priv->mutex);

	for (i = 0; i < req->count; i++) {
		if (!tenstorrent_is_dma_source(priv, descs[i].src, descs[i].size)) {
			mutex_unlock(&priv->mutex);
			ret = -EINVAL;
			goto err_free_descs;
		}
	}

	atomic_inc(&priv->dma_inflight);
	mutex_unlock(&priv->mutex);

	kvfree(descs);
	return req;

err_free_descs:
	kvfree(descs);
err_free_req:
	kvfree(req);
	return ERR_PTR(ret);
}

// Put a prepared request on the queue and start the engine if idle. On
// failure the request is still the caller's, and no longer counted in flight.
static int dma_enqueue(struct blackhole_device *bh, struct bh_dma_request *req)
{
	struct bh_dma *dma = &bh->dma;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&dma->lock, flags);

	if (!dma->enabled)
		ret = -EOPNOTSUPP;
	else if (dma->nqueued >= TENSTORRENT_DMA_MAX_QUEUED)
		ret = -EBUSY;

	if (ret) {
		spin_unlock_irqrestore(&dma->lock, flags);
		atomic_dec(&req->priv->dma_inflight);
		return ret;
	}

	list_add_tail(&req->node, &dma->queue);
	dma->nqueued++;
	dma_start_locked(bh);
	spin_unlock_irqrestore(&dma->lock, flags);
	return 0;
}

// REVIEW EXPERIMENT: the same request as a plain blocking ioctl. In modes 0
// and 1 it goes through the interrupt-driven queue and sleeps until the MSI
// (or timeout, reset or removal) ends it; in modes 2 and up it polls.
int bh_dma_write_sync(struct chardev_private *priv, const struct tenstorrent_dma_write *args)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(priv->device);
	struct bh_dma_request *req;
	DECLARE_COMPLETION_ONSTACK(done);
	int ret;

	req = dma_prepare(priv, args);
	if (IS_ERR(req))
		return PTR_ERR(req);

	if (req->mode < 2) {
		req->done = &done;
		ret = dma_enqueue(bh, req);
		if (ret) {
			kvfree(req);
			return ret;
		}
		// Uninterruptible: the engine may be reading the sources, and the
		// timeout work ends every request in bounded time. Whoever ended
		// it has already dropped dma_inflight (unless the channel is stuck,
		// where it must stay counted).
		wait_for_completion(&done);
		ret = req->result;
		kvfree(req);
		return ret;
	}

	ret = dma_run_polled(bh, req);
	atomic_dec(&priv->dma_inflight);
	kvfree(req);
	return ret;
}

// Queue a request. Called with reset_rwsem held shared on a current fd.
// Returns -EIOCBQUEUED once the request is queued; its CQE comes later.
int bh_dma_write(struct chardev_private *priv, struct io_uring_cmd *cmd,
		 const struct tenstorrent_dma_write *args)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(priv->device);
	struct bh_dma *dma = &bh->dma;
	struct bh_dma_request *req;
	int ret;

	BUILD_BUG_ON(sizeof(req) > sizeof(cmd->pdu));

	// A shortcut: the count is checked again under the lock.
	if (READ_ONCE(dma->nqueued) >= TENSTORRENT_DMA_MAX_QUEUED)
		return -EBUSY;

	req = dma_prepare(priv, args);
	if (IS_ERR(req))
		return PTR_ERR(req);

	if (req->mode >= 2) {
		// Completes inline: io_uring posts the CQE from the return value.
		ret = dma_run_polled(bh, req);
		atomic_dec(&priv->dma_inflight);
		kvfree(req);
		return ret;
	}

	req->cmd = cmd;
	*(struct bh_dma_request **)cmd->pdu = req;

	ret = dma_enqueue(bh, req);
	if (ret) {
		kvfree(req);
		return ret;
	}

	return -EIOCBQUEUED;
}

#else // !TT_HAVE_URING_CMD

void bh_dma_enable(struct blackhole_device *bh)
{
}

void bh_dma_quiesce(struct tenstorrent_device *tt_dev, bool reachable)
{
}

void bh_dma_interrupt(struct blackhole_device *bh)
{
}

int bh_dma_write(struct chardev_private *priv, struct io_uring_cmd *cmd,
		 const struct tenstorrent_dma_write *args)
{
	return -EOPNOTSUPP;
}

int bh_dma_write_sync(struct chardev_private *priv, const struct tenstorrent_dma_write *args)
{
	return -EOPNOTSUPP;
}

#endif // TT_HAVE_URING_CMD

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
