// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/bitfield.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/bsearch.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/io-64-nonatomic-lo-hi.h>

#include "blackhole.h"
#include "chardev.h"
#include "pcie.h"
#include "module.h"
#include "msgqueue.h"
#include "tlb.h"
#include "telemetry.h"

#define MAX_MRRS 4096

// Covers the GDDR training fallback, which can take up to 40 seconds.
#define BH_FW_READY_TIMEOUT_MS 60000

#define TLB_2M_WINDOW_COUNT 202
#define TLB_2M_SHIFT 21
#define TLB_2M_WINDOW_SIZE (1 << TLB_2M_SHIFT)
#define TLB_2M_WINDOW_MASK (TLB_2M_WINDOW_SIZE - 1)

#define TLB_4G_WINDOW_COUNT 8	// NB: Not all are guaranteed to be exposed in BAR4; see blackhole_init().
#define TLB_4G_SHIFT 32
#define TLB_4G_WINDOW_SIZE (1UL << TLB_4G_SHIFT)
#define TLB_4G_WINDOW_MASK (TLB_4G_WINDOW_SIZE - 1)

#define TLB_REG_SIZE 12	// Same for 2M and 4G
#define TLB_TOTAL_WINDOW_COUNT (TLB_2M_WINDOW_COUNT + TLB_4G_WINDOW_COUNT)

#define TLB_REGS_START 0x1FC00000   // BAR0
#define TLB_REGS_LEN 0x00001000     // Covers all TLB registers

#define TLB_STRIDED_COUNT 32	// First 32 2M windows support non-rectangular multicast patterns
#define TLB_STRIDED_REG_SIZE 4
#define TLB_STRIDED_REGS_OFFSET (TLB_TOTAL_WINDOW_COUNT * TLB_REG_SIZE)

#define KERNEL_TLB_INDEX (TLB_2M_WINDOW_COUNT - 1)	// Last 2M window is ours
#define KERNEL_TLB_START (KERNEL_TLB_INDEX * TLB_2M_WINDOW_SIZE)
#define KERNEL_TLB_LEN TLB_2M_WINDOW_SIZE

#define NOC2AXI_CFG_START 0x1FD00000
#define NOC2AXI_CFG_LEN 0x00100000
#define NOC_ID_OFFSET 0x4044
#define NOC_STATUS_OFFSET 0x4200
#define NOC1_NOC2AXI_OFFSET 0x10000

// this points to outbound NOC_TLB_62 configured by CMFW
#define PCIE_DBI_ADDR 0xF800000000000000ULL

// ARC owns telemetry
#define ARC_X 8
#define ARC_Y 0
#define RESET_SCRATCH(N) (0x80030400 + ((N) * 4))
#define ARC_TELEMETRY_PTR RESET_SCRATCH(13)
#define ARC_TELEMETRY_DATA RESET_SCRATCH(12)

// ARC FW has a messaging interface, see msgqueue.c in tt-zephyr-platforms.git
#define ARC_MSG_QCB_PTR RESET_SCRATCH(11) // Message Queue Control Block
#define ARC_MSI_FIFO 0x800B0000           // Write 0 to trigger the ARC message queue processor
#define ARC_MSG_READY_MS 500              // Wait this long for ARC to be ready for message queue operations
#define ARC_MSG_TYPE_ASIC_STATE0 0xA0
#define ARC_MSG_TYPE_ASIC_STATE3 0xA3
#define ARC_MSG_TYPE_SET_WDT_TIMEOUT 0xC1
#define ARC_MSG_TYPE_TRIGGER_RESET 0x56
#define ARC_MSG_TYPE_POWER_SETTING 0x21
#define ARC_MSG_TYPE_TEST 0x90
#define ARC_MSG_TYPE_FW_LOG 0xC7          // TT_SMC_MSG_TT_PCIE_LOG
#define ARC_BOOT_STATUS RESET_SCRATCH(2)
#define ARC_BOOT_STATUS_READY_FOR_MSG 0x1
#define ARC_BOOT_STATUS_HW_INIT GENMASK(2, 1)
#define ARC_BOOT_STATUS_HW_INIT_STARTED 1
#define ARC_ERROR_STATUS0 RESET_SCRATCH(4)
#define ARC_ERROR_STATUS0_CABLE_FAULT BIT(1)

// Firmware event ring, found through TELEMETRY_EVENT_RING_ADDR: a 32-byte
// header, then num_entries records of entry_size bytes.  Firmware appends at
// wptr and we read from rptr, both free-running; record s is in entry
// s % num_entries.  overflow counts records firmware dropped when full.
#define EVENT_RING_MAGIC 0x54455652	// "TEVR"
#define EVENT_RING_VERSION 1
#define EVENT_RING_VERSION_OFFSET 4
#define EVENT_RING_ENTRY_SIZE_OFFSET 8
#define EVENT_RING_NUM_ENTRIES_OFFSET 12
#define EVENT_RING_WPTR_OFFSET 16
#define EVENT_RING_RPTR_OFFSET 20	// The one field we write
#define EVENT_RING_OVERFLOW_OFFSET 24
#define EVENT_RING_HEADER_SIZE 32
#define EVENT_RING_RECORD_WORDS 8	// seq, type | source << 16, cause, data[3], timestamp lo, hi
#define EVENTS_RETRY_MS 10	// Retry a drain this soon if reset_rwsem was busy

// Sub-commands carried in byte 1 of the ARC_MSG_TYPE_FW_LOG header.
#define FW_LOG_SUBCMD_SETUP   0x1
#define FW_LOG_SUBCMD_RELEASE 0x2

#define IATU_BASE 0x1000	// Relative to the start of BAR2
#define IATU_OUTBOUND 0
#define IATU_OUTBOUND_REGIONS 16
#define IATU_REGION_STRIDE 0x100
#define IATU_REGION_CTRL_1_OUTBOUND 0x00
#define IATU_REGION_CTRL_2_OUTBOUND 0x04
#define IATU_LOWER_BASE_ADDR_OUTBOUND 0x08
#define IATU_UPPER_BASE_ADDR_OUTBOUND 0x0C
#define IATU_LOWER_LIMIT_ADDR_OUTBOUND 0x10
#define IATU_LOWER_TARGET_ADDR_OUTBOUND 0x14
#define IATU_UPPER_TARGET_ADDR_OUTBOUND 0x18
#define IATU_REGION_CTRL_3_OUTBOUND 0x1C
#define IATU_UPPER_LIMIT_ADDR_OUTBOUND 0x20

// IATU_REGION_CTRL_1_OUTBOUND fields
#define INCREASE_REGION_SIZE (1 << 13)

// IATU_REGION_CTRL_2_OUTBOUND fields
#define REGION_EN (1 << 31)

#ifndef SZ_1T
#define SZ_1T 0x10000000000ULL
#endif

