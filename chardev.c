// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include "chardev.h"

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/cdev.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
// dev_is_dma_coherent() moved from dma-noncoherent.h to dma-map-ops.h in 5.10.
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
#include <linux/dma-map-ops.h>
#else
#include <linux/dma-noncoherent.h>
#endif
#include <linux/sched/signal.h>

#include "chardev_private.h"
#include "device.h"
#include "enumerate.h"
#include "ioctl.h"
#include "pcie.h"
#include "memory.h"
#include "module.h"
#include "tlb.h"

#define TT_POWER_FLAG_ALL 0x7FFF

static dev_t tt_device_id;
static struct class *tt_dev_class;
static unsigned int tt_max_devices;

static long tt_cdev_ioctl(struct file *, unsigned int, unsigned long);
static int tt_cdev_mmap(struct file *, struct vm_area_struct *);
static int tt_cdev_open(struct inode *, struct file *);
static int tt_cdev_release(struct inode *, struct file *);
static __poll_t tt_cdev_poll(struct file *, poll_table *);

static struct file_operations chardev_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = tt_cdev_ioctl,
	.mmap = tt_cdev_mmap,
	.poll = tt_cdev_poll,
	.open = tt_cdev_open,
	.release = tt_cdev_release,
};

int init_char_driver(unsigned int max_devices)
{
	int res;

	tt_max_devices = max_devices;

	// Allocate a device major/minor (one minor) for this driver.
	res = alloc_chrdev_region(&tt_device_id, 0, max_devices, TENSTORRENT);
	if (res < 0)
		goto alloc_chrdev_region_failed;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0) || TT_RHEL_RELEASE_GE(9, 4)
	tt_dev_class = class_create(TENSTORRENT);
#else
	tt_dev_class = class_create(THIS_MODULE, TENSTORRENT);
#endif
	if (IS_ERR(tt_dev_class)) {
		tt_dev_class = NULL;
		goto class_create_failed;
	}

	return 0;

class_create_failed:
	unregister_chrdev_region(tt_device_id, max_devices);
alloc_chrdev_region_failed:
	return res;
}

void cleanup_char_driver(void)
{
	class_destroy(tt_dev_class);
	tt_dev_class = NULL;

	unregister_chrdev_region(tt_device_id, tt_max_devices);
}

static dev_t devt_for_device(struct tenstorrent_device *tt_dev)
{
	return MKDEV(MAJOR(tt_device_id), MINOR(tt_device_id) + tt_dev->ordinal);
}

int tenstorrent_register_device(struct tenstorrent_device *tt_dev)
{
	dev_t devt = devt_for_device(tt_dev);
	char name[16];

	init_waitqueue_head(&tt_dev->resource_lock_waitqueue);
	init_waitqueue_head(&tt_dev->chardev_excl_waitqueue);

	// device_initialize creates the reference that tenstorrent_pci_remove
	// drops.  dev.release makes the device kobject the owner of tt_dev's
	// memory: cdev_device_add (below) parents chardev.kobj under dev.kobj,
	// so the VFS references taken by chrdev_open keep tt_dev alive across
	// remove until the last fd closes.  See the comment in device.h.
	device_initialize(&tt_dev->dev);
	tt_dev->dev.devt = devt;
	tt_dev->dev.class = tt_dev_class;
	tt_dev->dev.parent = &tt_dev->pdev->dev;
	tt_dev->dev.groups = tt_dev->dev_class->dev_groups;
	tt_dev->dev.release = tt_dev_release;

	tt_dev->dev.id = tt_dev->ordinal;
	dev_set_name(&tt_dev->dev, TENSTORRENT "/%d", tt_dev->ordinal);

	snprintf(name, sizeof(name), "%d", tt_dev->ordinal);
	if (tt_debugfs_root)
		tt_dev->debugfs_root = debugfs_create_dir(name, tt_debugfs_root);
	tt_dev->procfs_root = proc_mkdir(name, tt_procfs_root);
	if (tt_dev->procfs_root)
		proc_create_single_data("pids", 0444, tt_dev->procfs_root, pids_proc_show, tt_dev);

	INIT_LIST_HEAD(&tt_dev->open_fds_list);

	cdev_init(&tt_dev->chardev, &chardev_fops);
	return cdev_device_add(&tt_dev->chardev, &tt_dev->dev);
}

void tenstorrent_unregister_device(struct tenstorrent_device *tt_dev)
{
	debugfs_remove_recursive(tt_dev->debugfs_root);
	proc_remove(tt_dev->procfs_root);
	cdev_device_del(&tt_dev->chardev, &tt_dev->dev);
}

static long ioctl_get_device_info(struct chardev_private *priv,
				  struct tenstorrent_get_device_info __user *arg)
{
	const struct pci_dev *pdev = priv->device->pdev;
	u32 bytes_to_copy;

	struct tenstorrent_get_device_info_in in;
	struct tenstorrent_get_device_info_out out;
	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	out.output_size_bytes = sizeof(out);
	out.vendor_id = pdev->vendor;
	out.device_id = pdev->device;
	out.subsystem_vendor_id = pdev->subsystem_vendor;
	out.subsystem_id = pdev->subsystem_device;
	out.bus_dev_fn = PCI_DEVID(pdev->bus->number, pdev->devfn);
	out.max_dma_buf_size_log2 = MAX_DMA_BUF_SIZE_LOG2;
	out.pci_domain = pci_domain_nr(pdev->bus);
	if (!dev_is_dma_coherent(&priv->device->pdev->dev))
		out.flags |= TENSTORRENT_DEVICE_INFO_DMA_NONCOHERENT;

	if (clear_user(&arg->out, in.output_size_bytes) != 0)
		return -EFAULT;

	bytes_to_copy = min(in.output_size_bytes, (u32)sizeof(out));

	if (copy_to_user(&arg->out, &out, bytes_to_copy) != 0)
		return -EFAULT;

	return 0;
}

static long ioctl_get_driver_info(struct chardev_private *priv,
				  struct tenstorrent_get_driver_info __user *arg)
{
	u32 bytes_to_copy;

	struct tenstorrent_get_driver_info_in in;
	struct tenstorrent_get_driver_info_out out;
	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	out.output_size_bytes = sizeof(out);
	out.driver_version = TENSTORRENT_DRIVER_VERSION;
	out.driver_version_major = TENSTORRENT_DRIVER_VERSION_MAJOR;
	out.driver_version_minor = TENSTORRENT_DRIVER_VERSION_MINOR;
	out.driver_version_patch = TENSTORRENT_DRIVER_VERSION_PATCH;

	if (clear_user(&arg->out, in.output_size_bytes) != 0)
		return -EFAULT;

	bytes_to_copy = min(in.output_size_bytes, (u32)sizeof(out));

	if (copy_to_user(&arg->out, &out, bytes_to_copy) != 0)
		return -EFAULT;

	return 0;
}

// Reset reinitializes the FW queue, dropping every queued/in-flight request.
// Return all owners to IDLE and clear the queue so nothing later acts on a
// destroyed message: a close()-time abandon becomes a no-op, and the surviving
// resetter's POLL sees nothing outstanding.
static void arc_msg_reset_scrub(struct tenstorrent_device *tt_dev)
{
	struct chardev_private *priv, *tmp;

	mutex_lock(&tt_dev->arc_msg_mutex);

	list_for_each_entry_safe(priv, tmp, &tt_dev->arc_msg_queue, arc_msg.queue_node) {
		list_del_init(&priv->arc_msg.queue_node);
		priv->arc_msg.state = CHARDEV_MSG_IDLE;
	}

	// An abandoned in-flight owner may already have been freed by close()
	// (see arc_msg_abandon), so don't dereference it; we drop the pointer
	// unconditionally below either way.
	if (tt_dev->arc_msg_inflight && !tt_dev->arc_msg_inflight_abandoned)
		tt_dev->arc_msg_inflight->arc_msg.state = CHARDEV_MSG_IDLE;
	tt_dev->arc_msg_inflight = NULL;
	tt_dev->arc_msg_inflight_abandoned = false;

	mutex_unlock(&tt_dev->arc_msg_mutex);
}

