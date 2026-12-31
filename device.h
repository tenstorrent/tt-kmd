// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_DEVICE_H_INCLUDED
#define TTDRIVER_DEVICE_H_INCLUDED

#include <linux/types.h>
#include <linux/device.h>
#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/refcount.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "ioctl.h"
#include "memory.h"
#include "telemetry.h"
#include "fwlog_kmd.h"

#define MAX_TLB_KINDS 4
#define TT_EVENT_RING_SIZE 256

struct tenstorrent_device_class;
struct chardev_private;

struct tenstorrent_device {
	// dev owns the lifetime of this structure: dev.release (tt_dev_release)
	// frees it when the last reference drops.  Long-lived references (open
	// fds, TLB dma-buf exports, the probe reference dropped by remove) use
	// get_device/put_device.  An open racing remove is additionally covered
	// by the VFS: chrdev_open takes a chardev.kobj reference before calling
	// tt_cdev_open, and chardev.kobj holds dev.kobj (wired by
	// cdev_device_add), so this structure cannot be freed while any open is
	// in flight or any fd remains.
	struct device dev;
	struct cdev chardev;
	struct pci_dev *pdev;
	const struct tenstorrent_device_class *dev_class;
	// The driver has finished with the hardware.  Set once, by
	// tenstorrent_pci_remove, with reset_rwsem held for write, after its last
	// hardware access.  Whoever holds reset_rwsem (either mode) and finds this
	// clear may use the hardware until they release it.  Once set, entry
	// points from outside the driver fail with -ENODEV or skip their hardware
	// access.
	bool detached;
	bool needs_hw_init;
	bool fw_ready; // Firmware answered the last check_fw_ready; cleared by reset
	atomic_long_t reset_gen; // Generation counter, incremented on reset
	struct rw_semaphore reset_rwsem;
	struct dentry *debugfs_root;
	struct proc_dir_entry *procfs_root;

	unsigned int ordinal;
	bool dma_capable;
	bool interrupt_enabled;
	unsigned int interrupt_vectors;	// Allocated while interrupt_enabled
	unsigned int irq_base;		// IRQ of vector 0; MSI vectors are consecutive

	struct mutex chardev_mutex;
	bool chardev_excl_held;	// An O_EXCL fd is currently open
	wait_queue_head_t chardev_excl_waitqueue;

	DECLARE_BITMAP(resource_lock, TENSTORRENT_RESOURCE_LOCK_COUNT);
	wait_queue_head_t resource_lock_waitqueue;

	// Device event records, oldest overwritten first.  The record with seq s
	// is events[s % TT_EVENT_RING_SIZE] while s >= event_tail and
	// s >= event_head - TT_EVENT_RING_SIZE.
	//
	// event_lock is always taken with interrupts off, though nothing pushes
	// from an interrupt handler yet, so that a record can be pushed from any
	// context.
	spinlock_t event_lock;			// Guards events, event_head and event_tail
	u64 event_head;				// seq of the next record
	u64 event_tail;				// seq of the first record since the last reset
	struct tenstorrent_event events[TT_EVENT_RING_SIZE];
	wait_queue_head_t event_waitqueue;	// poll() waiters for new records
	bool events_fw_attached;		// Firmware publishes events

	struct device *hwmon_dev;
	bool telemetry_group_registered;
	const struct tenstorrent_sysfs_attr *telemetry_sysfs;
	u16 telemetry_sysfs_count;
	const struct tt_hwmon_attr *hwmon_attributes;
	const struct tt_hwmon_label *hwmon_labels;

	struct list_head open_fds_list;	// List of struct chardev_private, linked through open_fds field

	// Deferred idle power-down work.  Armed by
	// tenstorrent_update_power_state_locked when the fds' vote drops to
	// idle, dev_class->defer_idle_powerdown is set and
	// idle_power_down_grace_ms > 0.  Cancelled in suspend, reset and remove
	// so an in-flight FW message cannot race them.
	struct delayed_work power_down_work;