#define WRITE_IATU_REG(wh_dev, direction, region, reg, value) \
	write_iatu_reg(wh_dev, IATU_##direction, region, \
		       IATU_##reg##_##direction, (value))

static void write_iatu_reg(struct blackhole_device *bh_dev, unsigned direction,
			   unsigned region, unsigned reg, u32 value) {
	u32 offset = IATU_BASE + (2 * region + direction) * IATU_REGION_STRIDE
		   + reg;

	iowrite32(value, bh_dev->bar2_mapping + offset);
}

struct TLB_2M_REG {
	union {
		struct {
			u32 low32;
			u32 mid32;
			u32 high32;
		};
		// packed to make y_start straddle mid32 and high32
		struct __attribute__((packed)) {
			u64 address : 43;
			u64 x_end : 6;
			u64 y_end : 6;
			u64 x_start : 6;
			u64 y_start : 6;
			u64 noc : 2;
			u64 multicast : 1;
			u64 ordering : 2;
			u64 linked : 1;
			u64 use_static_vc : 1;
			u64 stream_header : 1;
			u64 static_vc : 3;
			u64 reserved : 18;
		};
	};
};
static_assert(sizeof(struct TLB_2M_REG) == TLB_REG_SIZE, "TLB_2M_REG size mismatch");

struct TLB_4G_REG {
	union {
		struct {
			u32 low32;
			u32 mid32;
			u32 high32;
		};
		struct __attribute__((packed)) {
			u32 address : 32;
			u32 x_end : 6;
			u32 y_end : 6;
			u32 x_start : 6;
			u32 y_start : 6;
			u32 noc : 2;
			u32 multicast : 1;
			u32 ordering : 2;
			u32 linked : 1;
			u32 use_static_vc : 1;
			u32 stream_header : 1;
			u32 static_vc : 3;
			u32 reserved : 29;
		};
	};
};
static_assert(sizeof(struct TLB_4G_REG) == TLB_REG_SIZE, "TLB_4G_REG size mismatch");

static int blackhole_configure_tlb_2M(struct blackhole_device *bh, int tlb,
				      struct tenstorrent_noc_tlb_config *config)
{
	u8 __iomem *regs = bh->tlb_regs + (tlb * TLB_REG_SIZE);
	struct TLB_2M_REG reg = { 0 };

	// Not possible to program a 2M window that doesn't start on a 2M boundary.
	if (config->addr & TLB_2M_WINDOW_MASK)
		return -EINVAL;

	reg.address = config->addr >> TLB_2M_SHIFT;
	reg.x_end = config->x_end;
	reg.y_end = config->y_end;
	reg.x_start = config->x_start;
	reg.y_start = config->y_start;
	reg.noc = config->noc;
	reg.multicast = config->mcast;
	reg.ordering = config->ordering;
	reg.linked = config->linked;
	reg.use_static_vc = config->static_vc;

	iowrite32(reg.low32, regs + 0);
	iowrite32(reg.mid32, regs + 4);
	iowrite32(reg.high32, regs + 8);

	// Strided TLB configuration is unsupported by the CONFIGURE_TLB API.
	// Write zero to clear any strided configuration set by alternate means.
	if (tlb < TLB_STRIDED_COUNT) {
		u8 __iomem *strided_reg = bh->tlb_regs + TLB_STRIDED_REGS_OFFSET + (tlb * TLB_STRIDED_REG_SIZE);
		iowrite32(0, strided_reg);
	}

	return 0;
}

static int blackhole_configure_tlb_4G(struct blackhole_device *bh, int tlb,
				      struct tenstorrent_noc_tlb_config *config)
{
	u8 __iomem *regs = bh->tlb_regs + (tlb * TLB_REG_SIZE);
	struct TLB_4G_REG reg = { 0 };

	// Not possible to program a 4G window that doesn't start on a 4G boundary.
	if (config->addr & TLB_4G_WINDOW_MASK)
		return -EINVAL;

	reg.address = config->addr >> TLB_4G_SHIFT;
	reg.x_end = config->x_end;
	reg.y_end = config->y_end;
	reg.x_start = config->x_start;
	reg.y_start = config->y_start;
	reg.noc = config->noc;
	reg.multicast = config->mcast;
	reg.ordering = config->ordering;
	reg.linked = config->linked;
	reg.use_static_vc = config->static_vc;

	iowrite32(reg.low32, regs + 0);
	iowrite32(reg.mid32, regs + 4);
	iowrite32(reg.high32, regs + 8);

	return 0;
}

static u8 __iomem *bh_configure_kernel_tlb(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc)
{
	struct tenstorrent_noc_tlb_config config = { 0 };
	u64 offset = addr & TLB_2M_WINDOW_MASK;

	config.addr = addr & ~TLB_2M_WINDOW_MASK;
	config.x_end = x;
	config.y_end = y;
	config.ordering	= 1; // strict
	config.noc = noc;

	blackhole_configure_tlb_2M(bh, KERNEL_TLB_INDEX, &config);
	return bh->kernel_tlb + offset;
}

static int blackhole_noc_read(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, void *value, u32 width, int noc)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u8 __iomem *tlb_window;
	int ret = 0;

	mutex_lock(&bh->kernel_tlb_mutex);

	tlb_window = bh_configure_kernel_tlb(bh, x, y, addr, noc);

	switch (width) {
	case 1: *(u8  *)value = ioread8(tlb_window);  break;
	case 2: *(u16 *)value = ioread16(tlb_window); break;
	case 4: *(u32 *)value = ioread32(tlb_window); break;
	case 8: *(u64 *)value = ioread64(tlb_window); break;
	default: ret = -EINVAL; break;
	}

	mutex_unlock(&bh->kernel_tlb_mutex);

	return ret;
}

static int blackhole_noc_write(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, const void *value, u32 width,
			       int noc)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u8 __iomem *tlb_window;
	int ret = 0;

	mutex_lock(&bh->kernel_tlb_mutex);

	tlb_window = bh_configure_kernel_tlb(bh, x, y, addr, noc);

	switch (width) {
	case 1: iowrite8(*(const u8  *)value, tlb_window);  break;
	case 2: iowrite16(*(const u16 *)value, tlb_window); break;
	case 4: iowrite32(*(const u32 *)value, tlb_window); break;
	case 8: iowrite64(*(const u64 *)value, tlb_window); break;
	default: ret = -EINVAL; break;
	}

	mutex_unlock(&bh->kernel_tlb_mutex);

	return ret;
}

static u32 noc_read32(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc)
{
	u32 val = 0;

	blackhole_noc_read(&bh->tt, x, y, addr, &val, sizeof(val), noc);

	return val;
}

static void blackhole_report_cable_fault(struct blackhole_device *bh)
{
	u32 error_status0 = noc_read32(bh, ARC_X, ARC_Y, ARC_ERROR_STATUS0, 0);

	if (error_status0 == U32_MAX)
		return;

	if (error_status0 & ARC_ERROR_STATUS0_CABLE_FAULT)
		dev_err(&bh->tt.pdev->dev,
			"Firmware reported a power cable fault (error status 0x%08x); "
			"shut down the system and check that the 12V-2x6 power cable is fully seated\n",
			error_status0);
}

static void noc_write32(struct blackhole_device *bh, u32 x, u32 y, u64 addr, u32 data, int noc)
{
	blackhole_noc_write(&bh->tt, x, y, addr, &data, sizeof(data), noc);
}

static int csm_read32(struct blackhole_device *bh, u64 addr, u32 *value)
{
	if (!is_range_within_csm(addr, sizeof(u32)))
		return -EINVAL;

	*value = noc_read32(bh, ARC_X, ARC_Y, addr, 0);
	return 0;
}

static int csm_write32(struct blackhole_device *bh, u64 addr, u32 value)
{
	if (!is_range_within_csm(addr, sizeof(u32)))
		return -EINVAL;

	noc_write32(bh, ARC_X, ARC_Y, addr, value, 0);
	return 0;
}

static int blackhole_csm_read32(struct tenstorrent_device *tt_dev, u64 addr, u32 *value)
{
	return csm_read32(tt_dev_to_bh_dev(tt_dev), addr, value);
}

static int blackhole_csm_write32(struct tenstorrent_device *tt_dev, u64 addr, u32 value)
{
	return csm_write32(tt_dev_to_bh_dev(tt_dev), addr, value);
}

// BH has two PCIE instances, the function reads NOC ID to find out which one is active
static bool blackhole_detect_pcie_noc_x(struct blackhole_device *bh, u32 *noc_x) {
	*noc_x = ioread32(bh->noc2axi_cfg + NOC_ID_OFFSET) & 0x3F;
	return (*noc_x == 2 || *noc_x == 11);
}

static void blackhole_save_reset_state(struct tenstorrent_device *tt_dev) {
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 x;
	u32 y = 0;
	u32 device_control;

	if (!blackhole_detect_pcie_noc_x(bh, &x))
		return;

	device_control = noc_read32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, 0);
	bh->saved_mps = FIELD_GET(PCI_EXP_DEVCTL_PAYLOAD, device_control);
	bh->mps_saved = true;
}

static void blackhole_restore_reset_state(struct tenstorrent_device *tt_dev) {
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 x;
	u32 y = 0;
	u32 device_control;

	if (!bh->mps_saved)
		return;

	if (!blackhole_detect_pcie_noc_x(bh, &x))
		return;

	device_control = noc_read32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, 0);
	device_control &= ~PCI_EXP_DEVCTL_PAYLOAD;
	device_control |= FIELD_PREP(PCI_EXP_DEVCTL_PAYLOAD, bh->saved_mps);
	noc_write32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, device_control, 0);
}

static ssize_t bh_show_pcie_single_counter(struct device *dev, char *buf, u32 counter_offset, int noc)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u64 offset = NOC_STATUS_OFFSET + (4 * counter_offset) + (noc * NOC1_NOC2AXI_OFFSET);
	u32 value;
	ssize_t r;

	// The group outlives the detach and spans resets; serialize against
	// both the remove handler and the reset window.
	down_read(&tt_dev->reset_rwsem);

	if (tt_dev->detached) {
		r = -ENODEV;
		goto out;
	}

	if (tt_dev->needs_hw_init) {
		r = -ENODATA;
		goto out;
	}

	value = ioread32(bh->noc2axi_cfg + offset);
	r = scnprintf(buf, PAGE_SIZE, "%u\n", value);