// Event records belong to the device's lifetime, which a reset ends: discard
// them all, and leave the resetter's fd with nothing to read.  Every other fd
// is now invalid.
//
// The firmware's event source ends with it too.  Detach it here, so that
// nothing reads the old firmware's records into the new lifetime before
// init_hardware finds the event source again.  Not every reset clears
// fw_ready (CONFIG_WRITE doesn't), so that alone would not stop it.  Caller
// holds reset_rwsem exclusive, which keeps the device class from reading
// records meanwhile, and event_lock.
static void reset_events(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;

	lockdep_assert_held(&tt_dev->event_lock);

	tt_dev->events_fw_attached = false;
	tt_dev->event_tail = tt_dev->event_head;
	priv->event_cursor = tt_dev->event_head;
}

// Bump the device's reset generation and bring this fd's open_reset_gen along
// with it. Other fds become permanently invalid, but the resetter keeps a live
// fd so it can complete the reset sequence without a close/reopen window.
//
// poll() checks the generation without reset_rwsem, so the two change
// together under event_lock, which poll() takes: it never sees the resetter's
// own fd as invalid, nor the discarded records as unread.
static void bump_reset_gen(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;

	spin_lock_irq(&tt_dev->event_lock);
	priv->open_reset_gen = atomic_long_inc_return(&tt_dev->reset_gen);
	reset_events(priv);
	spin_unlock_irq(&tt_dev->event_lock);

	arc_msg_reset_scrub(tt_dev);
}

// Reclaim TLB windows from fds this reset invalidated.
// An invalidated fd can only free its windows at close(), which a wedged
// process may never reach, leaking windows until the pool is exhausted.
// Caller holds reset_rwsem exclusive and has already called bump_reset_gen()
// and tenstorrent_vma_zap().
static void tenstorrent_reset_reclaim_tlbs(struct tenstorrent_device *tt_dev)
{
	struct chardev_private *priv;
	long gen = atomic_long_read(&tt_dev->reset_gen);
	unsigned int bitpos;

	mutex_lock(&tt_dev->chardev_mutex);
	list_for_each_entry(priv, &tt_dev->open_fds_list, open_fd) {
		// Skip the resetting fd, since it survives the reset.
		if (priv->open_reset_gen == gen)
			continue;

		mutex_lock(&priv->tlb_mutex);
		for_each_set_bit(bitpos, priv->tlbs, TENSTORRENT_MAX_INBOUND_TLBS) {
			tenstorrent_device_free_tlb(tt_dev, bitpos);
			clear_bit(bitpos, priv->tlbs);
		}
		mutex_unlock(&priv->tlb_mutex);
	}
	mutex_unlock(&tt_dev->chardev_mutex);
}

// A reset leaves firmware in its own default power state, with everything on,
// whatever the fds had voted.  Send the vote again, as probe does.  The vote
// counts the fd that issued the reset, which survives it, and any fds opened
// since; other fds from before the reset no longer count.  If none of those
// has voted, this powers the chip down.
static void tenstorrent_reapply_power_state(struct tenstorrent_device *tt_dev)
{
	int r;

	if (!power_policy || !tt_dev->fw_ready)
		return;

	r = tenstorrent_update_power_state(tt_dev);
	if (r < 0)
		dev_warn(&tt_dev->pdev->dev, "Failed to set power state after reset: %d\n", r);
}

// Finish a reset once it has reached the chip. Returns 0 on success, -EAGAIN
// if POST_RESET_POLL should be retried, or -EIO on failure.
static int tenstorrent_post_reset(struct tenstorrent_device *tt_dev, bool poll)
{
	struct pci_dev *pdev = tt_dev->pdev;
	int r;

	// While the link is down config reads return all-ones, which reads as
	// the marker still being set.
	if (!is_reset_marker_zero(pdev))
		return poll ? -EAGAIN : -EIO;

	// In the hotplug case, needs_hw_init is false and probe has already
	// re-initialized the device. It waited for firmware itself, so if
	// firmware is not ready now, POST_RESET_POLL reports that probe gave up.
	if (!tt_dev->needs_hw_init)
		return (poll && !tt_dev->fw_ready) ? -EIO : 0;

	// This was an in-place reset, so re-initialize now, and clear
	// needs_hw_init only if that succeeds so a failed POST_RESET can be
	// retried.
	if (!safe_pci_restore_state(pdev))
		return -EIO;

	r = tt_dev_check_fw_ready(tt_dev);

	// A hung chip cannot be initialized.
	if (r == -EIO)
		return -EIO;

	// POST_RESET carries on without firmware and re-initializes as far as it
	// can, so that low-level tools can get at the chip.
	if (r == -EAGAIN) {
		if (poll)
			return -EAGAIN;

		dev_warn(&pdev->dev, "Firmware not ready; re-initializing without it\n");
	}

	tt_dev->dev_class->restore_reset_state(tt_dev);
	if (!tt_dev->dev_class->init_hardware(tt_dev))
		return -EIO;

	// Rescan in case firmware was updated before this reset, and register
	// telemetry if probe could not.
	tt_telemetry_init(tt_dev);

	tt_dev->needs_hw_init = false;
	tenstorrent_reapply_power_state(tt_dev);
	return 0;
}

// Callers of POST_RESET issue it once and cannot retry, so wait for firmware
// on their behalf, checking as POST_RESET_POLL would, and carry on without it
// if it does not come up in time. Only a fatal signal cuts the wait short.
static int tenstorrent_post_reset_wait(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;
	ktime_t end;
	int r;

	// After a hotplug reset probe has already done the waiting.
	if (!tt_dev->needs_hw_init)
		return tenstorrent_post_reset(tt_dev, false);

	// A reset that has not reached the chip fails right away, as it always
	// has. Decide that here, on this one reading of the marker: if
	// tenstorrent_post_reset were left to read it again, a reset that landed
	// in between would be re-initialized without waiting for firmware.
	if (!is_reset_marker_zero(tt_dev->pdev))
		return -EIO;

	end = ktime_add_ms(ktime_get(), tt_dev->dev_class->fw_ready_timeout_ms);

	while ((r = tenstorrent_post_reset(tt_dev, true)) == -EAGAIN) {
		if (ktime_after(ktime_get(), end))
			return tenstorrent_post_reset(tt_dev, false);

		// Don't hold up other users of the device, or its removal, between
		// checks; needs_hw_init keeps it restricted meanwhile. Reacquire so
		// the caller's matching up_write in tt_cdev_ioctl stays balanced.
		up_write(&tt_dev->reset_rwsem);
		schedule_timeout_killable(msecs_to_jiffies(100));
		down_write(&tt_dev->reset_rwsem);

		if (fatal_signal_pending(current))
			return -EINTR;

		// A reset or remove may have happened while reset_rwsem was dropped.
		r = tt_cdev_ioctl_check(priv, TENSTORRENT_IOCTL_RESET_DEVICE);
		if (r)
			return r;
	}

	return r;
}

