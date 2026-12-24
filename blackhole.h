// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_BLACKHOLE_H_INCLUDED
#define TTDRIVER_BLACKHOLE_H_INCLUDED

#include <linux/types.h>
#include <linux/workqueue.h>
#include "device.h"

#define BH_DMA_DATA_TLBS 8
#define BH_DMA_TLBS (BH_DMA_DATA_TLBS + 1)

struct blackhole_device {
	struct tenstorrent_device tt;

	struct mutex kernel_tlb_mutex;	// Guards access to kernel_tlb
	u8 __iomem *tlb_regs;   // All TLB registers
	u8 __iomem *kernel_tlb; // Topmost 2M window, reserved for kernel
	u8 __iomem *noc2axi_cfg;
	u8 __iomem *bar2_mapping;

	// 2M windows for the HDMA engine: the data windows, then the one it
	// fetches descriptors through. Allocated while dma_users is nonzero.
	// Guarded by chardev_mutex.
	unsigned int dma_tlbs[BH_DMA_TLBS];
	unsigned int dma_users;	// fds with DMA enabled

	u8 saved_mps;
	bool mps_saved;

	// Firmware event ring: on each MSI, copy records firmware appended since
	// the last read into the device's event records, and release them.
	struct delayed_work events_work;
	bool events_enabled;		// events_work may run
	u32 event_ring_addr;		// CSM address of the ring, 0 if none
	u32 event_ring_entries;		// Records the ring holds, a power of 2
	u32 event_ring_entry_size;
	u32 event_ring_rptr;		// Firmware seq of the next record to read
	u32 event_ring_overflow;	// Firmware's overflow count as last read
	struct tenstorrent_event event_batch[TT_EVENT_RING_SIZE];	// One drain's records
};

#define tt_dev_to_bh_dev(ttdev) \
	container_of((ttdev), struct blackhole_device, tt)

#endif