	DECLARE_BITMAP(tlbs, TENSTORRENT_MAX_INBOUND_TLBS);
	u32 tlb_counts[MAX_TLB_KINDS];	// Per-device TLB counts (may differ from dev_class defaults)
	refcount_t tlb_refcount[TENSTORRENT_MAX_INBOUND_TLBS];

	struct mutex iatu_mutex;
	struct tenstorrent_outbound_iatu_region outbound_iatus[TENSTORRENT_MAX_OUTBOUND_IATU_REGIONS];

	// Memory of a closed fd that a DMA engine which won't stop may still be
	// reading: struct pinned_page_range.list and struct dmabuf.hash_chain.
	// One fd at most can be in that position, so its close() has the lists
	// to itself; tenstorrent_release_dma_memory() empties them.
	struct list_head kept_pinnings;
	struct hlist_head kept_dmabufs;

	struct attribute **telemetry_attrs;
	struct attribute_group telemetry_group;

	// Per-device sparse tag-to-address cache, sorted by tag_id.
	// Populated by telemetry_probe(); looked up via binary search.
	struct telem_cache_entry *telemetry_cache;
	u16 telemetry_cache_count;

	// Firmware log forwarding.
	struct fw_log_state fw_log;

	struct list_head dmabuf_exports;
	struct mutex dmabuf_export_lock;

	struct mutex arc_msg_mutex; // Always innermost; don't take reset_rwsem while holding.
	struct list_head arc_msg_queue;	// SW queue of chardev_private, via chardev_msg.queue_node
	struct chardev_private *arc_msg_inflight; // owner of the message in the FW queue, or NULL
	bool arc_msg_inflight_abandoned; // discard the in-flight response when it arrives
	u32 arc_msg_inflight_seq; // queue position of the in-flight request; valid while arc_msg_inflight
	atomic_t arc_msg_skip_doorbell; // test hook (debugfs): doorbells to drop, see arc_msg_ring()
};

struct tlb_descriptor;

struct tenstorrent_device_class {
	const char *name;
	u32 instance_size;
	u32 coherent_dma_bits;	// mask for dma_alloc_coherent (ALLOCATE_DMA_BUF)
	u32 streaming_dma_bits;	// mask for dma_map_* (PIN_PAGES); must be >= coherent_dma_bits
	u64 noc_dma_limit;
	u64 noc_pcie_offset;
	u32 tlb_kinds;
	u32 tlb_counts[MAX_TLB_KINDS];
	u64 tlb_sizes[MAX_TLB_KINDS];
	// Attribute groups created with the device and removed with it.  The group
	// exists from device_add until device_del, which is after the remove
	// handler has detached, so show functions must take reset_rwsem shared and
	// check the detached and needs_hw_init flags before touching hardware.
	const struct attribute_group **dev_groups;
	bool (*reset)(struct tenstorrent_device *ttdev, u32 reset_flag);
	bool (*init_device)(struct tenstorrent_device *ttdev);
	// Optional. Check, without waiting, whether firmware has finished booting
	// and accepts messages. Returns 0 when ready, -EAGAIN if not yet, or -EIO
	// if the chip is hung. A class without this hook is assumed ready.
	int (*check_fw_ready)(struct tenstorrent_device *ttdev);
	u32 fw_ready_timeout_ms; // How long probe waits for check_fw_ready
	bool (*init_hardware)(struct tenstorrent_device *ttdev);
	// Tell firmware the driver is going away.  Called by suspend and remove
	// with interrupts disabled, and only on a device that is reachable.
	void (*cleanup_hardware)(struct tenstorrent_device *ttdev);
	void (*cleanup_device)(struct tenstorrent_device *ttdev);
	int (*configure_tlb)(struct tenstorrent_device *ttdev, int tlb, struct tenstorrent_noc_tlb_config *config);
	int (*describe_tlb)(struct tenstorrent_device *ttdev, int tlb, struct tlb_descriptor *tlb_desc);
	void (*save_reset_state)(struct tenstorrent_device *ttdev);
	void (*restore_reset_state)(struct tenstorrent_device *ttdev);
	int (*configure_outbound_atu)(struct tenstorrent_device *ttdev, u32 region, u64 base, u64 limit, u64 target);
	void (*noc_write32)(struct tenstorrent_device *ttdev, u32 x, u32 y, u64 addr, u32 data, int noc);

