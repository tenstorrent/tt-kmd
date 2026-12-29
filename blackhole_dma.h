// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_BLACKHOLE_DMA_H_INCLUDED
#define TTDRIVER_BLACKHOLE_DMA_H_INCLUDED

#include <linux/types.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

struct blackhole_device;
struct chardev_private;
struct tenstorrent_device;
struct tenstorrent_dma_transfer;

// Host-to-device DMA on HDMA read channel 1 (TENSTORRENT_IOCTL_DMA_TRANSFER).
struct bh_dma {
	// Set while the engine is off, by the first transfer after that. The list
	// stays allocated until the driver unbinds.
	void *list;			// Engine linked list, coherent
	dma_addr_t list_iova;
	struct page **list_pages;	// For tenstorrent_dma_free_coherent()
	u64 list_axi;			// Engine address of the list
	u32 pf_depth;			// The most list elements the channel may prefetch

	// lock guards everything below. The interrupt handler takes it.
	spinlock_t lock;
	bool enabled;			// The channel is set up and may be used
	bool stuck;			// The channel wouldn't stop and may still be reading
	bool running;			// The engine is running a chain of the first request on queue
	bool stopping;			// That chain is being stopped; its request ends with stop_result
	int stop_result;
	struct list_head queue;		// struct bh_dma_request.node, in submission order
	unsigned long deadline;		// jiffies by which the running chain must be done
	struct delayed_work work;
};

void bh_dma_init(struct blackhole_device *bh);
void bh_dma_cleanup(struct blackhole_device *bh);
bool bh_dma_turn_off(struct blackhole_device *bh);
bool bh_dma_recover(struct blackhole_device *bh);
void bh_dma_quiesce(struct tenstorrent_device *tt_dev, bool reachable);
void bh_dma_interrupt(struct blackhole_device *bh);
bool bh_dma_stop_leftover(struct tenstorrent_device *tt_dev);
long bh_dma_transfer(struct chardev_private *priv, const struct tenstorrent_dma_transfer *args, u32 *error_index);

#endif