static long ioctl_reset_device(struct chardev_private *priv,
			       struct tenstorrent_reset_device __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct pci_dev *pdev = priv->device->pdev;
	bool ok;
	u32 bytes_to_copy;

	struct tenstorrent_reset_device_in in;
	struct tenstorrent_reset_device_out out;
	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	// Refuse a destructive in-place reset while any TLB window is exported as
	// a dma-buf: an importer may be doing peer-to-peer DMA into it, and a
	// pin-only importer cannot be revoked to make the reset safe. See the
	// EXPORT_TLB_DMABUF rationale in ioctl.h. RESTORE_STATE and the POST_RESET
	// flags are the re-init halves of a reset sequence, not destructive, so
	// they are left alone.
	switch (in.flags) {
	case TENSTORRENT_RESET_DEVICE_RESET_PCIE_LINK:
	case TENSTORRENT_RESET_DEVICE_CONFIG_WRITE:
	case TENSTORRENT_RESET_DEVICE_USER_RESET:
	case TENSTORRENT_RESET_DEVICE_ASIC_RESET:
	case TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET:
		if (tenstorrent_has_tlb_dmabuf_exports(tt_dev))
			return -EBUSY;
		break;
	default:
		break;
	}

	// Drain any deferred idle powerdown before disturbing the device.
	// open()/release() take reset_rwsem shared and we hold it exclusive
	// here, so no new arm can land between the cancel and the reset.
	cancel_delayed_work_sync(&tt_dev->power_down_work);

	if (in.flags == TENSTORRENT_RESET_DEVICE_RESTORE_STATE) {
		if (safe_pci_restore_state(pdev)) {
			priv->device->dev_class->restore_reset_state(priv->device);
			ok = priv->device->dev_class->init_hardware(priv->device);
		} else {
			ok = false;
		}

		// RESTORE_STATE is how the legacy resets finish.
		if (ok)
			tenstorrent_reapply_power_state(tt_dev);
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_RESET_PCIE_LINK) {
		tenstorrent_vma_zap(tt_dev);
		ok = pcie_hot_reset_and_restore_state(pdev);
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_CONFIG_WRITE) {
		bump_reset_gen(priv);
		tenstorrent_vma_zap(tt_dev);
		tenstorrent_reset_reclaim_tlbs(tt_dev);
		tenstorrent_forget_iatus(tt_dev);
		ok = pcie_timer_interrupt(pdev);
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_USER_RESET) {
		bump_reset_gen(priv);
		tenstorrent_vma_zap(tt_dev);
		tenstorrent_reset_reclaim_tlbs(tt_dev);
		tenstorrent_forget_iatus(tt_dev);
		ok = set_reset_marker(pdev);
		priv->device->needs_hw_init = true;
		priv->device->fw_ready = false;
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_ASIC_RESET) {
		bump_reset_gen(priv);
		tenstorrent_vma_zap(tt_dev);
		tenstorrent_reset_reclaim_tlbs(tt_dev);
		tenstorrent_forget_iatus(tt_dev);
		ok = priv->device->dev_class->reset(priv->device, in.flags);
		priv->device->needs_hw_init = true;
		priv->device->fw_ready = false;
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET) {
		bump_reset_gen(priv);
		tenstorrent_vma_zap(tt_dev);
		tenstorrent_reset_reclaim_tlbs(tt_dev);
		tenstorrent_forget_iatus(tt_dev);
		ok = priv->device->dev_class->reset(priv->device, in.flags);
		priv->device->needs_hw_init = true;
		priv->device->fw_ready = false;
	} else if (in.flags == TENSTORRENT_RESET_DEVICE_POST_RESET ||
		   in.flags == TENSTORRENT_RESET_DEVICE_POST_RESET_POLL) {
		int r;

		if (in.flags == TENSTORRENT_RESET_DEVICE_POST_RESET_POLL)
			r = tenstorrent_post_reset(tt_dev, true);
		else
			r = tenstorrent_post_reset_wait(priv);

		// Anything but a failed reset is the ioctl's own error.
		if (r && r != -EIO)
			return r;

		ok = (r == 0);
	} else {
		return -EINVAL;
	}

	out.output_size_bytes = sizeof(out);
	out.result = !ok;

	// Wake any LOCK_CTL ACQUIRE_BLOCKING waiters. If reset_gen was bumped
	// or the device is otherwise unusable for them, they will observe it
	// and return -ENODEV instead of waiting forever for a lock that no
	// pre-reset fd can ever release via ioctl.
	wake_up_interruptible(&tt_dev->resource_lock_waitqueue);

	// Likewise, poll() on a pre-reset fd must report EPOLLHUP.
	wake_up_interruptible(&tt_dev->event_waitqueue);

	if (clear_user(&arg->out, in.output_size_bytes) != 0)
		return -EFAULT;

	bytes_to_copy = min(in.output_size_bytes, (u32)sizeof(out));

	if (copy_to_user(&arg->out, &out, bytes_to_copy) != 0)
		return -EFAULT;

	return 0;
}

// Resource locks survive reset.  A reset invalidates every pre-reset fd
// (open_reset_gen no longer matches reset_gen), so the holder cannot release
// via ioctl; only close(fd) clears the bits.  ACQUIRE_BLOCKING from a
// pre-reset fd therefore returns -ENODEV after a reset because the fd is no
// longer allowed to acquire anything.
//
// Holding reset_rwsem across wait_event_interruptible deadlocks RESET_DEVICE
// (which needs the rwsem for write) and starves all other ioctls because the
// rwsem is writer-fair.  Drop it for the duration of the wait and reacquire
// before returning so the caller's matching up_read in tt_cdev_ioctl stays
// balanced.
static long acquire_resource_lock_blocking(struct chardev_private *priv, u8 idx)
{
	struct tenstorrent_device *tt_dev = priv->device;
	bool got_bit = false;
	long w = 0;

	up_read(&tt_dev->reset_rwsem);

	while (!got_bit) {
		w = wait_event_interruptible(tt_dev->resource_lock_waitqueue,
			!test_bit(idx, tt_dev->resource_lock) ||
			tt_dev->detached ||
			atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen);
		if (w)
			break;
		if (tt_dev->detached ||
		    atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen)
			break;
		got_bit = !test_and_set_bit(idx, tt_dev->resource_lock);
	}

	down_read(&tt_dev->reset_rwsem);

	if (w)
		return -ERESTARTSYS;

	// If a reset/remove raced in after we set the device bit, give the
	// bit back: the reset is treated as having won against the unlock
	// that would have made the bit takeable.  The caller never observes
	// a successful acquire on a fd that is now invalid.
	if (tt_dev->detached ||
	    atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen) {
		if (got_bit) {
			clear_bit(idx, tt_dev->resource_lock);
			wake_up_interruptible(&tt_dev->resource_lock_waitqueue);
		}
		return -ENODEV;
	}

	if (!got_bit)
		return -ENODEV;

	set_bit(idx, priv->resource_lock);
	return 0;
}

// Ordering invariant: acquire sets global then local; release clears local then
// global. This ensures the global bit is always set while the local bit is set.
static long ioctl_lock_ctl(struct chardev_private *priv, struct tenstorrent_lock_ctl __user *arg)
{
	u32 bytes_to_copy;
	long blocking_ret;

	struct tenstorrent_lock_ctl_in in;
	struct tenstorrent_lock_ctl_out out;

	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	if (in.index >= TENSTORRENT_RESOURCE_LOCK_COUNT)
		return -EINVAL;

	switch (in.flags) {
	case TENSTORRENT_LOCK_CTL_ACQUIRE:
		if (!test_and_set_bit(in.index, priv->device->resource_lock)) {
			set_bit(in.index, priv->resource_lock);
			out.value = 1;	// Acquired
		} else {
			out.value = 0;	// Failed to acquire
		}
		break;
	case TENSTORRENT_LOCK_CTL_ACQUIRE_BLOCKING:
		blocking_ret = acquire_resource_lock_blocking(priv, in.index);
		if (blocking_ret)
			return blocking_ret;
		out.value = 1;
		break;
	case TENSTORRENT_LOCK_CTL_RELEASE:
		if (test_and_clear_bit(in.index, priv->resource_lock)) {
			clear_bit(in.index, priv->device->resource_lock);
			wake_up_interruptible(&priv->device->resource_lock_waitqueue);
			out.value = 1;	// Released
		} else {
			out.value = 0;	// Failed to release
		}
		break;
	case TENSTORRENT_LOCK_CTL_TEST:
		// Bit 0: this fd holds the lock. Bit 1: any fd holds the lock.
		out.value = (test_bit(in.index, priv->device->resource_lock) << 1) |
			    test_bit(in.index, priv->resource_lock);
		break;
	default:
		return -EINVAL;
	}

	if (clear_user(&arg->out, in.output_size_bytes) != 0)
		return -EFAULT;

	bytes_to_copy = min(in.output_size_bytes, (u32)sizeof(out));

	if (copy_to_user(&arg->out, &out, bytes_to_copy) != 0)
		return -EFAULT;

	return 0;
}