	// Optional MSI handler invoked from the driver's IRQ handler with the vector
	// that fired. May be NULL for devices with no interrupt handling.
	void (*interrupt)(struct tenstorrent_device *ttdev, unsigned int vector);
	// Most interrupt vectors to ask for; 0 means one. Fewer may be granted.
	unsigned int max_msi_vectors;
	// Reset-safe scalar NOC transfers. width is one of 1, 2, 4, 8.
	// Return 0 on success or a negative errno.
	int (*noc_read)(struct tenstorrent_device *ttdev, u32 x, u32 y, u64 addr, void *value, u32 width, int noc);
	int (*noc_write)(struct tenstorrent_device *ttdev, u32 x, u32 y, u64 addr, const void *value, u32 width, int noc);
	int (*csm_read32)(struct tenstorrent_device *ttdev, u64 addr, u32 *value);
	int (*csm_write32)(struct tenstorrent_device *ttdev, u64 addr, u32 value);
	int (*arc_msg_locate_queue)(struct tenstorrent_device *ttdev, u32 *queue_base, u32 *num_entries);
	void (*arc_msg_trigger)(struct tenstorrent_device *ttdev);
	// Optional. Called once for each fd that starts or stops using DMA, with
	// chardev_mutex held. dma_disable must not touch the hardware: the device
	// may be detached.
	int (*dma_enable)(struct tenstorrent_device *ttdev);
	void (*dma_disable)(struct tenstorrent_device *ttdev);
	// Present if dma_enable is. Run a host-to-device DMA_TRANSFER to its end, for
	// an fd with DMA enabled. Called with reset_rwsem held shared; may drop and retake it.
	// Sets error_index if a descriptor is the reason for an -EINVAL.
	long (*dma_transfer)(struct chardev_private *priv, const struct tenstorrent_dma_transfer *args,
			     u32 *error_index);
	// Present if dma_enable is. Stop DMA and end every request.
	// Called with reset_rwsem held for write; reachable says whether the
	// hardware may be touched.
	void (*dma_quiesce)(struct tenstorrent_device *ttdev, bool reachable);
	// Optional. Called before bus mastering is enabled, once firmware is ready
	// or has been given up on. Stop DMA that an earlier binding of the driver
	// left running. Returns false if there may still be some.
	bool (*dma_stop_leftover)(struct tenstorrent_device *ttdev);
	int (*set_power_state)(struct tenstorrent_device *ttdev, struct tenstorrent_power_state *power_state);
	int (*read_telemetry_tag)(struct tenstorrent_device *ttdev, u64 address, u32 *value);
	int (*populate_telemetry_cache)(struct tenstorrent_device *ttdev,
				       struct telem_cache_entry *cache, u16 count);
	const char *hwmon_name;
	const struct hwmon_chip_info *hwmon_chip_info;

	// If true, the idle power-down message is sent from a delayed work
	// item armed when the last fd closes, rather than synchronously from
	// release().  Honors idle_power_down_grace_ms: a value of 0 falls
	// back to the synchronous path even when this is true.  If false,
	// release() unconditionally sends synchronously (historical
	// behavior).
	bool defer_idle_powerdown;
};

void tt_dev_release(struct device *dev);

static inline int tt_dev_check_fw_ready(struct tenstorrent_device *tt_dev)
{
	const struct tenstorrent_device_class *cls = tt_dev->dev_class;
	int r = cls->check_fw_ready ? cls->check_fw_ready(tt_dev) : 0;

	tt_dev->fw_ready = (r == 0);
	return r;
}

#endif
