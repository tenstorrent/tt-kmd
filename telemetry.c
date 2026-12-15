// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bsearch.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/sysfs.h>

#include "device.h"

int telem_cache_entry_cmp(const void *a, const void *b)
{
	u16 ta = ((const struct telem_cache_entry *)a)->tag_id;
	u16 tb = ((const struct telem_cache_entry *)b)->tag_id;

	if (ta < tb)
		return -1;
	if (ta > tb)
		return 1;
	return 0;
}

u64 telem_cache_lookup(const struct tenstorrent_device *tt_dev, u16 tag_id)
{
	struct telem_cache_entry key = { .tag_id = tag_id };
	const struct telem_cache_entry *found;

	found = bsearch(&key, tt_dev->telemetry_cache, tt_dev->telemetry_cache_count,
			sizeof(*tt_dev->telemetry_cache), telem_cache_entry_cmp);

	return found ? found->address : 0;
}

static u16 tt_sysfs_attr_num_tags(const struct tenstorrent_sysfs_attr *attr)
{
	return attr->num_tags ? attr->num_tags : 1;
}

int tt_telemetry_probe(struct tenstorrent_device *tt_dev)
{
	struct telem_cache_entry *cache = NULL;
	u16 max_tags = 0, count = 0;
	u16 i, j, t;
	int r = 0;

	// Count an upper bound on wanted tags.
	if (tt_dev->hwmon_attributes) {
		for (i = 0; tt_dev->hwmon_attributes[i].tag_id != 0; i++)
			max_tags++;
	}
	for (i = 0; i < tt_dev->telemetry_sysfs_count; i++)
		max_tags += tt_sysfs_attr_num_tags(&tt_dev->telemetry_sysfs[i]);

	if (max_tags == 0)
		goto replace;

	cache = kcalloc(max_tags, sizeof(*cache), GFP_KERNEL);
	if (!cache)
		return -ENOMEM;

	// Collect tag IDs from hwmon attributes.
	if (tt_dev->hwmon_attributes) {
		for (i = 0; tt_dev->hwmon_attributes[i].tag_id != 0; i++) {
			cache[count].tag_id = tt_dev->hwmon_attributes[i].tag_id;
			cache[count].address = TELEM_ADDR_INVALID;
			count++;
		}
	}

	for (i = 0; i < tt_dev->telemetry_sysfs_count; i++) {
		const struct tenstorrent_sysfs_attr *attr = &tt_dev->telemetry_sysfs[i];

		for (t = 0; t < tt_sysfs_attr_num_tags(attr); t++) {
			cache[count].tag_id = attr->tag_id + t;
			cache[count].address = TELEM_ADDR_INVALID;
			count++;
		}
	}

	sort(cache, count, sizeof(*cache), telem_cache_entry_cmp, NULL);

	r = tt_dev->dev_class->populate_telemetry_cache(tt_dev, cache, count);
	if (r) {
		kfree(cache);
		cache = NULL;
		count = 0;
		goto replace;
	}

	// Squeeze out entries the firmware didn't provide.
	j = 0;
	for (i = 0; i < count; i++) {
		if (cache[i].address != TELEM_ADDR_INVALID) {
			if (j != i)
				cache[j] = cache[i];
			j++;
		}
	}
	count = j;

	if (count == 0) {
		kfree(cache);
		cache = NULL;
	} else if (count < max_tags) {
		struct telem_cache_entry *shrunk;

		shrunk = krealloc(cache, count * sizeof(*cache), GFP_KERNEL);
		if (shrunk)
			cache = shrunk;
	}

replace:
	kfree(tt_dev->telemetry_cache);
	tt_dev->telemetry_cache = cache;
	tt_dev->telemetry_cache_count = count;

	return r;
}

static void tt_telemetry_clear_cache(struct tenstorrent_device *tt_dev)
{
	kfree(tt_dev->telemetry_cache);
	tt_dev->telemetry_cache = NULL;
	tt_dev->telemetry_cache_count = 0;
}

// Scan the tag table, then register the sysfs group and hwmon device if they
// are not registered yet. Called from probe and POST_RESET; the caller must
// keep telemetry readers out (probe has not registered them, and POST_RESET
// holds reset_rwsem for writing).
//
// Without firmware the table cannot be trusted, so the cache is emptied and
// any existing attributes read as -ENODATA. The is_visible callbacks consult
// the cache when the attributes are created, so nothing is registered until a
// scan has filled it.
int tt_telemetry_init(struct tenstorrent_device *tt_dev)
{
	struct device *dev = &tt_dev->pdev->dev;
	bool added = false;
	int r;

	if (!tt_dev->fw_ready) {
		tt_telemetry_clear_cache(tt_dev);
		return -ENODATA;
	}

	r = tt_telemetry_probe(tt_dev);
	if (r)
		return r;

	if (!tt_dev->telemetry_group_registered) {
		r = device_add_group(&tt_dev->dev, &tt_dev->telemetry_group);
		if (r)
			dev_warn(dev, "Failed to register telemetry attributes: %d\n", r);
		else
			tt_dev->telemetry_group_registered = added = true;
	}

	if (!tt_dev->hwmon_dev) {
		struct device *hwmon_dev;

		hwmon_dev = hwmon_device_register_with_info(dev, tt_dev->dev_class->hwmon_name, tt_dev,
							    tt_dev->dev_class->hwmon_chip_info, NULL);
		if (IS_ERR(hwmon_dev)) {
			dev_warn(dev, "Failed to initialize hwmon: %ld\n", PTR_ERR(hwmon_dev));
		} else {
			tt_dev->hwmon_dev = hwmon_dev;
			added = true;
		}
	}

	// Notify udev that telemetry attributes are now available.
	if (added)
		kobject_uevent(&tt_dev->dev.kobj, KOBJ_CHANGE);

	return 0;
}

