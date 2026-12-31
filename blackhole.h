// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_BLACKHOLE_H_INCLUDED
#define TTDRIVER_BLACKHOLE_H_INCLUDED

#include <linux/types.h>
#include <linux/workqueue.h>
#include "device.h"
#include "blackhole_dma.h"

// Firmware that leaves HDMA channel 1 to the host advertises 2 MSI vectors:
// vector 0 for its own MSIs, vector 1 for HDMA completions.
#define BH_MSI_VECTORS 2
#define BH_HDMA_MSI_VECTOR 1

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
	// fetches descriptors through. Allocated while dma_users is nonzero, and
	// longer if the engine won't stop. Guarded by chardev_mutex.
	unsigned int dma_tlbs[BH_DMA_TLBS];
	bool dma_tlbs_allocated;
	unsigned int dma_users;	// fds with DMA enabled

	struct bh_dma dma;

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

// The vector HDMA completions use. A host may grant only one, as x86 does without
// interrupt remapping; they then share vector 0 with firmware.
static inline unsigned int blackhole_dma_vector(const struct blackhole_device *bh)
{
	return bh->tt.interrupt_vectors > BH_HDMA_MSI_VECTOR ? BH_HDMA_MSI_VECTOR : 0;
}

int blackhole_configure_tlb_2M(struct blackhole_device *bh, int tlb,
			       struct tenstorrent_noc_tlb_config *config);
bool blackhole_detect_pcie_noc_x(struct blackhole_device *bh, u32 *noc_x);
int blackhole_fw_leaves_hdma_channel(struct blackhole_device *bh, bool *leaves);
bool blackhole_dma_supported(struct blackhole_device *bh);

#endif