// Validate and store one action; shared by both SET_NOC_CLEANUP ioctls.
static long set_noc_cleanup(struct chardev_private *priv, const struct tenstorrent_set_noc_cleanup2 *data)
{
	struct tenstorrent_device *tt_dev = priv->device;
	bool wait = data->flags & TENSTORRENT_NOC_CLEANUP_WAIT;

	// First, ensure the underlying device class supports this operation.
	if (!tt_dev->dev_class->noc_write32 || !tt_dev->dev_class->noc_read)
		return -EOPNOTSUPP;

	if (data->flags & ~TENSTORRENT_NOC_CLEANUP_WAIT)
		return -EINVAL;

	if (data->index >= TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES)
		return -EINVAL;

	// The `enabled` field acts as a boolean; reject other values.
	if (data->enabled > 1)
		return -EINVAL;

	// Address must be 4-byte aligned.
	if (data->addr & 0x3)
		return -EINVAL;

	// A read returns all-ones when the device is off the bus or the NOC read
	// never completes (a hung NOC or an unreachable target), so all-ones
	// cannot be an acknowledgement.
	if (wait && ((data->wait_addr & 0x3) || data->wait_value == U32_MAX))
		return -EINVAL;

	if (!wait && (data->wait_addr != 0 || data->wait_value != 0))
		return -EINVAL;

	// NOC must be either 0 or 1.
	if (data->noc > 1)
		return -EINVAL;

	// TODO: Implement a more robust coordinate validation scheme.
	if (data->x > 63 || data->y > 63)
		return -EINVAL;

	mutex_lock(&priv->mutex);
	priv->noc_cleanup[data->index] = (struct noc_cleanup_entry) {
		.enabled = data->enabled,
		.wait = wait,
		.x = data->x,
		.y = data->y,
		.noc = data->noc,
		.addr = data->addr,
		.data = data->data,
		.wait_addr = data->wait_addr,
		.wait_value = data->wait_value,
	};
	mutex_unlock(&priv->mutex);

	return 0;
}

static long ioctl_set_noc_cleanup(struct chardev_private *priv,
			   struct tenstorrent_set_noc_cleanup __user *arg)
{
	struct tenstorrent_set_noc_cleanup data = {0};

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	// The `argsz` field allows the kernel to validate that the userspace caller
	// has the same understanding of the structure size. For this specific
	// version of the API, we require an exact match.
	if (data.argsz != sizeof(data))
		return -EINVAL;

	// Validate reserved fields to ensure future compatibility.
	if (data.flags != 0)
		return -EINVAL;

	// Action 0, without a wait. reserved0 was never checked, so it is ignored.
	return set_noc_cleanup(priv, &(struct tenstorrent_set_noc_cleanup2) {
		.enabled = data.enabled,
		.x = data.x,
		.y = data.y,
		.noc = data.noc,
		.addr = data.addr,
		.data = data.data & 0xFFFFFFFF,
	});
}

static long ioctl_set_noc_cleanup2(struct chardev_private *priv,
				   struct tenstorrent_set_noc_cleanup2 __user *arg)
{
	struct tenstorrent_set_noc_cleanup2 data = {0};

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	if (data.argsz != sizeof(data))
		return -EINVAL;

	return set_noc_cleanup(priv, &data);
}

// Validate the common header of a NOC read/write request. The two request
// structs share an identical layout, so a single validator covers both.
static long validate_noc_io(u32 argsz, u32 flags, u16 x, u16 y, const u8 reserved0[2],
			    u8 noc, u8 width, u64 addr, u32 expected_argsz)
{
	if (argsz != expected_argsz)
		return -EINVAL;

	if (flags != 0 || reserved0[0] != 0 || reserved0[1] != 0)
		return -EINVAL;

	if (x > 63 || y > 63)
		return -EINVAL;

	// NOC must be either 0 or 1.
	if (noc > 1)
		return -EINVAL;

	// Only 1, 2, 4, and 8 byte transfers are supported.
	if (width != 1 && width != 2 && width != 4 && width != 8)
		return -EINVAL;

	// The KMD cannot validate the address itself, but it must be naturally
	// aligned to the transfer width.
	if (addr & (width - 1))
		return -EINVAL;

	return 0;
}

static long ioctl_noc_read(struct chardev_private *priv, struct tenstorrent_noc_io __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_noc_io data = {0};
	u64 value = 0;
	long ret;

	if (!tt_dev->dev_class->noc_read)
		return -EOPNOTSUPP;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	ret = validate_noc_io(data.argsz, data.flags, data.x, data.y, data.reserved0, data.noc,
			      data.width, data.addr, sizeof(data));
	if (ret)
		return ret;

	ret = tt_dev->dev_class->noc_read(tt_dev, data.x, data.y, data.addr, &value, data.width, data.noc);
	if (ret)
		return ret;

	data.value = value;

	if (copy_to_user(arg, &data, sizeof(data)) != 0)
		return -EFAULT;

	return 0;
}

static long ioctl_noc_write(struct chardev_private *priv, struct tenstorrent_noc_io __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_noc_io data = {0};
	long ret;

	if (!tt_dev->dev_class->noc_write)
		return -EOPNOTSUPP;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	ret = validate_noc_io(data.argsz, data.flags, data.x, data.y, data.reserved0, data.noc,
			      data.width, data.addr, sizeof(data));
	if (ret)
		return ret;

	// Only the low data.width bytes of data.value are written.
	return tt_dev->dev_class->noc_write(tt_dev, data.x, data.y, data.addr, &data.value, data.width, data.noc);
}

// An fd votes for power unless it is power-aware and has requested nothing.
static bool fd_has_power_contribution(const struct chardev_private *priv)
{
	return !(priv->power_state.validity == TT_POWER_VALIDITY(15, 0) && priv->power_state.power_flags == 0);
}

// Combine the votes of every current-generation fd into the state to send.
static void aggregate_power_state_locked(struct tenstorrent_device *tt_dev,
					 struct tenstorrent_power_state *out)
{
	struct tenstorrent_power_state power_state = { 0 };
	struct chardev_private *priv;
	u8 max_settings_count = 0;

	lockdep_assert_held(&tt_dev->chardev_mutex);

	list_for_each_entry(priv, &tt_dev->open_fds_list, open_fd) {
		u8 flags_count;
		u8 settings_count;
		u16 unspecified_flags_mask;
		u16 effective_flags;
		int i;

		// Skip fds that have a different reset generation than the device.
		if (atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen)
			continue;

		// Extract validity counts from the packed validity field.
		// Bits 0-3: number of valid flags (0-15)
		// Bits 4-7: number of valid settings (0-14)
		flags_count = (priv->power_state.validity >> 0) & 0xF;
		settings_count = (priv->power_state.validity >> 4) & 0xF;
		max_settings_count = max(max_settings_count, settings_count);

		// Create a mask of flags the FD didn't specify (bits past flags_count).
		// These unspecified flags default to ON for backward compatibility.
		// Bit 15 is reserved per firmware spec, so mask to bits 0-14 (0x7FFF).
		unspecified_flags_mask = ~((1U << flags_count) - 1) & TT_POWER_FLAG_ALL;

		// Apply the aggregation formula: OR this FD's explicit power_flags
		// with the unspecified flags (defaulted to ON). This ensures older
		// clients that don't know about newer power flags won't turn them off.
		effective_flags = priv->power_state.power_flags | unspecified_flags_mask;

		// OR this FD's effective flags into the aggregate.
		power_state.power_flags |= effective_flags;

		// Aggregate power_settings: for each setting index, take the maximum
		// value across all FDs that have marked that setting as valid.
		settings_count = min_t(u8, settings_count, ARRAY_SIZE(power_state.power_settings));
		for (i = 0; i < settings_count; i++)
			power_state.power_settings[i] = max(power_state.power_settings[i], priv->power_state.power_settings[i]);
	}