out:
	up_read(&tt_dev->reset_rwsem);
	return r;
}

// The pair are for NOC0 and NOC1; counters for each NOC exposed separately.
#define BH_PCIE_COUNTER_ATTR_RO_PAIR(_base_name_str, _counter_type_id_const) \
static ssize_t _base_name_str##0_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	return bh_show_pcie_single_counter(dev, buf, _counter_type_id_const, 0); \
} \
static ssize_t _base_name_str##1_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	return bh_show_pcie_single_counter(dev, buf, _counter_type_id_const, 1); \
} \
static DEVICE_ATTR_RO(_base_name_str##0); \
static DEVICE_ATTR_RO(_base_name_str##1)

#define SLV_POSTED_WR_DATA_WORD_RECEIVED 0x39
#define SLV_NONPOSTED_WR_DATA_WORD_RECEIVED 0x38
#define SLV_RD_DATA_WORD_SENT 0x33
#define MST_POSTED_WR_DATA_WORD_SENT 0x9
#define MST_NONPOSTED_WR_DATA_WORD_SENT 0x8
#define MST_RD_DATA_WORD_RECEIVED 0x3

BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_posted_wr_data_word_received, SLV_POSTED_WR_DATA_WORD_RECEIVED);
BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_nonposted_wr_data_word_received, SLV_NONPOSTED_WR_DATA_WORD_RECEIVED);
BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_rd_data_word_sent, SLV_RD_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_posted_wr_data_word_sent, MST_POSTED_WR_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_nonposted_wr_data_word_sent, MST_NONPOSTED_WR_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_rd_data_word_received, MST_RD_DATA_WORD_RECEIVED);

#define ATTR_LIST(name) (&dev_attr_##name.attr)

static struct attribute *bh_pcie_perf_counters_attrs[] = {
	ATTR_LIST(slv_posted_wr_data_word_received0),
	ATTR_LIST(slv_nonposted_wr_data_word_received0),
	ATTR_LIST(slv_rd_data_word_sent0),
	ATTR_LIST(mst_posted_wr_data_word_sent0),
	ATTR_LIST(mst_nonposted_wr_data_word_sent0),
	ATTR_LIST(mst_rd_data_word_received0),
	ATTR_LIST(slv_posted_wr_data_word_received1),
	ATTR_LIST(slv_nonposted_wr_data_word_received1),
	ATTR_LIST(slv_rd_data_word_sent1),
	ATTR_LIST(mst_posted_wr_data_word_sent1),
	ATTR_LIST(mst_nonposted_wr_data_word_sent1),
	ATTR_LIST(mst_rd_data_word_received1),
	NULL,
};

static const struct attribute_group bh_pcie_perf_counters_group = {
	.name = "pcie_perf_counters",
	.attrs = bh_pcie_perf_counters_attrs,
};

static const struct attribute_group *bh_dev_groups[] = {
	&bh_pcie_perf_counters_group,
	NULL,
};

static const struct tt_hwmon_label bh_hwmon_labels[] = {
	{ "asic_temp", hwmon_temp,  hwmon_temp_label  },
	{ "vcore",     hwmon_in,    hwmon_in_label    },
	{ "current",   hwmon_curr,  hwmon_curr_label  },
	{ "power",     hwmon_power, hwmon_power_label },
	{ "fan_rpm",   hwmon_fan,   hwmon_fan_label   },
	{ NULL },	// sentinel
};

static const struct tt_hwmon_attr bh_hwmon_attrs[] = {
	{ TELEMETRY_ASIC_TEMP,          hwmon_temp,  hwmon_temp_input  },
	{ TELEMETRY_THM_LIMIT_THROTTLE, hwmon_temp,  hwmon_temp_max    },
	{ TELEMETRY_THM_LIMIT_SHUTDOWN, hwmon_temp,  hwmon_temp_crit   },
	{ TELEMETRY_VCORE,              hwmon_in,    hwmon_in_input    },
	{ TELEMETRY_VDD_LIMITS,         hwmon_in,    hwmon_in_max      },
	{ TELEMETRY_CURRENT,            hwmon_curr,  hwmon_curr_input  },
	{ TELEMETRY_TDC_LIMIT_MAX,      hwmon_curr,  hwmon_curr_max    },
	{ TELEMETRY_POWER,              hwmon_power, hwmon_power_input },
	{ TELEMETRY_TDP_LIMIT_MAX,      hwmon_power, hwmon_power_max   },
	{ TELEMETRY_FAN_RPM,            hwmon_fan,   hwmon_fan_input   },
	{ 0 },	// sentinel
};

static int bh_telemetry_attr_read(struct device *dev, struct device_attribute *attr, u32 *value)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);

	return tt_telemetry_read32(tt_dev, data->tag_id, value);
}

// The names below follow the firmware's enums; the order is firmware ABI.

// enum aiclk_arb_min: each requests a floor, the highest wins.
static const char *const bh_aiclk_arb_min_names[] = {
	"fmin", "busy",
};

// enum aiclk_arb_max: each imposes a ceiling, the lowest wins.
static const char *const bh_aiclk_arb_max_names[] = {
	"fmax", "tdp", "fast_tdc", "tdc", "thm", "board_power", "voltage",
	"gddr_thm", "doppler_slow", "doppler_critical", "host_fmax",
};

// enum targ_freq_reason
static const char *const bh_aiclk_reason_names[] = {
	"min_arb", "max_arb", "fmin", "sweep", "forced",
};

// telemetry_feature_flags_bits_0_t
static const char *const bh_fw_feature_names[] = {
	"kernel_nops_at_aiclk_fmin", "gddr_therm_trip", "extended_board_id",
	"hdma_host_channel_1", "device_events",
};

// bh_pcie_mode_t
static const char *const bh_pcie_mode_names[] = {
	"disabled", "endpoint", "root_port",
};

// Print the name for index, or the index itself if firmware is newer than
// the table.
static ssize_t bh_emit_name(char *buf, ssize_t len, const char *const *names, size_t count,
			    const char *unknown_prefix, u32 index)
{
	if (index < count)
		return sysfs_emit_at(buf, len, "%s", names[index]);

	return sysfs_emit_at(buf, len, "%s%u", unknown_prefix, index);
}

// AICLK_ARB_MIN and AICLK_ARB_MAX: the effective limit in MHz and the arbiter
// that set it, as "<MHz> <arbiter>".
static ssize_t bh_show_aiclk_arb(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	bool is_min = data->tag_id == TELEMETRY_AICLK_ARB_MIN;
	const char *const *names = is_min ? bh_aiclk_arb_min_names : bh_aiclk_arb_max_names;
	size_t count = is_min ? ARRAY_SIZE(bh_aiclk_arb_min_names) : ARRAY_SIZE(bh_aiclk_arb_max_names);
	ssize_t len;
	u32 value;
	int r;

	r = bh_telemetry_attr_read(dev, attr, &value);
	if (r)
		return r;

	len = sysfs_emit(buf, "%u ", value & 0xFFFF);
	len += bh_emit_name(buf, len, names, count, "arb", value >> 16);
	return len + sysfs_emit_at(buf, len, "\n");
}

// AICLK_PPM_INFO: why AICLK has its current target, as "<reason>", followed
// by " <arbiter>" when the reason is an arbiter.
static ssize_t bh_show_aiclk_ppm_info(struct device *dev, struct device_attribute *attr, char *buf)
{
	u32 value, arbiter, reason;
	ssize_t len;
	int r;

	r = bh_telemetry_attr_read(dev, attr, &value);
	if (r)
		return r;

	arbiter = value & 0xFFFF;
	reason = value >> 16;

	len = bh_emit_name(buf, 0, bh_aiclk_reason_names, ARRAY_SIZE(bh_aiclk_reason_names), "reason", reason);
	if (reason == 0) {
		len += sysfs_emit_at(buf, len, " ");
		len += bh_emit_name(buf, len, bh_aiclk_arb_min_names, ARRAY_SIZE(bh_aiclk_arb_min_names), "arb", arbiter);
	} else if (reason == 1) {
		len += sysfs_emit_at(buf, len, " ");
		len += bh_emit_name(buf, len, bh_aiclk_arb_max_names, ARRAY_SIZE(bh_aiclk_arb_max_names), "arb", arbiter);
	}

	return len + sysfs_emit_at(buf, len, "\n");
}

