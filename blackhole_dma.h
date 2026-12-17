// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_BLACKHOLE_DMA_H_INCLUDED
#define TTDRIVER_BLACKHOLE_DMA_H_INCLUDED

#include <linux/types.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "ioctl.h"

struct blackhole_device;
struct chardev_private;
struct tenstorrent_device;
struct bh_dma_request;

// Host-to-device DMA on HDMA read channel 1 (TENSTORRENT_IOCTL_DMA_WRITE).
struct bh_dma {
	// Fixed at probe and held while the driver is bound.
	void *list;			// Engine linked list, coherent; NULL if allocation failed
	dma_addr_t list_iova;

	// Set up by bh_dma_enable() once firmware has left channel 1 to the
	// host, while init_hardware runs.
	u32 pcie_x;			// NOC X of the chip's own PCIe tile
	u64 link_bytes_per_ms;		// Nominal link rate, for the timeout
	unsigned int vector;		// MSI vector the engine signals completion on
	u32 pf_depth;			// Read channel 0's PF_DEPTH: the most a chain may prefetch

	// lock guards everything below. enabled is set only by bh_dma_enable()
	// (init_hardware) and cleared by bh_dma_quiesce() or a channel that won't
	// stop; a submitter tests it without the lock only as a shortcut.
	spinlock_t lock;
	bool enabled;
	bool stuck;			// The channel wouldn't stop; DMA is off until it has
	struct list_head queue;		// Requests waiting for the engine, in order
	struct bh_dma_request *active;	// Request the engine is running, or NULL
	unsigned long deadline;		// jiffies by which active must be done
	struct delayed_work timeout_work;
};

void bh_dma_init(struct blackhole_device *bh);
void bh_dma_cleanup(struct blackhole_device *bh);
void bh_dma_enable(struct blackhole_device *bh);
void bh_dma_quiesce(struct tenstorrent_device *tt_dev, bool reachable);
void bh_dma_resume(struct tenstorrent_device *tt_dev);
void bh_dma_interrupt(struct blackhole_device *bh);
long bh_dma_write(struct chardev_private *priv, struct tenstorrent_dma_write __user *arg);
long bh_dma_write_xy(struct chardev_private *priv, void __user *arg);
bool bh_dma_available(struct tenstorrent_device *tt_dev);

#endif