	// Always send maximum validity (15 flags, max_settings_count settings) to
	// firmware. This ensures FW applies all bits of the aggregated power_flags,
	// regardless of what validity individual FDs specified.
	power_state.validity = TT_POWER_VALIDITY(15, max_settings_count);

	*out = power_state;
}

static bool power_state_is_idle(const struct tenstorrent_power_state *power_state)
{
	int i;

	if (power_state->power_flags != 0)
		return false;

	for (i = 0; i < ARRAY_SIZE(power_state->power_settings); i++)
		if (power_state->power_settings[i] != 0)
			return false;

	return true;
}

// Make the device's power state follow the fds' votes.  Call after any vote
// changes.  A vote for power is sent now and cancels any pending powerdown.
// An idle vote is not sent; it arms power_down_work, so a close followed by
// an open within the grace period never reaches firmware.
//
// This is the only place power_down_work is armed.  Every caller holds
// reset_rwsem (shared, or exclusive from the reset ioctl once the reset has
// finished), and arming happens only while !detached.  Both the reset ioctl
// and tenstorrent_pci_remove cancel the work with reset_rwsem held for write,
// before they touch the device, so neither can have an arm slip in behind its
// cancel, and after remove's cancel the work is never armed again.
static int tenstorrent_update_power_state_locked(struct tenstorrent_device *tt_dev)
{
	struct tenstorrent_power_state power_state;

	lockdep_assert_held(&tt_dev->reset_rwsem);
	lockdep_assert_held(&tt_dev->chardev_mutex);

	if (tt_dev->detached || tt_dev->needs_hw_init)
		return 0;

	if (!tt_dev->fw_ready)
		return -EIO;

	aggregate_power_state_locked(tt_dev, &power_state);

	if (power_state_is_idle(&power_state) && tt_dev->dev_class->defer_idle_powerdown
	    && idle_power_down_grace_ms > 0) {
		mod_delayed_work(system_wq, &tt_dev->power_down_work, msecs_to_jiffies(idle_power_down_grace_ms));
		return 0;
	}

	// Not _sync: the handler takes chardev_mutex.  If it is already running
	// it will see this vote once we drop the mutex and do nothing.
	cancel_delayed_work(&tt_dev->power_down_work);

	return tt_dev->dev_class->set_power_state(tt_dev, &power_state);
}

int tenstorrent_update_power_state(struct tenstorrent_device *tt_dev)
{
	int ret;

	mutex_lock(&tt_dev->chardev_mutex);
	ret = tenstorrent_update_power_state_locked(tt_dev);
	mutex_unlock(&tt_dev->chardev_mutex);

	return ret;
}

// Delayed work: power down once the vote has stayed idle for the grace
// period.  A vote for power cancels this, or, if it raced the cancel, has
// already been sent, so only send if the vote is still idle.  This cannot run
// on a detached device: see tenstorrent_update_power_state_locked.
void tenstorrent_power_down_work_func(struct work_struct *work)
{
	struct tenstorrent_device *tt_dev = container_of(to_delayed_work(work),
							 struct tenstorrent_device,
							 power_down_work);
	struct tenstorrent_power_state power_state;

	mutex_lock(&tt_dev->chardev_mutex);

	if (!tt_dev->needs_hw_init && tt_dev->fw_ready) {
		aggregate_power_state_locked(tt_dev, &power_state);
		if (power_state_is_idle(&power_state))
			tt_dev->dev_class->set_power_state(tt_dev, &power_state);
	}

	mutex_unlock(&tt_dev->chardev_mutex);
}

static long ioctl_set_power_state(struct chardev_private *priv, struct tenstorrent_power_state __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_power_state data = {0};
	int ret;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	if (data.argsz != sizeof(data))
		return -EINVAL;

	if (data.flags != 0 || data.reserved0 != 0)
		return -EINVAL;

	// validity encodes power_flags count in bits 0-3 (max 0xF=15) and
	// power_settings count in bits 4-7 (max 0xE=14), see ioctl.h for detail.
	if (data.validity > TT_POWER_VALIDITY(15, 14))
		return -EINVAL;

	dev_dbg(&tt_dev->pdev->dev, "Power state request: validity=0x%x flags=0x%x\n",
		data.validity, data.power_flags);

	mutex_lock(&tt_dev->chardev_mutex);
	priv->power_state = data;
	ret = tenstorrent_update_power_state_locked(tt_dev);
	mutex_unlock(&tt_dev->chardev_mutex);

	return ret;
}

static long ioctl_arc_msg(struct chardev_private *priv, struct tenstorrent_smc_msg __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_smc_msg data;
	long ret;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	if (data.argsz != sizeof(data))
		return -EINVAL;

	if (data.queue_index != 0 || data.reserved0 != 0)
		return -EINVAL;

	// Exactly one operation per call; ABANDON does not combine with POST/POLL.
	switch (data.flags) {
	case TENSTORRENT_SMC_MSG_POST:
	case TENSTORRENT_SMC_MSG_POLL:
	case TENSTORRENT_SMC_MSG_ABANDON:
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&tt_dev->arc_msg_mutex);

	switch (data.flags) {
	case TENSTORRENT_SMC_MSG_POST:
		if (priv->arc_msg.state != CHARDEV_MSG_IDLE) {
			ret = -EBUSY;
			break;
		}

		BUILD_BUG_ON(sizeof(priv->arc_msg.buf) != sizeof(data.message));
		memcpy(&priv->arc_msg.buf, data.message, sizeof(data.message));
		priv->arc_msg.state = CHARDEV_MSG_QUEUED;
		list_add_tail(&priv->arc_msg.queue_node, &tt_dev->arc_msg_queue);

		ret = arc_msg_pump(tt_dev);
		if (ret == -EOPNOTSUPP) {
			list_del_init(&priv->arc_msg.queue_node);
			priv->arc_msg.state = CHARDEV_MSG_IDLE;
			break;
		}
		ret = 0;
		break;

	case TENSTORRENT_SMC_MSG_POLL:
		if (priv->arc_msg.state == CHARDEV_MSG_IDLE) {
			ret = -ESRCH;
			break;
		}

		arc_msg_pump(tt_dev);

		if (priv->arc_msg.state != CHARDEV_MSG_COMPLETED) {
			ret = -EAGAIN;
			break;
		}

		priv->arc_msg.state = CHARDEV_MSG_IDLE;

		// The exchange failed; the message is consumed but there is no
		// response to copy out.
		if (priv->arc_msg.error != 0) {
			ret = priv->arc_msg.error;
			break;
		}

		memcpy(data.message, &priv->arc_msg.buf, sizeof(data.message));
		mutex_unlock(&tt_dev->arc_msg_mutex);

		if (copy_to_user(arg, &data, sizeof(data)) != 0)
			return -EFAULT;

		return 0;

	default: // TENSTORRENT_SMC_MSG_ABANDON
		arc_msg_abandon(priv);
		ret = 0;
		break;
	}

	mutex_unlock(&tt_dev->arc_msg_mutex);
	return ret;
}

// Append an event record, assigning its seq and host time, and wake poll()
// waiters.  Safe to call from any context, including hard IRQ.
void tenstorrent_push_event(struct tenstorrent_device *tt_dev, const struct tenstorrent_event *event)
{
	struct tenstorrent_event *slot;
	unsigned long flags;

	spin_lock_irqsave(&tt_dev->event_lock, flags);

	slot = &tt_dev->events[tt_dev->event_head % TT_EVENT_RING_SIZE];
	*slot = *event;
	slot->seq = tt_dev->event_head;
	slot->host_time_ns = ktime_get_ns();
	tt_dev->event_head++;

	spin_unlock_irqrestore(&tt_dev->event_lock, flags);

	wake_up_interruptible(&tt_dev->event_waitqueue);
}