// Bitmask tags: the names of the set bits, space-separated.  Nothing set
// prints an empty line.
static ssize_t bh_show_flag_names(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	const char *const *names;
	unsigned long value;
	ssize_t len = 0;
	size_t count;
	unsigned int bit;
	u32 raw;
	int r;

	switch (data->tag_id) {
	case TELEMETRY_ENABLED_MIN_ARB:
		names = bh_aiclk_arb_min_names;
		count = ARRAY_SIZE(bh_aiclk_arb_min_names);
		break;
	case TELEMETRY_ENABLED_MAX_ARB:
		names = bh_aiclk_arb_max_names;
		count = ARRAY_SIZE(bh_aiclk_arb_max_names);
		break;
	default:
		names = bh_fw_feature_names;
		count = ARRAY_SIZE(bh_fw_feature_names);
		break;
	}

	r = bh_telemetry_attr_read(dev, attr, &raw);
	if (r)
		return r;

	value = raw;
	for_each_set_bit(bit, &value, 32) {
		if (len)
			len += sysfs_emit_at(buf, len, " ");
		len += bh_emit_name(buf, len, names, count, "bit", bit);
	}

	return len + sysfs_emit_at(buf, len, "\n");
}

// PCIE_USAGE: the mode of each of the two PCIe controllers, 2 bits each.
static ssize_t bh_show_pcie_usage(struct device *dev, struct device_attribute *attr, char *buf)
{
	ssize_t len;
	u32 value;
	int r;

	r = bh_telemetry_attr_read(dev, attr, &value);
	if (r)
		return r;

	len = bh_emit_name(buf, 0, bh_pcie_mode_names, ARRAY_SIZE(bh_pcie_mode_names), "mode", value & 0x3);
	len += sysfs_emit_at(buf, len, " ");
	len += bh_emit_name(buf, len, bh_pcie_mode_names, ARRAY_SIZE(bh_pcie_mode_names), "mode", (value >> 2) & 0x3);
	return len + sysfs_emit_at(buf, len, "\n");
}

// GDDR_FW_VERSION: major in the upper half, minor in the lower.
static ssize_t bh_show_gddr_fw_ver(struct device *dev, struct device_attribute *attr, char *buf)
{
	u32 value;
	int r;

	r = bh_telemetry_attr_read(dev, attr, &value);
	if (r)
		return r;

	return sysfs_emit(buf, "%u.%u\n", value >> 16, value & 0xFFFF);
}

// FAN_SPEED: target duty cycle in percent.
static ssize_t bh_show_fan_speed(struct device *dev, struct device_attribute *attr, char *buf)
{
	u32 value;
	int r;

	r = bh_telemetry_attr_read(dev, attr, &value);
	if (r)
		return r;

	if (value == 0xFFFFFFFF)
		return -ENODATA; // Firmware reports fan control disabled

	return sysfs_emit(buf, "%u\n", value);
}

#define BH_TELEM_ATTR(_name, _show) __ATTR(_name, S_IRUGO, _show, NULL)

// One field per GDDR instance.  Each of the 4 tags carries two instances, in
// its lower and upper halves.
#define BH_GDDR_PAIR_FIELDS(shift, width) .num_tags = 4, TT_SYSFS_FIELDS(shift, width, 16, 2)

static struct tenstorrent_sysfs_attr bh_sysfs_attributes[] = {
	// Identity
	{ TELEMETRY_BOARD_ID, BH_TELEM_ATTR(tt_serial, tt_sysfs_show_u64_hex), .num_tags = 2 },
	{ TELEMETRY_BOARD_ID, BH_TELEM_ATTR(tt_card_type, tt_sysfs_show_card_type) },
	{ TELEMETRY_ASIC_ID, BH_TELEM_ATTR(tt_asic_id, tt_sysfs_show_u64_hex), .num_tags = 2 },
	{ TELEMETRY_ASIC_LOCATION, BH_TELEM_ATTR(tt_asic_location, tt_sysfs_show_u32_dec) },

	// Firmware
	{ TELEMETRY_FLASH_BUNDLE_VERSION, BH_TELEM_ATTR(tt_fw_bundle_ver, tt_sysfs_show_u32_ver) },
	{ TELEMETRY_BM_APP_FW_VERSION, BH_TELEM_ATTR(tt_m3app_fw_ver, tt_sysfs_show_u32_ver) },
	{ TELEMETRY_BM_BL_FW_VERSION, BH_TELEM_ATTR(tt_m3bl_fw_ver, tt_sysfs_show_u32_ver) },
	{ TELEMETRY_CM_FW_VERSION, BH_TELEM_ATTR(tt_arc_fw_ver, tt_sysfs_show_u32_ver) },
	{ TELEMETRY_ETH_FW_VERSION, BH_TELEM_ATTR(tt_eth_fw_ver, tt_sysfs_show_u32_ver) },
	{ TELEMETRY_GDDR_FW_VERSION, BH_TELEM_ATTR(tt_gddr_fw_ver, bh_show_gddr_fw_ver) },
	{ TELEMETRY_FW_CAPABILITIES_0, BH_TELEM_ATTR(tt_fw_capabilities, bh_show_flag_names) },
	{ TELEMETRY_FW_ACTIVE_CONFIG_0, BH_TELEM_ATTR(tt_fw_active_config, bh_show_flag_names) },
	{ TELEMETRY_TIMER_HEARTBEAT, BH_TELEM_ATTR(tt_heartbeat, tt_sysfs_show_u32_dec) },

