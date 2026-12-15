// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_TELEMETRY_H_INCLUDED
#define TTDRIVER_TELEMETRY_H_INCLUDED

#include <linux/types.h>
#include <linux/device.h>
#include <linux/hwmon.h>

// Sparse cache entry mapping a telemetry tag ID to an arch-specific address.
// WH stores a BAR4 sysreg offset; BH stores a raw CSM address.
struct telem_cache_entry {
	u16 tag_id;
	u64 address;
};

#define TELEM_ADDR_INVALID U64_MAX

enum tt_telemetry_tags {
    TELEMETRY_BOARD_ID = 1,
    TELEMETRY_VCORE = 6,
    TELEMETRY_POWER = 7,
    TELEMETRY_CURRENT = 8,
    TELEMETRY_VDD_LIMITS = 9,
    TELEMETRY_THM_LIMIT_SHUTDOWN = 10,
    TELEMETRY_ASIC_TEMP = 11,
    TELEMETRY_AICLK = 14,
    TELEMETRY_AXICLK = 15,
    TELEMETRY_ARCCLK = 16,
    TELEMETRY_L2CPUCLK0 = 17,
    TELEMETRY_L2CPUCLK1 = 18,
    TELEMETRY_L2CPUCLK2 = 19,
    TELEMETRY_L2CPUCLK3 = 20,
    TELEMETRY_ETH_LIVE_STATUS = 21,
    TELEMETRY_GDDR_STATUS = 22,
    TELEMETRY_GDDR_SPEED = 23,
    TELEMETRY_ETH_FW_VERSION = 24,
    TELEMETRY_GDDR_FW_VERSION = 25,
    TELEMETRY_BM_APP_FW_VERSION = 26,
    TELEMETRY_BM_BL_FW_VERSION = 27,
    TELEMETRY_FLASH_BUNDLE_VERSION = 28,
    TELEMETRY_CM_FW_VERSION = 29,
    TELEMETRY_FAN_SPEED = 31,
    TELEMETRY_TIMER_HEARTBEAT = 32,
    TELEMETRY_ENABLED_TENSIX_COL = 34,
    TELEMETRY_ENABLED_ETH = 35,
    TELEMETRY_ENABLED_GDDR = 36,
    TELEMETRY_ENABLED_L2CPU = 37,
    TELEMETRY_PCIE_USAGE = 38,
    TELEMETRY_NOC_TRANSLATION = 40,
    TELEMETRY_FAN_RPM = 41,
    TELEMETRY_GDDR_TEMP = 42,		// 4 tags, 2 GDDR instances each
    TELEMETRY_GDDR_CORR_ERRS = 46,	// 4 tags, 2 GDDR instances each
    TELEMETRY_GDDR_UNCORR_ERRS = 50,
    TELEMETRY_MAX_GDDR_TEMP = 51,
    TELEMETRY_ASIC_LOCATION = 52,
    TELEMETRY_BOARD_POWER_LIMIT = 53,
    TELEMETRY_INPUT_POWER = 54,
    TELEMETRY_TDC_LIMIT_MAX = 55,
    TELEMETRY_THM_LIMIT_THROTTLE = 56,
    TELEMETRY_TT_FLASH_VERSION = 58,
    TELEMETRY_THERM_TRIP_COUNT = 60,
    TELEMETRY_ASIC_ID = 61,
    TELEMETRY_AICLK_LIMIT_MAX = 63,
    TELEMETRY_TDP_LIMIT_MAX = 64,
    TELEMETRY_AICLK_ARB_MIN = 65,
    TELEMETRY_AICLK_ARB_MAX = 66,
    TELEMETRY_ENABLED_MIN_ARB = 67,
    TELEMETRY_ENABLED_MAX_ARB = 68,
    TELEMETRY_AICLK_PPM_INFO = 69,
    TELEMETRY_HOST_AICLK_LIMIT = 70,
    TELEMETRY_GDDR_WEST_IO_POWER = 73,
    TELEMETRY_GDDR_EAST_IO_POWER = 74,
    TELEMETRY_NOP_START_COUNT = 76,
    TELEMETRY_NOP_ON_DURATION = 77,
    TELEMETRY_FW_CAPABILITIES_0 = 78,
    TELEMETRY_FW_ACTIVE_CONFIG_0 = 79,
    TELEMETRY_EVENT_RING_ADDR = 86,
};

// Feature flags in TELEMETRY_FW_ACTIVE_CONFIG_0: set while the feature is enabled.
#define TELEMETRY_FEATURE_DEVICE_EVENTS BIT(4)

struct tenstorrent_sysfs_attr {
    u32 tag_id;
    struct device_attribute attr;

    // Consecutive tags, starting at tag_id, that the show function reads.
    // Zero means one.
    u8 num_tags;

    // Layout of the fields that tt_sysfs_show_fields_dec and
    // tt_sysfs_show_bitlist extract from each tag: field_count fields of
    // field_width bits, the first at bit field_shift and the rest every
    // field_stride bits above it.
    u8 field_shift;
    u8 field_width;
    u8 field_stride;
    u8 field_count;
};

#define TT_SYSFS_FIELDS(shift, width, stride, count) \
    .field_shift = (shift), .field_width = (width), .field_stride = (stride), .field_count = (count)

struct tenstorrent_device;
int tt_telemetry_read32(struct tenstorrent_device *tt_dev, u16 tag_id, u32 *value);
int tt_telemetry_probe(struct tenstorrent_device *tt_dev);
int tt_telemetry_init(struct tenstorrent_device *tt_dev);
void tt_telemetry_cleanup(struct tenstorrent_device *tt_dev);
u64 telem_cache_lookup(const struct tenstorrent_device *tt_dev, u16 tag_id);
int telem_cache_entry_cmp(const void *a, const void *b);

// Common sysfs show callbacks for telemetry attributes.
ssize_t tt_sysfs_show_u32_dec(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t tt_sysfs_show_u64_hex(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t tt_sysfs_show_fields_dec(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t tt_sysfs_show_bitlist(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t tt_sysfs_show_u32_ver(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t tt_sysfs_show_card_type(struct device *dev, struct device_attribute *attr, char *buf);
umode_t tt_sysfs_telemetry_is_visible(struct kobject *kobj, struct attribute *attr, int n);

// Common hwmon attribute and label types for tag-based telemetry.
struct tt_hwmon_attr {
	u16 tag_id;
	enum hwmon_sensor_types type;
	u32 attr;
};

struct tt_hwmon_label {
	const char *label;
	enum hwmon_sensor_types type;
	u32 attr;
};

extern const struct hwmon_ops tt_hwmon_ops;

#define ARC_CSM_BASE 0x10000000
#define ARC_CSM_SIZE (1 << 19)

// A telemetry tag table entry packs the tag ID into 16 bits, so a table with
// more entries than the tag space cannot be well-formed.
#define TELEMETRY_MAX_ENTRIES (1 << 16)

// len is checked against the size of CSM before anything is subtracted from
// it, so a len beyond the end of CSM can't wrap around and pass.
static inline bool is_range_within_csm(u64 addr, u64 len)
{
	return addr >= ARC_CSM_BASE && len <= ARC_CSM_SIZE && addr - ARC_CSM_BASE <= ARC_CSM_SIZE - len;
}

#endif // TTDRIVER_TELEMETRY_H_INCLUDED

