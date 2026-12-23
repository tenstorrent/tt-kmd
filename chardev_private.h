// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TENSTORRENT_CHARDEV_PRIVATE_H_INCLUDED
#define TENSTORRENT_CHARDEV_PRIVATE_H_INCLUDED

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/hashtable.h>
#include <linux/sched.h>
#include <linux/refcount.h>

#include "ioctl.h"
#include "msgqueue.h"
#include "smcmsg.h"

struct file;
struct tenstorrent_device;

// Per-fd ARC message state.  Guarded by the device's arc_msg_mutex (not
// priv->mutex), because the queue pump reaches across fds to deliver a
// response to whichever fd owns the in-flight message.
enum chardev_msg_state {
	CHARDEV_MSG_IDLE = 0,	// no message; legal: POST, ABANDON
	CHARDEV_MSG_QUEUED,	// in the SW queue; legal: POLL, ABANDON
	CHARDEV_MSG_SUBMITTED,	// pushed to FW, awaiting response; legal: POLL, ABANDON
	CHARDEV_MSG_COMPLETED,	// response in buf or errno in error; legal: POLL (consumes it, back to IDLE), ABANDON
};

struct chardev_msg {
	enum chardev_msg_state state;
	struct arc_msg buf;		// request on POST, overwritten by the response
	int error;			// 0 if buf holds a response; else the errno POLL returns
	struct list_head queue_node;	// node in tenstorrent_device.arc_msg_queue
};

enum bar_mapping_type { BAR_MAPPING_UC, BAR_MAPPING_WC };
enum tenstorrent_vma_type { TT_VMA_BAR, TT_VMA_TLB };

struct tenstorrent_mmap_vma {
	struct list_head list;
	struct vm_area_struct *vma;
	enum tenstorrent_vma_type type;
	enum bar_mapping_type cache_mode;

	union {
		// BAR mapping metadata
		struct {
			unsigned int bar_index;
			u64 offset;
			u64 size;
		} bar;

		// TLB mapping metadata
		struct {
			int id;
		} tlb;
	};
};

#define DMABUF_HASHTABLE_BITS 4
struct dmabuf {
	struct hlist_node hash_chain;

	void *ptr;	// kernel address for dma buffer
	dma_addr_t phys;
	u64 size;	// always a multiple of PAGE_SIZE
	u8 index;
	int outbound_iatu_region;

	// SMC messages in flight that use this buffer, and whether its fd has
	// closed.  Guarded by the device's smcmsg pool lock.
	unsigned int smc_refs;
	bool smc_orphaned;
	struct list_head smc_free_node;
};

// This is our device-private data assocated with each open character device fd.
// Accessed through struct file::private_data.
struct chardev_private {
	struct tenstorrent_device *device;
	struct mutex mutex;
	DECLARE_HASHTABLE(dmabufs, DMABUF_HASHTABLE_BITS);	// keyed on by dmabuf.index, chained on struct dmabuf.hash_chain
	struct list_head pinnings;	// struct pinned_page_range.list
	struct list_head peer_mappings; // struct peer_resource_mapping.list

	struct list_head vma_list;	// struct tenstorrent_mmap_vma.list
	struct mutex vma_lock;		// Protects vma_list

	struct pid *pid;
	char comm[TASK_COMM_LEN];

	DECLARE_BITMAP(resource_lock, TENSTORRENT_RESOURCE_LOCK_COUNT);

	struct list_head open_fd;	// node in struct tenstorrent_device.open_fds_list

	DECLARE_BITMAP(tlbs, TENSTORRENT_MAX_INBOUND_TLBS);	// TLBs owned by this fd

	// Protects tlbs and serializes TLB ownership check-then-act sequences
	// (e.g. mmap of a window vs FREE_TLB). The mmap path takes it with
	// mmap_lock held, so never access userspace memory or pin user pages
	// while holding it. Ordering: mmap_lock -> tlb_mutex -> vma_lock;
	// also chardev_mutex -> tlb_mutex (reset reclaim).
	struct mutex tlb_mutex;

	struct tenstorrent_set_noc_cleanup noc_cleanup; // NOC write on release action
	struct tenstorrent_power_state power_state; // Power state for this fd; guarded by device chardev_mutex

	struct chardev_msg arc_msg; // Per-fd ARC message; guarded by device arc_msg_mutex

	struct mutex event_mutex;	// Serializes READ_EVENTS on this fd
	u64 event_cursor;		// seq of the next event record to read; guarded by device event_lock

	struct smcmsg_client smc;	// SMC messages and completions; guarded by the device's smcmsg pool lock

	long open_reset_gen; // Reset generation at open time
};

struct chardev_private *get_tenstorrent_priv(struct file *f);
long tt_cdev_ioctl_check(struct chardev_private *priv, unsigned int cmd);

#endif