// Append a record of one of the driver's own TENSTORRENT_EVENT_TYPE_*.
void tenstorrent_push_driver_event(struct tenstorrent_device *tt_dev, u16 type, u32 data0)
{
	struct tenstorrent_event event = { .type = type, .data = { data0 } };

	tenstorrent_push_event(tt_dev, &event);
}

static u64 oldest_event(const struct tenstorrent_device *tt_dev)
{
	if (tt_dev->event_head - tt_dev->event_tail > TT_EVENT_RING_SIZE)
		return tt_dev->event_head - TT_EVENT_RING_SIZE;
	return tt_dev->event_tail;
}

// Records are copied out in batches through this buffer, so that the
// spinlock is never held across copy_to_user.
#define READ_EVENTS_BATCH 8

static long ioctl_read_events(struct chardev_private *priv, struct tenstorrent_read_events __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_event batch[READ_EVENTS_BATCH];
	struct tenstorrent_event __user *out;
	struct tenstorrent_read_events data;
	bool from_oldest;
	u64 cursor;
	u64 end = 0;
	u64 lost = 0;
	u32 count = 0;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;

	if (data.argsz != sizeof(data))
		return -EINVAL;

	if (data.flags & ~TENSTORRENT_READ_EVENTS_FROM_OLDEST)
		return -EINVAL;

	if (data.reserved != 0)
		return -EINVAL;

	out = u64_to_user_ptr(data.events_ptr);
	from_oldest = data.flags & TENSTORRENT_READ_EVENTS_FROM_OLDEST;

	// event_mutex keeps other reads on this fd away from the cursor.  The
	// read works on a copy, which becomes the fd's cursor only once the
	// whole result has reached userspace: a call that fails leaves the
	// records unread and what was skipped unreported.
	mutex_lock(&priv->event_mutex);

	spin_lock_irq(&tt_dev->event_lock);
	cursor = priv->event_cursor;
	spin_unlock_irq(&tt_dev->event_lock);

	// capacity 0 only reports status, so even FROM_OLDEST changes nothing.
	while (count < data.capacity) {
		u64 oldest, start;
		u64 skipped = 0;
		u32 n;

		spin_lock_irq(&tt_dev->event_lock);

		// A call reads only the records that existed when it began, so
		// records that keep arriving can't keep it here.
		if (count == 0)
			end = tt_dev->event_head;

		// Where this batch starts.  The cursor moves there, and what was
		// skipped is counted, only if the batch reaches userspace.
		oldest = oldest_event(tt_dev);
		start = from_oldest ? oldest : cursor;
		if (start < oldest) {
			// Records were discarded after this call had copied some.
			// Stop here, so that what was lost always comes before
			// the first record of a call: the next one reports it.
			if (count != 0) {
				spin_unlock_irq(&tt_dev->event_lock);
				break;
			}

			skipped = oldest - start;
			start = oldest;
		}

		for (n = 0; n < READ_EVENTS_BATCH && count + n < data.capacity && start + n < end; n++)
			batch[n] = tt_dev->events[(start + n) % TT_EVENT_RING_SIZE];

		spin_unlock_irq(&tt_dev->event_lock);

		// If a copy fails, report the records that did get there, if any.
		if (n && copy_to_user(out + count, batch, n * sizeof(batch[0])) != 0) {
			if (count == 0) {
				mutex_unlock(&priv->event_mutex);
				return -EFAULT;
			}
			break;
		}

		from_oldest = false;
		cursor = start + n;
		lost += skipped;
		count += n;

		if (n == 0)
			break;
	}

	data.entry_size = sizeof(struct tenstorrent_event);
	data.count = count;
	data.lost = min_t(u64, lost, U32_MAX);
	data.status = tt_dev->events_fw_attached ? TENSTORRENT_READ_EVENTS_STATUS_FW_ATTACHED : 0;

	if (copy_to_user(arg, &data, sizeof(data)) != 0) {
		mutex_unlock(&priv->event_mutex);
		return -EFAULT;
	}

	spin_lock_irq(&tt_dev->event_lock);
	priv->event_cursor = cursor;
	spin_unlock_irq(&tt_dev->event_lock);

	mutex_unlock(&priv->event_mutex);

	return 0;
}

// Decide whether ioctl cmd may proceed on this fd.  Caller holds reset_rwsem
// (either mode).
long tt_cdev_ioctl_check(struct chardev_private *priv, unsigned int cmd)
{
	struct tenstorrent_device *tt_dev = priv->device;

	lockdep_assert_held(&tt_dev->reset_rwsem);

	// File descriptor from a removed/hotplugged device is permanently invalid.
	if (tt_dev->detached)
		return -ENODEV;

	// File descriptor opened before the reset is permanently invalid.
	if (atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen)
		return -ENODEV;

	// During reset window, only allow info queries and reset operations.
	if (tt_dev->needs_hw_init) {
		bool allowed = (cmd == TENSTORRENT_IOCTL_GET_DEVICE_INFO ||
				cmd == TENSTORRENT_IOCTL_GET_DRIVER_INFO ||
				cmd == TENSTORRENT_IOCTL_RESET_DEVICE);
		if (!allowed)
			return -ENODEV;
	}

	return 0;
}

static long tt_cdev_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct chardev_private *priv = f->private_data;
	struct tenstorrent_device *tt_dev = priv->device;
	long ret;
	bool is_reset_ioctl = (cmd == TENSTORRENT_IOCTL_RESET_DEVICE);

	if (is_reset_ioctl)
		down_write(&tt_dev->reset_rwsem);	// Exclusive
	else
		down_read(&tt_dev->reset_rwsem);	// Shared

	ret = tt_cdev_ioctl_check(priv, cmd);
	if (ret)
		goto out;

	switch (cmd) {
		case TENSTORRENT_IOCTL_GET_DEVICE_INFO:
			ret = ioctl_get_device_info(priv, (struct tenstorrent_get_device_info __user *)arg);
			break;

		case TENSTORRENT_IOCTL_GET_HARVESTING:
			ret = -EINVAL;
			break;

		case TENSTORRENT_IOCTL_QUERY_MAPPINGS:
			ret = ioctl_query_mappings(priv, (struct tenstorrent_query_mappings __user *)arg);
			break;

		case TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF:
			ret = ioctl_allocate_dma_buf(priv, (struct tenstorrent_allocate_dma_buf __user *)arg);
			break;

		case TENSTORRENT_IOCTL_FREE_DMA_BUF:
			ret = ioctl_free_dma_buf(priv, (struct tenstorrent_free_dma_buf __user *)arg);
			break;

		case TENSTORRENT_IOCTL_GET_DRIVER_INFO:
			ret = ioctl_get_driver_info(priv, (struct tenstorrent_get_driver_info __user *)arg);
			break;

		case TENSTORRENT_IOCTL_RESET_DEVICE:
			ret = ioctl_reset_device(priv, (struct tenstorrent_reset_device __user *)arg);
			break;

		case TENSTORRENT_IOCTL_PIN_PAGES:
			ret = ioctl_pin_pages(priv, (struct tenstorrent_pin_pages __user *)arg);
			break;

		case TENSTORRENT_IOCTL_LOCK_CTL:
			ret = ioctl_lock_ctl(priv, (struct tenstorrent_lock_ctl __user *)arg);
			break;

		case TENSTORRENT_IOCTL_MAP_PEER_BAR:
			ret = ioctl_map_peer_bar(priv, (struct tenstorrent_map_peer_bar __user *)arg);
			break;

		case TENSTORRENT_IOCTL_UNPIN_PAGES:
			ret = ioctl_unpin_pages(priv, (struct tenstorrent_unpin_pages __user *)arg);
			break;

		case TENSTORRENT_IOCTL_ALLOCATE_TLB:
			ret = ioctl_allocate_tlb(priv, (struct tenstorrent_allocate_tlb __user *)arg);
			break;

		case TENSTORRENT_IOCTL_FREE_TLB:
			ret = ioctl_free_tlb(priv, (struct tenstorrent_free_tlb __user *)arg);
			break;

		case TENSTORRENT_IOCTL_CONFIGURE_TLB:
			ret = ioctl_configure_tlb(priv, (struct tenstorrent_configure_tlb __user *)arg);
			break;

		case TENSTORRENT_IOCTL_SET_NOC_CLEANUP:
			ret = ioctl_set_noc_cleanup(priv, (struct tenstorrent_set_noc_cleanup __user *)arg);
			break;

		case TENSTORRENT_IOCTL_SET_NOC_CLEANUP2:
			ret = ioctl_set_noc_cleanup2(priv, (struct tenstorrent_set_noc_cleanup2 __user *)arg);
			break;

		case TENSTORRENT_IOCTL_SET_POWER_STATE:
			ret = ioctl_set_power_state(priv, (struct tenstorrent_power_state __user *)arg);
			break;

		case TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF:
			ret = ioctl_export_tlb_dmabuf(priv, (struct tenstorrent_export_tlb_dmabuf __user *)arg);
			break;

		case TENSTORRENT_IOCTL_SMC_MSG:
			ret = ioctl_arc_msg(priv, (struct tenstorrent_smc_msg __user *)arg);
			break;

		case TENSTORRENT_IOCTL_NOC_READ:
			ret = ioctl_noc_read(priv, (struct tenstorrent_noc_io __user *)arg);
			break;

		case TENSTORRENT_IOCTL_NOC_WRITE:
			ret = ioctl_noc_write(priv, (struct tenstorrent_noc_io __user *)arg);
			break;

		case TENSTORRENT_IOCTL_READ_EVENTS:
			ret = ioctl_read_events(priv, (struct tenstorrent_read_events __user *)arg);
			break;

		default:
			ret = -EINVAL;
			break;
	}

