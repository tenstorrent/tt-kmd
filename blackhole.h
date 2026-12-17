// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_BLACKHOLE_H_INCLUDED
#define TTDRIVER_BLACKHOLE_H_INCLUDED

#include <linux/types.h>
#include "device.h"
#include "blackhole_dma.h"

struct blackhole_device {
	struct tenstorrent_device tt;

	struct mutex kernel_tlb_mutex;	// Guards access to kernel_tlb
	u8 __iomem *tlb_regs;   // All TLB registers
	u8 __iomem *kernel_tlb; // Topmost 2M window, reserved for kernel
	u8 __iomem *noc2axi_cfg;
	u8 __iomem *bar2_mapping;

	u8 saved_mps;
	bool mps_saved;

	struct bh_dma dma;
};

#define tt_dev_to_bh_dev(ttdev) \
	container_of((ttdev), struct blackhole_device, tt)

// Firmware that leaves HDMA channel 1 to the host advertises 2 MSI vectors:
// vector 0 for its own MSIs, vector 1 for HDMA completions.
#define BH_MSI_VECTORS 2
#define BH_HDMA_MSI_VECTOR 1

struct tenstorrent_noc_tlb_config;

int blackhole_configure_tlb_2M(struct blackhole_device *bh, int tlb,
			       struct tenstorrent_noc_tlb_config *config);
void blackhole_tlb_2M_image(const struct tenstorrent_noc_tlb_config *config, __le32 words[3]);
bool blackhole_detect_pcie_noc_x(struct blackhole_device *bh, u32 *noc_x);
int blackhole_read_fw_active_config(struct blackhole_device *bh, u32 *value);

#endif