// Reverse the work of tt_telemetry_init.
void tt_telemetry_cleanup(struct tenstorrent_device *tt_dev)
{
	if (tt_dev->hwmon_dev) {
		hwmon_device_unregister(tt_dev->hwmon_dev);
		tt_dev->hwmon_dev = NULL;
	}

	if (tt_dev->telemetry_group_registered) {
		device_remove_group(&tt_dev->dev, &tt_dev->telemetry_group);
		tt_dev->telemetry_group_registered = false;
	}

	tt_telemetry_clear_cache(tt_dev);
}

int tt_telemetry_read32(struct tenstorrent_device *tt_dev, u16 tag_id, u32 *value)
{
	u64 address;
	int r;

	down_read(&tt_dev->reset_rwsem);

	if (tt_dev->detached) {
		r = -ENODEV;
		goto out;
	}

	if (tt_dev->needs_hw_init) {
		r = -ENODATA;
		goto out;
	}

	address = telem_cache_lookup(tt_dev, tag_id);
	if (address == 0) {
		r = -ENODATA;
		goto out;
	}

	r = tt_dev->dev_class->read_telemetry_tag(tt_dev, address, value);

out:
	up_read(&tt_dev->reset_rwsem);
	return r;
}

ssize_t tt_sysfs_show_u32_dec(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	u32 value;
	int r;

	r = tt_telemetry_read32(tt_dev, data->tag_id, &value);
	if (r)
		return r;

	return scnprintf(buf, PAGE_SIZE, "%u\n", value);
}

ssize_t tt_sysfs_show_u64_hex(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	u32 hi, lo;
	int r;

	r = tt_telemetry_read32(tt_dev, data->tag_id, &hi);
	if (r)
		return r;

	r = tt_telemetry_read32(tt_dev, data->tag_id + 1, &lo);
	if (r)
		return r;

	return scnprintf(buf, PAGE_SIZE, "%08X%08X\n", hi, lo);
}

// Print every field of every tag, in ascending bit and tag order, as
// space-separated decimals.
ssize_t tt_sysfs_show_fields_dec(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	u32 mask = GENMASK(data->field_width - 1, 0);
	ssize_t len = 0;
	u32 value;
	u16 t, f;
	int r;

	for (t = 0; t < tt_sysfs_attr_num_tags(data); t++) {
		r = tt_telemetry_read32(tt_dev, data->tag_id + t, &value);
		if (r)
			return r;

		for (f = 0; f < data->field_count; f++) {
			u32 field = (value >> (data->field_shift + f * data->field_stride)) & mask;

			len += sysfs_emit_at(buf, len, "%s%u", len ? " " : "", field);
		}
	}

	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

// Gather the single-bit fields of every tag into a bitmap, the first field as
// bit 0, and print it as a list of ranges like "0-3,6".  Nothing set prints
// an empty line.
ssize_t tt_sysfs_show_bitlist(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	DECLARE_BITMAP(bits, 64) = { 0 };
	unsigned int n = 0;
	u32 value;
	u16 t, f;
	int r;

	for (t = 0; t < tt_sysfs_attr_num_tags(data); t++) {
		r = tt_telemetry_read32(tt_dev, data->tag_id + t, &value);
		if (r)
			return r;

		for (f = 0; f < data->field_count && n < 64; f++, n++) {
			if (value & BIT(data->field_shift + f * data->field_stride))
				__set_bit(n, bits);
		}
	}

	return sysfs_emit(buf, "%*pbl\n", n, bits);
}

ssize_t tt_sysfs_show_u32_ver(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	u32 value;
	u32 major, minor, patch, ver;
	int r;

	r = tt_telemetry_read32(tt_dev, data->tag_id, &value);
	if (r)
		return r;

	// ETH firmware uses a different version packing.
	if (data->tag_id == TELEMETRY_ETH_FW_VERSION) {
		major = (value >> 16) & 0xFF;
		minor = (value >> 12) & 0xF;
		patch = (value >>  0) & 0xFFF;
		return scnprintf(buf, PAGE_SIZE, "%u.%u.%u\n", major, minor, patch);
	}

	major = (value >> 24) & 0xFF;
	minor = (value >> 16) & 0xFF;
	patch = (value >>  8) & 0xFF;
	ver = value & 0xFF;

	return scnprintf(buf, PAGE_SIZE, "%u.%u.%u.%u\n", major, minor, patch, ver);
}

ssize_t tt_sysfs_show_card_type(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct tenstorrent_sysfs_attr *data = container_of(attr, struct tenstorrent_sysfs_attr, attr);
	u32 value;
	u16 card_type;
	const char *card_name;
	int r;

	r = tt_telemetry_read32(tt_dev, data->tag_id, &value);
	if (r)
		return r;

	card_type = (value >> 4) & 0xFFFF;
	switch (card_type) {
	// Wormhole
	case 0x14: card_name = "n300"; break;
	case 0x18: card_name = "n150"; break;
	case 0x35: card_name = "galaxy-wormhole"; break;
	// Blackhole
	case 0x36: card_name = "p100"; break;
	case 0x40: card_name = "p150a"; break;
	case 0x41: card_name = "p150b"; break;
	case 0x42: card_name = "p150c"; break;
	case 0x43: card_name = "p100a"; break;
	case 0x44: card_name = "p300b"; break;
	case 0x45: card_name = "p300a"; break;
	case 0x46: card_name = "p300c"; break;
	case 0x47: card_name = "galaxy-blackhole"; break;
	case 0x202: card_name = "galaxy-blackhole"; break;
	default: card_name = "unknown"; break;
	}

	return scnprintf(buf, PAGE_SIZE, "%s\n", card_name);
}

umode_t tt_sysfs_telemetry_is_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct device_attribute *dev_attr = container_of(attr, struct device_attribute, attr);
	struct tenstorrent_sysfs_attr *ts_attr = container_of(dev_attr, struct tenstorrent_sysfs_attr, attr);
	bool visible;

	visible = telem_cache_lookup(tt_dev, ts_attr->tag_id) != 0;
	return visible ? attr->mode : 0;
}