out:
	if (is_reset_ioctl)
		up_write(&tt_dev->reset_rwsem);
	else
		up_read(&tt_dev->reset_rwsem);

	return ret;
}

static int tt_cdev_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct chardev_private *priv = file->private_data;
	struct tenstorrent_device *tt_dev = priv->device;
	int ret;

	// Use trylock to avoid ABBA deadlock: mmap_lock is held by the kernel, and
	// tenstorrent_vma_zap() needs mmap_lock while holding reset_rwsem. If reset
	// is in progress, this fd will be stale after reset anyway.
	if (!down_read_trylock(&tt_dev->reset_rwsem))
		return -ENODEV;

	if (tt_dev->detached) {
		ret = -ENODEV;
		goto out;
	}

	// File descriptor opened before reset is permanently invalid.
	if (atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen) {
		ret = -ENODEV;
		goto out;
	}

	ret = tenstorrent_mmap(priv, vma);

out:
	up_read(&tt_dev->reset_rwsem);
	return ret;
}

// Reset and remove wake event_waitqueue after making the fd unusable, so a
// waiter re-evaluates and sees EPOLLHUP.
static __poll_t tt_cdev_poll(struct file *file, poll_table *wait)
{
	struct chardev_private *priv = file->private_data;
	struct tenstorrent_device *tt_dev = priv->device;
	unsigned long flags;
	bool stale, unread;

	poll_wait(file, &tt_dev->event_waitqueue, wait);

	// A reset moves the generation and this fd's copy of it together under
	// event_lock, so compare them under it.
	spin_lock_irqsave(&tt_dev->event_lock, flags);
	stale = atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen;
	unread = priv->event_cursor != tt_dev->event_head;
	spin_unlock_irqrestore(&tt_dev->event_lock, flags);

	if (READ_ONCE(tt_dev->detached) || stale)
		return EPOLLERR | EPOLLHUP;

	return unread ? EPOLLIN | EPOLLPRI : 0;
}

static struct tenstorrent_device *inode_to_tt_dev(struct inode *inode)
{
	return container_of(inode->i_cdev, struct tenstorrent_device, chardev);
}

// Arbitrate open vs existing fds.  This is an open()-time reader/writer lock:
// O_EXCL is the writer and plain opens are readers.  A writer waits for the
// device to be idle; a reader waits for any O_EXCL holder to go away.  In both
// cases O_NONBLOCK turns the wait into -EAGAIN.  While an O_EXCL fd is held it
// is the only fd on the list, so the holder's release is exactly the
// list_empty transition that wakes both kinds of waiter.
//
// The wait itself holds no locks.  Admission is then decided and committed in
// one step under reset_rwsem (shared) and chardev_mutex, so that an fd joins
// open_fds_list only on a device that has not been removed, carrying the reset
// generation that is current as it joins, and with its power vote applied
// before a reset can intervene.  A removed device fails the open with -ENODEV,
// including for opens that were already waiting.
static int admit_chardev_open(struct tenstorrent_device *tt_dev, struct chardev_private *priv, unsigned int f_flags)
{
	bool want_excl = f_flags & O_EXCL;
	bool nonblock = f_flags & O_NONBLOCK;
	bool power_aware = f_flags & O_APPEND;
	int ret;

	for (;;) {
		bool admissible;

		down_read(&tt_dev->reset_rwsem);
		mutex_lock(&tt_dev->chardev_mutex);

		if (tt_dev->detached) {
			ret = -ENODEV;
			break;
		}

		// Writer: no other fd may be open.  Reader: no O_EXCL fd may be held.
		if (want_excl)
			admissible = list_empty(&tt_dev->open_fds_list);
		else
			admissible = !tt_dev->chardev_excl_held;

		if (admissible) {
			if (want_excl)
				WRITE_ONCE(tt_dev->chardev_excl_held, true);

			priv->open_reset_gen = atomic_long_read(&tt_dev->reset_gen);
			list_add(&priv->open_fd, &tt_dev->open_fds_list);

			// poll() and READ_EVENTS report only records that arrive
			// after the open is admitted: not those of an exclusive
			// session it waited behind, nor of a device lifetime that
			// a reset ended meanwhile.
			spin_lock_irq(&tt_dev->event_lock);
			priv->event_cursor = tt_dev->event_head;
			spin_unlock_irq(&tt_dev->event_lock);

			// A power-aware fd votes nothing until it asks, so only a
			// legacy open changes the vote.  Skip a device whose
			// firmware isn't ready, so that opening it doesn't warn.
			// TODO: Replace the ad-hoc device validity checks with a
			// single predicate
			// (https://github.com/tenstorrent/tt-kmd/issues/280).
			if (!power_aware && tt_dev->fw_ready) {
				ret = tenstorrent_update_power_state_locked(tt_dev);
				if (ret < 0)
					dev_warn(&tt_dev->pdev->dev, "Failed to set initial power state: %d\n", ret);
			}

			ret = 0;
			break;
		}

		mutex_unlock(&tt_dev->chardev_mutex);
		up_read(&tt_dev->reset_rwsem);

		if (nonblock)
			return -EAGAIN;

		// Writers are registered exclusively so a release wakes one of them;
		// readers are not, so they all wake together when the holder releases.
		if (want_excl)
			ret = wait_event_interruptible_exclusive(tt_dev->chardev_excl_waitqueue,
								 list_empty(&tt_dev->open_fds_list) ||
								 READ_ONCE(tt_dev->detached));
		else
			ret = wait_event_interruptible(tt_dev->chardev_excl_waitqueue,
						       !READ_ONCE(tt_dev->chardev_excl_held) ||
						       READ_ONCE(tt_dev->detached));
		if (ret)
			return ret;
	}

	mutex_unlock(&tt_dev->chardev_mutex);
	up_read(&tt_dev->reset_rwsem);
	return ret;
}

