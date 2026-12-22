// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// TENSTORRENT_URING_CMD_WAIT_COUNTER: an io_uring command that completes once
// a 32-bit counter in one of the fd's DMA buffers reaches a target.
//
// The driver doesn't know what advances the counter, only that an MSI should
// follow, so this serves any device and touches no hardware. Pending commands
// sit on one list per device. The submission, every interrupt and the timeout
// work each compare the counters with their targets under the list's lock;
// since nothing counts interrupts, merged or unrelated MSIs do no harm.

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

#include "chardev_private.h"
#include "counter_wait.h"
#include "device.h"
#include "memory.h"
#include "uring_compat.h"

#if TT_HAVE_URING_CMD

struct counter_wait {
	struct list_head node;		// In counter_waits.pending
	struct io_uring_cmd *cmd;
	// In a DMA buffer of the submitting fd. io_uring holds the fd until the
	// CQE, and removal fails every command before it frees the fds' buffers,
	// so the buffer outlives the command's place on the list.
	const __le32 *counter;
	u32 target;
	unsigned long deadline;		// jiffies
	int result;			// CQE res, set when the command leaves the list
};

static void counter_wait_timeout_work(struct work_struct *work);

void tenstorrent_counter_wait_init(struct tenstorrent_device *tt_dev)
{
	struct counter_waits *cw = &tt_dev->counter_waits;

	spin_lock_init(&cw->lock);
	INIT_LIST_HEAD(&cw->pending);
	INIT_DELAYED_WORK(&cw->timeout_work, counter_wait_timeout_work);
}

// In the interrupt handler this runs after the MSI that follows the device's
// write. On PCIe the MSI can't overtake that write, so the value read is at
// least as new.
static bool counter_reached(const struct counter_wait *w)
{
	return (s32)(le32_to_cpu(READ_ONCE(*w->counter)) - w->target) >= 0;
}

static void counter_wait_complete_cmd(struct io_uring_cmd *cmd, unsigned int issue_flags)
{
	struct counter_wait *w = *(struct counter_wait **)cmd->pdu;
	int result = w->result;

	kfree(w);
	tt_uring_cmd_done(cmd, result, issue_flags);
}

TT_URING_CMD_TASK_WORK(counter_wait_task_work, counter_wait_complete_cmd)

// Take a command off the list and post its CQE from task context, as
// io_uring_cmd_done() can't be called from an interrupt.
static void counter_wait_end_locked(struct counter_waits *cw, struct counter_wait *w, int result)
{
	lockdep_assert_held(&cw->lock);

	list_del(&w->node);
	cw->npending--;
	w->result = result;
	io_uring_cmd_complete_in_task(w->cmd, counter_wait_task_work);
}

// Make sure the timeout work runs by deadline.
static void counter_wait_arm_timeout_locked(struct counter_waits *cw, unsigned long deadline)
{
	unsigned long now = jiffies;

	lockdep_assert_held(&cw->lock);

	if (cw->timeout_armed && !time_before(deadline, cw->next_deadline))
		return;

	cw->timeout_armed = true;
	cw->next_deadline = deadline;
	mod_delayed_work(system_wq, &cw->timeout_work, time_after(deadline, now) ? deadline - now : 0);
}

// Ends the commands whose time is up, and those whose counter moved without
// an MSI, or with one that was lost. Interrupts don't rearm the work, so it
// may run with nothing due.
static void counter_wait_timeout_work(struct work_struct *work)
{
	struct counter_waits *cw = container_of(to_delayed_work(work), struct counter_waits, timeout_work);
	struct counter_wait *w, *tmp;
	unsigned long now = jiffies;

	spin_lock_irq(&cw->lock);

	cw->timeout_armed = false;

	list_for_each_entry_safe(w, tmp, &cw->pending, node) {
		if (counter_reached(w))
			counter_wait_end_locked(cw, w, 0);
		else if (!time_before(now, w->deadline))
			counter_wait_end_locked(cw, w, -ETIMEDOUT);
		else
			counter_wait_arm_timeout_locked(cw, w->deadline);
	}

	spin_unlock_irq(&cw->lock);
}