	// Clocks
	{ TELEMETRY_AICLK, BH_TELEM_ATTR(tt_aiclk, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_AXICLK, BH_TELEM_ATTR(tt_axiclk, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_ARCCLK, BH_TELEM_ATTR(tt_arcclk, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_L2CPUCLK0, BH_TELEM_ATTR(tt_l2cpuclk0, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_L2CPUCLK1, BH_TELEM_ATTR(tt_l2cpuclk1, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_L2CPUCLK2, BH_TELEM_ATTR(tt_l2cpuclk2, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_L2CPUCLK3, BH_TELEM_ATTR(tt_l2cpuclk3, tt_sysfs_show_u32_dec) },

	// AICLK arbitration and throttling
	{ TELEMETRY_AICLK_LIMIT_MAX, BH_TELEM_ATTR(tt_aiclk_limit_max, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_HOST_AICLK_LIMIT, BH_TELEM_ATTR(tt_host_aiclk_limit, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_AICLK_ARB_MIN, BH_TELEM_ATTR(tt_aiclk_arb_min, bh_show_aiclk_arb) },
	{ TELEMETRY_AICLK_ARB_MAX, BH_TELEM_ATTR(tt_aiclk_arb_max, bh_show_aiclk_arb) },
	{ TELEMETRY_ENABLED_MIN_ARB, BH_TELEM_ATTR(tt_enabled_min_arb, bh_show_flag_names) },
	{ TELEMETRY_ENABLED_MAX_ARB, BH_TELEM_ATTR(tt_enabled_max_arb, bh_show_flag_names) },
	{ TELEMETRY_AICLK_PPM_INFO, BH_TELEM_ATTR(tt_aiclk_ppm_info, bh_show_aiclk_ppm_info) },
	{ TELEMETRY_NOP_START_COUNT, BH_TELEM_ATTR(tt_nop_start_count, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_NOP_ON_DURATION, BH_TELEM_ATTR(tt_nop_on_duration, tt_sysfs_show_u32_dec) },

	// Power and cooling
	{ TELEMETRY_INPUT_POWER, BH_TELEM_ATTR(tt_input_power, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_BOARD_POWER_LIMIT, BH_TELEM_ATTR(tt_board_power_limit, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_GDDR_WEST_IO_POWER, BH_TELEM_ATTR(tt_gddr_west_io_power, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_GDDR_EAST_IO_POWER, BH_TELEM_ATTR(tt_gddr_east_io_power, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_FAN_SPEED, BH_TELEM_ATTR(tt_fan_speed, bh_show_fan_speed) },
	{ TELEMETRY_THERM_TRIP_COUNT, BH_TELEM_ATTR(tt_therm_trip_count, tt_sysfs_show_u32_dec) },

	// Enabled (not harvested) tiles and chip configuration
	{ TELEMETRY_ENABLED_TENSIX_COL, BH_TELEM_ATTR(tt_enabled_tensix_col, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 1, 32) },
	{ TELEMETRY_ENABLED_ETH, BH_TELEM_ATTR(tt_enabled_eth, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 1, 32) },
	{ TELEMETRY_ENABLED_GDDR, BH_TELEM_ATTR(tt_enabled_gddr, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 1, 32) },
	{ TELEMETRY_ENABLED_L2CPU, BH_TELEM_ATTR(tt_enabled_l2cpu, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 1, 32) },
	{ TELEMETRY_PCIE_USAGE, BH_TELEM_ATTR(tt_pcie_usage, bh_show_pcie_usage) },
	{ TELEMETRY_NOC_TRANSLATION, BH_TELEM_ATTR(tt_noc_translation, tt_sysfs_show_u32_dec) },

	// Ethernet: heartbeats in the lower half, link state in the upper.
	{ TELEMETRY_ETH_LIVE_STATUS, BH_TELEM_ATTR(tt_eth_heartbeat, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 1, 16) },
	{ TELEMETRY_ETH_LIVE_STATUS, BH_TELEM_ATTR(tt_eth_link_up, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(16, 1, 1, 16) },

	// GDDR.  GDDR_STATUS and GDDR_UNCORR_ERRS interleave two flags per
	// instance.
	{ TELEMETRY_GDDR_SPEED, BH_TELEM_ATTR(tt_gddr_speed, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_GDDR_STATUS, BH_TELEM_ATTR(tt_gddr_training_complete, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 2, 8) },
	{ TELEMETRY_GDDR_STATUS, BH_TELEM_ATTR(tt_gddr_error, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(1, 1, 2, 8) },
	{ TELEMETRY_GDDR_STATUS, BH_TELEM_ATTR(tt_gddr_bist_complete, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(16, 1, 2, 8) },
	{ TELEMETRY_GDDR_STATUS, BH_TELEM_ATTR(tt_gddr_bist_failed, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(17, 1, 2, 8) },
	{ TELEMETRY_GDDR_TEMP, BH_TELEM_ATTR(tt_gddr_temp_bottom, tt_sysfs_show_fields_dec),
	  BH_GDDR_PAIR_FIELDS(0, 8) },
	{ TELEMETRY_GDDR_TEMP, BH_TELEM_ATTR(tt_gddr_temp_top, tt_sysfs_show_fields_dec),
	  BH_GDDR_PAIR_FIELDS(8, 8) },
	{ TELEMETRY_MAX_GDDR_TEMP, BH_TELEM_ATTR(tt_max_gddr_temp, tt_sysfs_show_u32_dec) },
	{ TELEMETRY_GDDR_CORR_ERRS, BH_TELEM_ATTR(tt_gddr_corr_rd_errs, tt_sysfs_show_fields_dec),
	  BH_GDDR_PAIR_FIELDS(0, 8) },
	{ TELEMETRY_GDDR_CORR_ERRS, BH_TELEM_ATTR(tt_gddr_corr_wr_errs, tt_sysfs_show_fields_dec),
	  BH_GDDR_PAIR_FIELDS(8, 8) },
	{ TELEMETRY_GDDR_UNCORR_ERRS, BH_TELEM_ATTR(tt_gddr_uncorr_rd_errs, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(0, 1, 2, 8) },
	{ TELEMETRY_GDDR_UNCORR_ERRS, BH_TELEM_ATTR(tt_gddr_uncorr_wr_errs, tt_sysfs_show_bitlist),
	  TT_SYSFS_FIELDS(1, 1, 2, 8) },
};

static const struct hwmon_channel_info *bh_hwmon_channel_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_MAX | HWMON_T_CRIT),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT | HWMON_I_LABEL | HWMON_I_MAX),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT | HWMON_C_LABEL | HWMON_C_MAX),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT | HWMON_P_LABEL | HWMON_P_MAX),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_LABEL),
	NULL,
};

static const struct hwmon_chip_info bh_hwmon_chip_info = {
	.ops = &tt_hwmon_ops,
	.info = bh_hwmon_channel_info,
};

static int blackhole_read_telemetry_tag(struct tenstorrent_device *tt_dev, u64 address, u32 *value)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	return csm_read32(bh, address, value);
}

static int blackhole_populate_telemetry_cache(struct tenstorrent_device *tt_dev,
					      struct telem_cache_entry *cache,
					      u16 count)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 base_addr, data_addr;
	u32 version, major_ver, minor_ver, patch_ver;
	u32 tags_addr, num_entries, i;

	base_addr = noc_read32(bh, ARC_X, ARC_Y, ARC_TELEMETRY_PTR, 0);
	data_addr = noc_read32(bh, ARC_X, ARC_Y, ARC_TELEMETRY_DATA, 0);

	// The telemetry header is two u32s: a version, then an entry count.
	if (!is_range_within_csm(base_addr, 2 * sizeof(u32)) || !is_range_within_csm(data_addr, sizeof(u32))) {
		dev_err(&tt_dev->pdev->dev, "Telemetry not available\n");
		return -ENODEV;
	}

	version = noc_read32(bh, ARC_X, ARC_Y, base_addr, 0);
	major_ver = (version >> 16) & 0xFF;
	minor_ver = (version >> 8) & 0xFF;
	patch_ver = version & 0xFF;

	if (major_ver > 1) {
		dev_err(&tt_dev->pdev->dev, "Unsupported telemetry version %u.%u.%u\n", major_ver, minor_ver, patch_ver);
		return -ENOTSUPP;
	}

	tags_addr = base_addr + 8;
	num_entries = noc_read32(bh, ARC_X, ARC_Y, base_addr + 4, 0);

	if (num_entries > TELEMETRY_MAX_ENTRIES ||
	    !is_range_within_csm(tags_addr, num_entries * sizeof(u32))) {
		dev_err(&tt_dev->pdev->dev, "Bad telemetry table: %u entries at 0x%08X\n", num_entries, tags_addr);
		return -ENODEV;
	}

	for (i = 0; i < num_entries; i++) {
		u32 tag_entry = noc_read32(bh, ARC_X, ARC_Y, tags_addr + (i * 4), 0);
		u16 tag_id = tag_entry & 0xFFFF;
		u16 offset = (tag_entry >> 16) & 0xFFFF;
		u32 addr = data_addr + (offset * sizeof(u32));
		struct telem_cache_entry key = { .tag_id = tag_id };
		struct telem_cache_entry *entry;

		cond_resched();

		if (!is_range_within_csm(addr, sizeof(u32))) {
			dev_err(&tt_dev->pdev->dev, "Telemetry tag %u has invalid address 0x%08X\n", tag_id, addr);
			continue;
		}

		entry = bsearch(&key, cache, count, sizeof(*cache),
				telem_cache_entry_cmp);
		if (entry)
			entry->address = addr;
	}

	return 0;
}

static int blackhole_arc_msg_locate_queue(struct tenstorrent_device *tt_dev, u32 *queue_base, u32 *num_entries)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 boot_status;
	u32 queue_ctrl_addr;
	u32 base;
	u32 queue_info;
	unsigned long timeout = jiffies + msecs_to_jiffies(ARC_MSG_READY_MS);

	do {
		boot_status = noc_read32(bh, ARC_X, ARC_Y, ARC_BOOT_STATUS, 0);
		if (boot_status == 0xFFFFFFFFu)
			return -EIO; // NOC is hung
		if (boot_status & ARC_BOOT_STATUS_READY_FOR_MSG)
			break;
	} while (time_before(jiffies, timeout));

	if (!(boot_status & ARC_BOOT_STATUS_READY_FOR_MSG))
		return -EIO;

	queue_ctrl_addr = noc_read32(bh, ARC_X, ARC_Y, ARC_MSG_QCB_PTR, 0);

	if (csm_read32(bh, queue_ctrl_addr + 0, &base) != 0)
		return -EIO;

	if (csm_read32(bh, queue_ctrl_addr + 4, &queue_info) != 0)
		return -EIO;

	*queue_base = base;
	*num_entries = queue_info & 0xFF;
	return 0;
}

static void blackhole_arc_msg_trigger(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	noc_write32(bh, ARC_X, ARC_Y, ARC_MSI_FIFO, 0, 0);
}

// The generic fwlog implementation invokes these shims for its control path.
// ARC message construction and arc_msg_send_sync() are Blackhole-specific;
// buffer management, parsing, output, and ownership handoff live in fwlog.c.
bool fw_log_hw_setup(void *hw_ctx, dma_addr_t buffer_dma, u32 buffer_size)
{
	struct blackhole_device *bh = hw_ctx;
	struct arc_msg msg = { 0 };

	msg.header = ARC_MSG_TYPE_FW_LOG | (FW_LOG_SUBCMD_SETUP << 8) |
		     (FW_LOG_PROTOCOL_VERSION << 16);
	msg.payload[0] = lower_32_bits(buffer_dma);
	msg.payload[1] = upper_32_bits(buffer_dma);
	msg.payload[2] = buffer_size;
	return arc_msg_send_sync(&bh->tt, &msg) == 0;
}

bool fw_log_hw_release(void *hw_ctx)
{
	struct blackhole_device *bh = hw_ctx;
	struct arc_msg msg = { 0 };

	msg.header = ARC_MSG_TYPE_FW_LOG | (FW_LOG_SUBCMD_RELEASE << 8);
	return arc_msg_send_sync(&bh->tt, &msg) == 0;
}

// Look up the CSM address of the firmware's event ring.  Firmware reports
// that device events are enabled in its active feature flags, and publishes
// the ring exactly then.  Returns false if it has no ring for us: it is too
// old, or events are disabled in its firmware table.  This walks the whole
// tag table, so it is only for discovery.
static bool blackhole_events_locate(struct blackhole_device *bh, u32 *addr)
{
	// Sorted by tag, as the lookup needs.
	struct telem_cache_entry tags[] = {
		{ .tag_id = TELEMETRY_FW_ACTIVE_CONFIG_0, .address = TELEM_ADDR_INVALID },
		{ .tag_id = TELEMETRY_EVENT_RING_ADDR, .address = TELEM_ADDR_INVALID },
	};
	u32 active_config;

	if (blackhole_populate_telemetry_cache(&bh->tt, tags, ARRAY_SIZE(tags)))
		return false;

	if (tags[0].address == TELEM_ADDR_INVALID || tags[1].address == TELEM_ADDR_INVALID)
		return false;

	if (csm_read32(bh, tags[0].address, &active_config) || !(active_config & TELEMETRY_FEATURE_DEVICE_EVENTS))
		return false;

	return csm_read32(bh, tags[1].address, addr) == 0;
}

static u32 event_ring_read32(struct blackhole_device *bh, u32 offset)
{
	return noc_read32(bh, ARC_X, ARC_Y, bh->event_ring_addr + offset, 0);
}

// A device that no longer responds reads all-ones, which is not the magic.
static bool event_ring_present(struct blackhole_device *bh)
{
	return event_ring_read32(bh, 0) == EVENT_RING_MAGIC;
}

// Release entries up to rptr to firmware.
static void event_ring_set_rptr(struct blackhole_device *bh, u32 rptr)
{
	bh->event_ring_rptr = rptr;
	noc_write32(bh, ARC_X, ARC_Y, bh->event_ring_addr + EVENT_RING_RPTR_OFFSET, rptr, 0);
}

// Find the firmware's event ring.  Records firmware published before we found
// it, such as errors at boot, are read on the first drain.  The caller has
// stopped blackhole_events_work.
static void blackhole_events_discover(struct blackhole_device *bh)
{
	struct tenstorrent_device *tt_dev = &bh->tt;
	u32 addr, version, entry_size, num_entries, rptr, wptr, overflow;

	bh->event_ring_addr = 0;
	tt_dev->events_fw_attached = false;

	if (!blackhole_events_locate(bh, &addr))
		return;

	if (!IS_ALIGNED(addr, sizeof(u32)) || !is_range_within_csm(addr, EVENT_RING_HEADER_SIZE))
		return;

	version = noc_read32(bh, ARC_X, ARC_Y, addr + EVENT_RING_VERSION_OFFSET, 0);
	entry_size = noc_read32(bh, ARC_X, ARC_Y, addr + EVENT_RING_ENTRY_SIZE_OFFSET, 0);
	num_entries = noc_read32(bh, ARC_X, ARC_Y, addr + EVENT_RING_NUM_ENTRIES_OFFSET, 0);

	// A drain may read the whole ring, and its records are batched in
	// event_batch, so the ring can't be bigger than that.
	if (version != EVENT_RING_VERSION || entry_size < EVENT_RING_RECORD_WORDS * sizeof(u32) ||
	    !IS_ALIGNED(entry_size, sizeof(u32)) || !is_power_of_2(num_entries) || num_entries > ARRAY_SIZE(bh->event_batch) ||
	    !is_range_within_csm(addr, EVENT_RING_HEADER_SIZE + (u64)entry_size * num_entries)) {
		dev_warn(&tt_dev->pdev->dev, "Unsupported event ring: version %u, %u entries of %u bytes\n",
			 version, num_entries, entry_size);
		return;
	}

	// Firmware announces records only by MSI, which it sends only while MSI
	// is enabled in config space.  With no handler, or with another
	// interrupt type, nothing would drain the ring after the first time,
	// so don't claim that records will arrive.
	if (!tt_dev->interrupt_enabled || !tt_dev->pdev->msi_enabled) {
		dev_warn(&tt_dev->pdev->dev, "Device events need MSI, which is not in use; events are disabled\n");
		return;
	}

	bh->event_ring_addr = addr;
	bh->event_ring_entries = num_entries;
	bh->event_ring_entry_size = entry_size;
	rptr = event_ring_read32(bh, EVENT_RING_RPTR_OFFSET);
	wptr = event_ring_read32(bh, EVENT_RING_WPTR_OFFSET);
	overflow = event_ring_read32(bh, EVENT_RING_OVERFLOW_OFFSET);

	if (!event_ring_present(bh)) {
		bh->event_ring_addr = 0;
		return;
	}

	// Resume from the last rptr released to this firmware, by us before a
	// reload or by nobody (0) since it booted.  Records dropped while no
	// driver had released any are reported as lost; those dropped while a
	// previous driver instance was away are not, since we can't tell them
	// from ones it already reported.
	if (wptr - rptr > num_entries)
		rptr = wptr;
	bh->event_ring_overflow = (rptr == 0) ? 0 : overflow;
	event_ring_set_rptr(bh, rptr);
	tt_dev->events_fw_attached = true;
}

// Read firmware record seq into *event.  Firmware doesn't touch an entry
// until we release it, so the read can't race firmware.  Returns false if the
// entry doesn't hold seq, which firmware never allows.
static bool event_ring_read_record(struct blackhole_device *bh, u32 seq, struct tenstorrent_event *event)
{
	u32 offset = EVENT_RING_HEADER_SIZE + (seq % bh->event_ring_entries) * bh->event_ring_entry_size;
	u32 w[EVENT_RING_RECORD_WORDS];
	unsigned int i;

	for (i = 0; i < EVENT_RING_RECORD_WORDS; i++)
		w[i] = event_ring_read32(bh, offset + i * sizeof(u32));

	if (w[0] != seq)
		return false;

	memset(event, 0, sizeof(*event));
	event->type = w[1] & 0xFFFF;
	event->source = w[1] >> 16;
	event->cause = w[2];
	event->data[0] = w[3];
	event->data[1] = w[4];
	event->data[2] = w[5];
	event->device_time = w[6] | ((u64)w[7] << 32);
	return true;
}

// Runs on every MSI, whatever its source, so it must tolerate finding nothing
// new.  NOC access sleeps, which is why this is deferred from the IRQ handler.
static void blackhole_events_work(struct work_struct *work)
{
	struct blackhole_device *bh = container_of(to_delayed_work(work), struct blackhole_device, events_work);
	struct tenstorrent_device *tt_dev = &bh->tt;
	u32 rptr, wptr, overflow, seq;
	u32 lost = 0;
	unsigned int i;
	unsigned int count = 0;

	if (!READ_ONCE(bh->events_enabled))
		return;

	// Excludes reset and rediscovery.  Reset and remove hold reset_rwsem for
	// write while they stop this work, so waiting for it here could
	// deadlock; try again shortly instead.  Whatever holds it may be about
	// to restart the work or stop it for good, and either cancels the retry.
	if (!down_read_trylock(&tt_dev->reset_rwsem)) {
		queue_delayed_work(system_unbound_wq, &bh->events_work, msecs_to_jiffies(EVENTS_RETRY_MS));
		return;
	}

	// fw_ready rather than needs_hw_init: at probe the first drain can run
	// before needs_hw_init is cleared.  Any reset clears events_fw_attached
	// until the ring is found again; not all of them clear fw_ready.
	if (tt_dev->detached || !tt_dev->fw_ready || !tt_dev->events_fw_attached || !bh->event_ring_addr)
		goto out;

	rptr = bh->event_ring_rptr;
	wptr = event_ring_read32(bh, EVENT_RING_WPTR_OFFSET);
	if (!event_ring_present(bh))
		goto out;

	// Firmware never gets more than a ring ahead of us, so it restarted
	// without a reset we saw.  Start over from where it is now.
	if (wptr - rptr > bh->event_ring_entries) {
		bh->event_ring_overflow = event_ring_read32(bh, EVENT_RING_OVERFLOW_OFFSET);
		event_ring_set_rptr(bh, wptr);
		goto out;
	}

	// Firmware drops records only while the ring is full of ones we haven't
	// released.  Until we release these it can still fill the rest of the
	// ring and then start dropping, so records it wrote after we sampled
	// wptr can precede drops that overflow already counts.  Read on until
	// wptr holds still across a read of overflow: every drop counted then
	// came after every record read, so the loss is reported in its place.
	seq = rptr;
	for (;;) {
		u32 next;

		for (; seq != wptr; seq++) {
			if (event_ring_read_record(bh, seq, &bh->event_batch[count]))
				count++;
			else
				lost++;
		}

		overflow = event_ring_read32(bh, EVENT_RING_OVERFLOW_OFFSET);
		next = event_ring_read32(bh, EVENT_RING_WPTR_OFFSET);
		if (next == wptr)
			break;

		// wptr only moves forward, and never more than a ring ahead of
		// rptr.  Otherwise firmware restarted, or the device stopped
		// responding.  Nothing has been released or published, so sort
		// it out next time.  The positions are compared as distances
		// from rptr because the counters wrap.
		if (next - rptr < wptr - rptr || next - rptr > bh->event_ring_entries)
			goto out;

		wptr = next;
	}

	// If the device stopped responding partway, try again next time.
	if (!event_ring_present(bh))
		goto out;

	event_ring_set_rptr(bh, wptr);

	for (i = 0; i < count; i++)
		tenstorrent_push_event(tt_dev, &bh->event_batch[i]);

	// What firmware dropped came after what we just read.  A drop between
	// that last read of overflow and the release above is counted by the
	// next drain, which reports it after its own records though it came
	// before them; firmware doesn't say where in the sequence it dropped.
	lost += overflow - bh->event_ring_overflow;
	bh->event_ring_overflow = overflow;
	if (lost)
		tenstorrent_push_driver_event(tt_dev, TENSTORRENT_EVENT_TYPE_FW_EVENTS_LOST, lost);

out:
	up_read(&tt_dev->reset_rwsem);
}

// Also drain once now, so that an MSI which arrived while the work was
// disabled is not missed.
static void blackhole_events_start(struct blackhole_device *bh)
{
	WRITE_ONCE(bh->events_enabled, true);
	mod_delayed_work(system_unbound_wq, &bh->events_work, 0);
}

static void blackhole_events_stop(struct blackhole_device *bh)
{
	WRITE_ONCE(bh->events_enabled, false);
	cancel_delayed_work_sync(&bh->events_work);
}

static void blackhole_interrupt(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	fw_log_interrupt(&tt_dev->fw_log);

	if (READ_ONCE(bh->events_enabled))
		mod_delayed_work(system_unbound_wq, &bh->events_work, 0);
}

static bool blackhole_reset(struct tenstorrent_device *tt_dev, u32 reset_flag)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;

	if (reset_flag == TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET) {
		struct arc_msg msg = { 0 };
		u16 reset_arg = 3; // Argument for ASIC + M3 reset

		msg.header = ARC_MSG_TYPE_TEST;
		if (arc_msg_send_sync(&bh->tt, &msg) != 0) {
			dev_warn(&tt_dev->pdev->dev, "Couldn't communicate with firmware; NOC is likely hung.\n");
			return false;
		}

		set_reset_marker(pdev);

		memset(&msg, 0, sizeof(msg));
		msg.header = ARC_MSG_TYPE_TRIGGER_RESET;
		msg.payload[0] = reset_arg;
		arc_msg_send_sync(&bh->tt, &msg);
		return true; // Possibly a lie...
	} else if (reset_flag == TENSTORRENT_RESET_DEVICE_ASIC_RESET) {
		set_reset_marker(pdev);
		return pcie_timer_interrupt(pdev);
	}

	return false;
}

static bool blackhole_init(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct device *dev = &tt_dev->pdev->dev;
	resource_size_t bar4_len = pci_resource_len(tt_dev->pdev, 4);
	int i;

	// Limit 4G window count to what's available; partial windows not supported.
	tt_dev->tlb_counts[1] = bar4_len / TLB_4G_WINDOW_SIZE;

	tt_dev->telemetry_attrs = devm_kcalloc(dev, ARRAY_SIZE(bh_sysfs_attributes) + 1, sizeof(struct attribute *), GFP_KERNEL);

	if (!tt_dev->telemetry_attrs)
		return false;

	bh->tlb_regs = pci_iomap_range(bh->tt.pdev, 0, TLB_REGS_START, TLB_REGS_LEN);
	bh->kernel_tlb = pci_iomap_range(bh->tt.pdev, 0, KERNEL_TLB_START, KERNEL_TLB_LEN);
	bh->noc2axi_cfg = pci_iomap_range(bh->tt.pdev, 0, NOC2AXI_CFG_START, NOC2AXI_CFG_LEN);
	bh->bar2_mapping = pci_iomap(bh->tt.pdev, 2, 0);

	if (!bh->tlb_regs || !bh->kernel_tlb || !bh->noc2axi_cfg || !bh->bar2_mapping) {
		if (bh->tlb_regs)
			pci_iounmap(bh->tt.pdev, bh->tlb_regs);

		if (bh->kernel_tlb)
			pci_iounmap(bh->tt.pdev, bh->kernel_tlb);

		if (bh->noc2axi_cfg)
			pci_iounmap(bh->tt.pdev, bh->noc2axi_cfg);

		if (bh->bar2_mapping)
			pci_iounmap(bh->tt.pdev, bh->bar2_mapping);

		return false;
	}

	// Claim the topmost 2M window for kernel use.
	set_bit(KERNEL_TLB_INDEX, tt_dev->tlbs);
	mutex_init(&bh->kernel_tlb_mutex);

	// Initialize once and reserve the device-lifetime DMA buffer. The MSI
	// handler may schedule work after the firmware handshake, which happens
	// later in blackhole_init_hardware().
	fw_log_init(&tt_dev->fw_log, &tt_dev->pdev->dev, bh);

	INIT_DELAYED_WORK(&bh->events_work, blackhole_events_work);

	tt_dev->hwmon_attributes = bh_hwmon_attrs;
	tt_dev->hwmon_labels = bh_hwmon_labels;
	tt_dev->telemetry_sysfs = bh_sysfs_attributes;
	tt_dev->telemetry_sysfs_count = ARRAY_SIZE(bh_sysfs_attributes);

	for (i = 0; i < ARRAY_SIZE(bh_sysfs_attributes); ++i)
		tt_dev->telemetry_attrs[i] = &bh_sysfs_attributes[i].attr.attr;
	tt_dev->telemetry_group.attrs = tt_dev->telemetry_attrs;
	tt_dev->telemetry_group.is_visible = tt_sysfs_telemetry_is_visible;

	return true;
}

// Firmware sets msg_queue_ready before it publishes telemetry and the error
// status, and hw_init_status only at the very end of init. msg_queue_ready
// can be left over from before a reset, but hw_init_status is set to started
// before the PCIe link comes up, so waiting for it to move on is reliable.
// Firmware too old to report hw_init_status leaves it zero, which reduces
// this to the msg_queue_ready check alone.
static int blackhole_check_fw_ready(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 boot_status = noc_read32(bh, ARC_X, ARC_Y, ARC_BOOT_STATUS, 0);

	if (boot_status == 0xFFFFFFFF)
		return -EIO;

	if ((boot_status & ARC_BOOT_STATUS_READY_FOR_MSG) &&
	    FIELD_GET(ARC_BOOT_STATUS_HW_INIT, boot_status) != ARC_BOOT_STATUS_HW_INIT_STARTED)
		return 0;

	return -EAGAIN;
}

static bool blackhole_init_hardware(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;
	struct arc_msg msg = { 0 };

	pcie_set_readrq(pdev, MAX_MRRS);

	// Firmware may have changed since the ring was found (reset, resume), so
	// find it again below.
	blackhole_events_stop(bh);
	bh->event_ring_addr = 0;
	tt_dev->events_fw_attached = false;

	if (!tt_dev->fw_ready)
		return true;

	msg.header = ARC_MSG_TYPE_ASIC_STATE0;
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_err(&tt_dev->pdev->dev, "Failed to send ARC message for A0 state\n");
	else
		blackhole_report_cable_fault(bh);

	memset(&msg, 0, sizeof(msg));
	msg.header = ARC_MSG_TYPE_SET_WDT_TIMEOUT;
	msg.payload[0] = 1000 * auto_reset_timeout; // Convert seconds to milliseconds
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_warn(&tt_dev->pdev->dev, "Failed to set ARC watchdog timeout (this is normal for old FW)\n");

	// Best-effort: start firmware log forwarding. Also re-runs on resume.
	fw_log_setup(&tt_dev->fw_log);

	// Discovery reads telemetry, so it needs firmware.  It runs at probe,
	// POST_RESET and resume.
	blackhole_events_discover(bh);
	if (bh->event_ring_addr)
		blackhole_events_start(bh);

	return true;
}

static void blackhole_cleanup_hardware(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = { 0 };

	// IRQs are already disabled, so nothing re-queues the work until
	// init_hardware restarts it.
	blackhole_events_stop(bh);

	// Suspend retains the DMA allocation and reuses it at resume. IRQs were
	// disabled by the caller, so drain any batch that was queued before
	// firmware is told to stop; otherwise it could run concurrently with
	// fw_log_setup() clearing and reinitializing the shared buffer.
	fw_log_quiesce(&tt_dev->fw_log);

	// Tell firmware to stop writing the shared log buffer while the device
	// is still reachable. The buffer itself is freed later on the
	// always-run device cleanup path (blackhole_cleanup -> fw_log_free).
	fw_log_notify_release(&tt_dev->fw_log);

	msg.header = ARC_MSG_TYPE_ASIC_STATE3;
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_err(&tt_dev->pdev->dev, "Failed to send ARC message for A3 state\n");
}

static void blackhole_cleanup(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	// Software teardown of firmware logging: disable, drain the workqueue,
	// and free the shared buffer. Runs unconditionally (no hardware
	// access) so the buffer is always released even on an unreachable
	// device. Firmware was asked to stop in blackhole_cleanup_hardware.
	fw_log_free(&tt_dev->fw_log);

	// IRQs are disabled by now.  Remove skips cleanup_hardware on an
	// unreachable device, so the work may still be queued: drain it before
	// the BARs it reads through are unmapped.
	blackhole_events_stop(bh);

	if (bh->tlb_regs)
		pci_iounmap(tt_dev->pdev, bh->tlb_regs);
	if (bh->kernel_tlb)
		pci_iounmap(tt_dev->pdev, bh->kernel_tlb);
	if (bh->noc2axi_cfg)
		pci_iounmap(tt_dev->pdev, bh->noc2axi_cfg);
	if (bh->bar2_mapping)
		pci_iounmap(tt_dev->pdev, bh->bar2_mapping);
}

static int blackhole_configure_tlb(struct tenstorrent_device *tt_dev, int tlb,
				   struct tenstorrent_noc_tlb_config *config)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	if (tlb >= 0 && tlb < TLB_2M_WINDOW_COUNT)
		return blackhole_configure_tlb_2M(bh, tlb, config);

	if (tlb >= TLB_2M_WINDOW_COUNT && tlb < TLB_TOTAL_WINDOW_COUNT)
		return blackhole_configure_tlb_4G(bh, tlb, config);

	return -EINVAL;
}

static int blackhole_describe_tlb(struct tenstorrent_device *tt_dev, int tlb,
				  struct tlb_descriptor *desc)
{
	bool is_2M = tlb < TLB_2M_WINDOW_COUNT;

	if (tlb < 0 || tlb >= TLB_TOTAL_WINDOW_COUNT)
		return -EINVAL;

	desc->bar = is_2M ? 0 : 4;
	desc->size = is_2M ? TLB_2M_WINDOW_SIZE : TLB_4G_WINDOW_SIZE;
	desc->bar_offset =
		is_2M ? tlb * TLB_2M_WINDOW_SIZE :
			(tlb - TLB_2M_WINDOW_COUNT) * TLB_4G_WINDOW_SIZE;

	return 0;
}

static int blackhole_configure_outbound_atu(struct tenstorrent_device *tt_dev, u32 region, u64 base, u64 limit,
					    u64 target)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u64 size = limit - base + 1;
	u32 region_ctrl_1 = INCREASE_REGION_SIZE;
	u32 region_ctrl_2 = (limit == 0) ? 0 : REGION_EN;
	u32 region_ctrl_3 = 0;
	u32 lower_base = lower_32_bits(base);
	u32 upper_base = upper_32_bits(base);
	u32 lower_target = lower_32_bits(target);
	u32 upper_target = upper_32_bits(target);
	u32 lower_limit = lower_32_bits(limit);
	u32 upper_limit = upper_32_bits(limit);

	// iATU has a max region size of 1T.
	if (size > SZ_1T)
		return -EINVAL;

	if (region >= IATU_OUTBOUND_REGIONS)
		return -EINVAL;

	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_BASE_ADDR, lower_base);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_BASE_ADDR, upper_base);
	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_TARGET_ADDR, lower_target);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_TARGET_ADDR, upper_target);
	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_LIMIT_ADDR, lower_limit);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_LIMIT_ADDR, upper_limit);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_1, region_ctrl_1);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_2, region_ctrl_2);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_3, region_ctrl_3);

	return 0;
}