static int tt_cdev_open(struct inode *inode, struct file *file)
{
	struct tenstorrent_device *tt_dev = inode_to_tt_dev(inode);
	struct chardev_private *private_data;
	bool power_aware = file->f_flags & O_APPEND;
	int ret;

	private_data = kzalloc(sizeof(*private_data), GFP_KERNEL);
	if (private_data == NULL)
		return -ENOMEM;

	mutex_init(&private_data->mutex);

	hash_init(private_data->dmabufs);
	INIT_LIST_HEAD(&private_data->pinnings);
	INIT_LIST_HEAD(&private_data->peer_mappings);
	INIT_LIST_HEAD(&private_data->vma_list);
	INIT_LIST_HEAD(&private_data->arc_msg.queue_node);
	mutex_init(&private_data->vma_lock);
	mutex_init(&private_data->tlb_mutex);

	// Safe even if remove ran to completion while this open was in flight:
	// the chardev.kobj reference our caller (chrdev_open) holds pins
	// dev.kobj, which owns tt_dev's memory.  This get is the fd's own
	// long-lived reference, dropped in tt_cdev_release.
	get_device(&tt_dev->dev);
	private_data->device = tt_dev;

	// admit_chardev_open() sets the event cursor.
	mutex_init(&private_data->event_mutex);

	private_data->pid = get_pid(task_pid(current->group_leader));
	get_task_comm(private_data->comm, current);

	// Legacy client: default to AICLK=Low, everything else enabled.
	// Else, client is expected to explicitly request power states via ioctl.
	// Initialize before admit_chardev_open() so this fd is fully initialized
	// before it becomes visible on open_fds_list.
	private_data->power_state.validity = TT_POWER_VALIDITY(15, 0);
	if (!power_aware)
		private_data->power_state.power_flags = TT_POWER_FLAG_ALL & ~TT_POWER_FLAG_MAX_AI_CLK;

	ret = admit_chardev_open(tt_dev, private_data, file->f_flags);
	if (ret) {
		put_pid(private_data->pid);
		kfree(private_data);
		put_device(&tt_dev->dev);
		return ret;
	}

	file->private_data = private_data;

	return 0;
}

// All-ones, or a failed read, means the device is unreachable.
static u32 noc_cleanup_read32(struct tenstorrent_device *tt_dev, const struct noc_cleanup_entry *e, u64 addr)
{
	u32 val;

	if (tt_dev->dev_class->noc_read(tt_dev, e->x, e->y, addr, &val, sizeof(val), e->noc) != 0)
		return U32_MAX;

	return val;
}

// Perform the fd's registered NOC writes, unless the device is gone, is
// mid-reset, or was reset since the fd was opened.  Then confirm each write
// landed: read back its address, or for a WAIT entry poll until the device
// acknowledges it or noc_cleanup_timeout_ms passes.  Stop reading at the first
// sign that the device is unreachable, since repeated reads of a hung NOC can
// destabilize the host.
static void tt_cdev_release_noc_cleanup(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;
	DECLARE_BITMAP(pending, TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES);
	unsigned int timeout_ms = READ_ONCE(noc_cleanup_timeout_ms);
	struct noc_cleanup_entry *e;
	unsigned long deadline;
	unsigned int i;
	u32 val;

	if (tt_dev->detached || tt_dev->needs_hw_init ||
	    atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen)
		return;

	bitmap_zero(pending, TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES);
	deadline = jiffies + msecs_to_jiffies(timeout_ms);

	for (i = 0; i < TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES; i++) {
		e = &priv->noc_cleanup[i];
		if (e->enabled)
			tt_dev->dev_class->noc_write32(tt_dev, e->x, e->y, e->addr, e->data, e->noc);
	}

	for (i = 0; i < TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES; i++) {
		e = &priv->noc_cleanup[i];
		if (!e->enabled)
			continue;

		// Reading back all-ones is expected if all-ones was written.
		if (e->wait)
			__set_bit(i, pending);
		else if (noc_cleanup_read32(tt_dev, e, e->addr) == U32_MAX && e->data != U32_MAX)
			goto unreachable;
	}

	for (;;) {
		for_each_set_bit(i, pending, TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES) {
			e = &priv->noc_cleanup[i];
			val = noc_cleanup_read32(tt_dev, e, e->wait_addr);
			if (val == U32_MAX)
				goto unreachable;
			if (val == e->wait_value)
				__clear_bit(i, pending);
		}

		if (bitmap_empty(pending, TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES))
			return;

		if (time_after(jiffies, deadline))
			break;

		usleep_range(100, 200);
	}

	dev_warn(&tt_dev->pdev->dev,
		 "NOC cleanup of pid %d (%s) not acknowledged in %u ms (entries %*pbl); "
		 "releasing its DMA memory anyway\n",
		 pid_nr(priv->pid), priv->comm, timeout_ms,
		 TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES, pending);
	return;

unreachable:
	dev_warn(&tt_dev->pdev->dev,
		 "NOC cleanup of pid %d (%s): read for entry %u returned all-ones; "
		 "releasing its DMA memory without waiting\n",
		 pid_nr(priv->pid), priv->comm, i);
}

static void tt_cdev_release_resource_locks(struct chardev_private *priv)
{
	unsigned int bitpos;
	for (bitpos = 0; bitpos < TENSTORRENT_RESOURCE_LOCK_COUNT; ++bitpos) {
		if (test_and_clear_bit(bitpos, priv->resource_lock))
			clear_bit(bitpos, priv->device->resource_lock);
	}
	wake_up_interruptible(&priv->device->resource_lock_waitqueue);
}

static void tt_cdev_release_tlbs(struct chardev_private *priv)
{
	unsigned int bitpos;

	mutex_lock(&priv->tlb_mutex);
	for_each_set_bit(bitpos, priv->tlbs, TENSTORRENT_MAX_INBOUND_TLBS) {
		tenstorrent_device_free_tlb(priv->device, bitpos);
		clear_bit(bitpos, priv->tlbs);
	}
	mutex_unlock(&priv->tlb_mutex);
}

static void tt_cdev_release_power(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;

	lockdep_assert_held(&tt_dev->chardev_mutex);

	if (!power_policy)
		return;

	// An fd that voted nothing leaves the vote as it was.
	if (!fd_has_power_contribution(priv))
		return;

	tenstorrent_update_power_state_locked(tt_dev);
}

static int tt_cdev_release(struct inode *inode, struct file *file)
{
	struct chardev_private *priv = file->private_data;
	struct tenstorrent_device *tt_dev = priv->device;

	// Hold reset_rwsem (shared) across the body so the reset ioctl (which holds
	// it exclusive) cannot interleave with the device-touching cleanup.
	down_read(&tt_dev->reset_rwsem);

	tt_cdev_release_noc_cleanup(priv);
	tenstorrent_memory_cleanup(priv);
	tt_cdev_release_resource_locks(priv);
	tt_cdev_release_tlbs(priv);

	mutex_lock(&tt_dev->arc_msg_mutex);
	arc_msg_abandon(priv);
	mutex_unlock(&tt_dev->arc_msg_mutex);

	mutex_lock(&tt_dev->chardev_mutex);

	list_del(&priv->open_fd);

	// Must follow the list_del: release_power reads open_fds_list.
	tt_cdev_release_power(priv);

	if (list_empty(&tt_dev->open_fds_list)) {
		WRITE_ONCE(tt_dev->chardev_excl_held, false);
		wake_up_interruptible(&tt_dev->chardev_excl_waitqueue);
	}

	mutex_unlock(&tt_dev->chardev_mutex);

	up_read(&tt_dev->reset_rwsem);

	put_device(&tt_dev->dev);
	put_pid(priv->pid);
	kfree(file->private_data);
	file->private_data = NULL;

	return 0;
}

struct chardev_private *get_tenstorrent_priv(struct file *f)
{
	if (f->f_op != &chardev_fops)
		return NULL;

	return f->private_data;
}