// Queue a command. Called with reset_rwsem held shared on a current fd.
// Returns 0 if the counter has already reached the target, -EIOCBQUEUED once
// the command is queued, or an errno for its CQE.
int tenstorrent_counter_wait_submit(struct chardev_private *priv, struct io_uring_cmd *cmd,
				    const struct tenstorrent_wait_counter *args)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct counter_waits *cw = &tt_dev->counter_waits;
	struct counter_wait *w;
	unsigned long flags;
	void *counter;

	BUILD_BUG_ON(sizeof(w) > sizeof(cmd->pdu));

	if (args->flags != 0 || args->reserved != 0)
		return -EINVAL;

	if (args->offset % sizeof(u32) != 0)
		return -EINVAL;

	if (args->timeout_ms == 0 || args->timeout_ms > TENSTORRENT_WAIT_COUNTER_MAX_TIMEOUT_MS)
		return -EINVAL;

	// Only an interrupt ends a command before its timeout.
	if (!tt_dev->interrupt_enabled)
		return -EOPNOTSUPP;

	mutex_lock(&priv->mutex);
	counter = tenstorrent_dma_buf_kaddr(priv, args->buf_index, args->offset, sizeof(u32));
	mutex_unlock(&priv->mutex);

	if (!counter)
		return -EINVAL;

	// Charged to the submitter, as user space decides how many there are.
	w = kmalloc(sizeof(*w), GFP_KERNEL_ACCOUNT);
	if (!w)
		return -ENOMEM;

	w->cmd = cmd;
	w->counter = counter;
	w->target = args->target;
	w->deadline = jiffies + msecs_to_jiffies(args->timeout_ms);
	*(struct counter_wait **)cmd->pdu = w;

	spin_lock_irqsave(&cw->lock, flags);

	// Checked under the lock the interrupt handler takes: a counter that
	// moves after this comes with an MSI whose handler finds the command on
	// the list.
	if (counter_reached(w)) {
		spin_unlock_irqrestore(&cw->lock, flags);
		kfree(w);
		return 0;
	}

	if (cw->npending >= TENSTORRENT_WAIT_COUNTER_MAX_PENDING) {
		spin_unlock_irqrestore(&cw->lock, flags);
		kfree(w);
		return -EBUSY;
	}

	list_add_tail(&w->node, &cw->pending);
	cw->npending++;
	counter_wait_arm_timeout_locked(cw, w->deadline);

	spin_unlock_irqrestore(&cw->lock, flags);

	return -EIOCBQUEUED;
}

// From the IRQ handler, for every vector: the MSI may come on any of them.
void tenstorrent_counter_wait_interrupt(struct tenstorrent_device *tt_dev)
{
	struct counter_waits *cw = &tt_dev->counter_waits;
	struct counter_wait *w, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&cw->lock, flags);

	list_for_each_entry_safe(w, tmp, &cw->pending, node) {
		if (counter_reached(w))
			counter_wait_end_locked(cw, w, 0);
	}

	spin_unlock_irqrestore(&cw->lock, flags);
}

// Fail every pending command with -ENODEV. Called with reset_rwsem held for
// write, before a reset, suspend or removal; removal frees the buffers the
// counters live in right after.
void tenstorrent_counter_wait_fail_all(struct tenstorrent_device *tt_dev)
{
	struct counter_waits *cw = &tt_dev->counter_waits;
	struct counter_wait *w, *tmp;

	spin_lock_irq(&cw->lock);

	list_for_each_entry_safe(w, tmp, &cw->pending, node)
		counter_wait_end_locked(cw, w, -ENODEV);
	cw->timeout_armed = false;

	spin_unlock_irq(&cw->lock);

	cancel_delayed_work_sync(&cw->timeout_work);
}

#else // !TT_HAVE_URING_CMD

void tenstorrent_counter_wait_init(struct tenstorrent_device *tt_dev)
{
}

int tenstorrent_counter_wait_submit(struct chardev_private *priv, struct io_uring_cmd *cmd,
				    const struct tenstorrent_wait_counter *args)
{
	return -EOPNOTSUPP;
}

void tenstorrent_counter_wait_interrupt(struct tenstorrent_device *tt_dev)
{
}

void tenstorrent_counter_wait_fail_all(struct tenstorrent_device *tt_dev)
{
}

#endif // TT_HAVE_URING_CMD