static void blackhole_noc_write32(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, u32 data, int noc)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	noc_write32(bh, x, y, addr, data, noc);
}

static int blackhole_set_power_state(struct tenstorrent_device *tt_dev, struct tenstorrent_power_state *power_state)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = {0};

	msg.header = ARC_MSG_TYPE_POWER_SETTING | (power_state->validity << 8) | (power_state->power_flags << 16);
	BUILD_BUG_ON(sizeof(power_state->power_settings) != sizeof(msg.payload));
	memcpy(msg.payload, power_state->power_settings, sizeof(msg.payload));

	return arc_msg_send_sync(&bh->tt, &msg);
}

struct tenstorrent_device_class blackhole_class = {
	.name = "Blackhole",
	.instance_size = sizeof(struct blackhole_device),
	// An IOVA can be used directly as a NOC address, and the upper 6 bits of
	// a 64-bit NOC-outbound address select the PCIe outbound TLB window. An
	// IOVA wider than 58 bits would select the wrong window and silently
	// misdirect the DMA. Same limit for both masks.
	.coherent_dma_bits = 58,
	.streaming_dma_bits = 58,
	.noc_dma_limit = (1ULL << 58) - 1,
	.noc_pcie_offset = (4ULL << 58),
	.tlb_kinds = 2,
	.tlb_counts = { TLB_2M_WINDOW_COUNT, TLB_4G_WINDOW_COUNT },
	.tlb_sizes = { TLB_2M_WINDOW_SIZE, TLB_4G_WINDOW_SIZE },
	.dev_groups = bh_dev_groups,
	.reset = blackhole_reset,
	.init_device = blackhole_init,
	.check_fw_ready = blackhole_check_fw_ready,
	.fw_ready_timeout_ms = BH_FW_READY_TIMEOUT_MS,
	.init_hardware = blackhole_init_hardware,
	.read_telemetry_tag = blackhole_read_telemetry_tag,
	.populate_telemetry_cache = blackhole_populate_telemetry_cache,
	.hwmon_name = "blackhole",
	.hwmon_chip_info = &bh_hwmon_chip_info,
	.cleanup_hardware = blackhole_cleanup_hardware,
	.cleanup_device = blackhole_cleanup,
	.configure_tlb = blackhole_configure_tlb,
	.describe_tlb = blackhole_describe_tlb,
	.save_reset_state = blackhole_save_reset_state,
	.restore_reset_state = blackhole_restore_reset_state,
	.configure_outbound_atu = blackhole_configure_outbound_atu,
	.noc_write32 = blackhole_noc_write32,
	.interrupt = blackhole_interrupt,
	.noc_read = blackhole_noc_read,
	.noc_write = blackhole_noc_write,
	.csm_read32 = blackhole_csm_read32,
	.csm_write32 = blackhole_csm_write32,
	.arc_msg_locate_queue = blackhole_arc_msg_locate_queue,
	.arc_msg_trigger = blackhole_arc_msg_trigger,
	.set_power_state = blackhole_set_power_state,
};