// Common hwmon callbacks for tag-based telemetry.
// Arch-specific attr/label/channel tables are defined per-architecture;
// these callbacks are shared via tt_hwmon_ops.

static umode_t tt_hwmon_is_visible(const void *drvdata, enum hwmon_sensor_types type, u32 attr, int channel)
{
	const struct tenstorrent_device *tt_dev = drvdata;
	const struct tt_hwmon_attr *a;
	const struct tt_hwmon_label *l;

	for (l = tt_dev->hwmon_labels; l && l->label; l++) {
		if (type == l->type && attr == l->attr)
			return S_IRUGO;
	}

	for (a = tt_dev->hwmon_attributes; a && a->tag_id; a++) {
		if (type == a->type && attr == a->attr) {
			bool valid = telem_cache_lookup(tt_dev, a->tag_id) != 0;
			return valid ? S_IRUGO : 0;
		}
	}

	return 0;
}

static int tt_hwmon_read(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long *val)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	const struct tt_hwmon_attr *a;

	for (a = tt_dev->hwmon_attributes; a && a->tag_id; a++) {
		if (type == a->type && attr == a->attr) {
			u32 raw;
			int r;

			r = tt_telemetry_read32(tt_dev, a->tag_id, &raw);
			if (r)
				return r;

			if (type == hwmon_temp) {
				if (attr == hwmon_temp_input) {
					// ASIC_TEMPERATURE is 16.16 fixed-point
					u32 int_part = raw >> 16;
					u32 frac_part = raw & 0xFFFF;
					*val = (int_part * 1000) + ((frac_part * 1000) / 0x10000);
				} else {
					// Limit tags are plain degrees C
					*val = raw * 1000;
				}
			} else if (type == hwmon_curr) {
				*val = raw * 1000;	// Convert A to mA
			} else if (type == hwmon_power) {
				*val = raw * 1000000;	// Convert W to uW
			} else if (type == hwmon_in) {
				if (attr == hwmon_in_max)
					raw = (raw >> 16) & 0xFFFF;  // VDD_LIMITS: max in upper 16
				*val = raw;		// Reported in mV
			} else if (type == hwmon_fan) {
				if (raw == 0xFFFFFFFF)
					return -ENODATA; // Firmware reports fan control disabled
				*val = raw;		// Reported in RPM
			}
			return 0;
		}
	}

	return -EOPNOTSUPP;
}

static int tt_hwmon_read_string(struct device *dev, enum hwmon_sensor_types type,
				u32 attr, int channel, const char **str)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	const struct tt_hwmon_label *l;

	for (l = tt_dev->hwmon_labels; l && l->label; l++) {
		if (type == l->type && attr == l->attr) {
			*str = l->label;
			return 0;
		}
	}

	return -EOPNOTSUPP;
}

const struct hwmon_ops tt_hwmon_ops = {
	.is_visible = tt_hwmon_is_visible,
	.read = tt_hwmon_read,
	.read_string = tt_hwmon_read_string,
};
