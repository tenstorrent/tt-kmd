// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#include "smcmsg.h"

#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/pci.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "chardev_private.h"
#include "device.h"
#include "ioctl.h"
#include "memory.h"

#define SMCMSG_LOG2N			6	// 64 slots; firmware may accept fewer
#define SMCMSG_MAX_SLOTS		(1u << SMCMSG_LOG2N)
#define SMCMSG_KERNEL_RESERVED		4	// slots user space can never take
#define SMCMSG_FD_CREDITS		16	// messages one fd may have outstanding
#define SMCMSG_SETUP_TIMEOUT_MS		500
#define SMCMSG_TEARDOWN_TIMEOUT_MS	200
#define SMCMSG_DRAIN_TIMEOUT_MS		1000
#define SMCMSG_RING_TIMEOUT_MS		100	// waiting for room in the doorbell FIFO
#define SMCMSG_LOST_POLL_MS		10	// how often to look for late completions
#define SMCMSG_WAIT_SLACK_MS		1000	// kernel callers' backstop beyond the deadline
#define SMCMSG_RETRY_MS			10

enum smcmsg_slot_state {
	SLOT_FREE,
	SLOT_RESERVED,	// claimed by a submitter that hasn't rung the doorbell yet
	SLOT_INFLIGHT,	// rung, firmware owes a completion
	SLOT_LOST,	// completed to its owner with -ETIMEDOUT; waits for firmware's late completion
};

struct smcmsg_waiter {
	struct completion done;
	int error;
	struct smcmsg_result *res;
};

struct smcmsg_ucpl {
	struct list_head node;
	struct tenstorrent_smc_completion c;
};

struct smcmsg_slot {
	enum smcmsg_slot_state state;
	u16 seq;		// generation, so a tag is never reused soon
	u32 tag;
	u16 opcode;
	u32 pool_gen;		// pool->gen when reserved
	unsigned long deadline;
	// The owner, at most one of these.  Neither: the owner went away, and the
	// completion is dropped when it arrives.
	struct smcmsg_waiter *waiter;
	struct smcmsg_client *client;
	struct smcmsg_ucpl *ucpl;	// the client's completion record, preallocated
	struct dmabuf *bulk;		// holds a reference while the device may use it
};

struct smcmsg_pool {
	struct tenstorrent_device *tt_dev;

	// Control block and slots, shared with the device.
	void *cpu;
	dma_addr_t iova;
	size_t size;

	// Serializes pool setup and teardown with each other and with doorbells,
	// so a frame is never written while the pool is being reset under it.
	struct mutex cfg_mutex;

	spinlock_t lock;	// guards what follows, and every client's completions
	bool active;		// firmware accepted the pool
	bool accepting;		// new messages may be submitted
	u32 gen;		// bumped whenever the pool is reset; cancels reservations
	u32 num_slots;
	u32 max_bulk;
	u32 fw_epoch;
	u32 teardown_seq;
	u32 next_slot;
	u32 free_slots;
	u32 inflight;		// slots INFLIGHT
	struct smcmsg_slot slots[SMCMSG_MAX_SLOTS];
	struct list_head deferred_free;	// orphaned buffers to free once the device can't reach them

	wait_queue_head_t idle_wq;	// inflight dropped
	struct delayed_work scan_work;
	struct delayed_work recover_work;

	// Statistics.
	u64 stat_submitted;
	u64 stat_completed;
	u64 stat_timeouts;
	u64 stat_timeouts_unacked;	// firmware never wrote received
	u64 stat_late;
	u64 stat_failed;		// completed by reset, restart or removal
};

static struct smc_msg_frame *slot_frame(struct smcmsg_pool *pool, u32 slot)
{
	return pool->cpu + SMC_MSG_SLOT_OFFSET(slot);
}

static struct smc_msg_ctrl *pool_ctrl(struct smcmsg_pool *pool)
{
	return pool->cpu;
}

static const char *opcode_name(u16 opcode)
{
	const struct smc_msg_opcode_info *info = smc_msg_opcode_lookup(opcode);

	return info ? info->name : "?";
}

static void free_dmabuf(struct smcmsg_pool *pool, struct dmabuf *buf)
{
	dma_free_coherent(&pool->tt_dev->pdev->dev, buf->size, buf->ptr, buf->phys);
	kfree(buf);
}

// Drop a slot's hold on its bulk buffer.  An orphan (its fd closed) that no
// slot uses any more goes on @to_free.  Caller holds the lock.
static void slot_put_bulk(struct smcmsg_slot *slot, struct list_head *to_free)
{
	struct dmabuf *buf = slot->bulk;

	if (!buf)
		return;

	slot->bulk = NULL;
	if (--buf->smc_refs == 0 && buf->smc_orphaned)
		list_add_tail(&buf->smc_free_node, to_free);
}

// Complete a slot's message to its owner.  Caller holds the lock.
static void slot_deliver(struct smcmsg_pool *pool, struct smcmsg_slot *slot, int error,
			 const struct smc_msg_frame_cpl *cpl)
{
	if (slot->waiter) {
		struct smcmsg_waiter *w = slot->waiter;

		w->error = error;
		if (!error && w->res) {
			w->res->status = cpl->status;
			w->res->rsp_len = min_t(u16, cpl->rsp_len, SMC_MSG_RSP_MAX);
			w->res->bulk_actual = cpl->bulk_actual;
			w->res->fw_elapsed_us = cpl->fw_elapsed_us;
			memcpy(w->res->rsp, cpl->rsp, w->res->rsp_len);
		}
		slot->waiter = NULL;
		complete(&w->done);
	}

	if (slot->client) {
		struct smcmsg_ucpl *u = slot->ucpl;

		u->c.error = error;
		if (!error) {
			u->c.status = cpl->status;
			u->c.rsp_len = min_t(u16, cpl->rsp_len, SMC_MSG_RSP_MAX);
			u->c.bulk_actual = cpl->bulk_actual;
			u->c.fw_elapsed_us = cpl->fw_elapsed_us;
			memcpy(u->c.rsp, cpl->rsp, u->c.rsp_len);
		}
		list_add_tail(&u->node, &slot->client->completions);
		slot->client->inflight--;
		slot->client = NULL;
		slot->ucpl = NULL;
		wake_up_interruptible(&pool->tt_dev->event_waitqueue);
	}

	kfree(slot->ucpl);	// owner went away
	slot->ucpl = NULL;
}

static void slot_free(struct smcmsg_pool *pool, struct smcmsg_slot *slot, struct list_head *to_free)
{
	if (slot->state == SLOT_INFLIGHT)
		pool->inflight--;
	slot->state = SLOT_FREE;
	pool->free_slots++;
	slot_put_bulk(slot, to_free);
}

static void free_list(struct smcmsg_pool *pool, struct list_head *to_free)
{
	struct dmabuf *buf, *tmp;

	list_for_each_entry_safe(buf, tmp, to_free, smc_free_node) {
		list_del(&buf->smc_free_node);
		free_dmabuf(pool, buf);
	}
}

// Fail every message with @error and mark the pool down.  The device may still
// touch orphaned bulk buffers, so they go to deferred_free.  Reservations are
// left to their submitters, which see the generation change.  Caller holds
// cfg_mutex.
static void fail_all(struct smcmsg_pool *pool, int error)
{
	unsigned long flags;
	LIST_HEAD(to_free);
	u32 i;

	spin_lock_irqsave(&pool->lock, flags);

	pool->active = false;
	pool->accepting = false;
	pool->gen++;

	for (i = 0; i < SMCMSG_MAX_SLOTS; i++) {
		struct smcmsg_slot *slot = &pool->slots[i];

		if (slot->state == SLOT_INFLIGHT) {
			slot_deliver(pool, slot, error, NULL);
			pool->stat_failed++;
		}
		if (slot->state == SLOT_INFLIGHT || slot->state == SLOT_LOST)
			slot_free(pool, slot, &to_free);
	}

	list_splice_tail_init(&to_free, &pool->deferred_free);
	spin_unlock_irqrestore(&pool->lock, flags);

	wake_up_all(&pool->idle_wq);
}

// The device can no longer reach the orphans waiting on deferred_free.
static void free_deferred(struct smcmsg_pool *pool)
{
	unsigned long flags;
	LIST_HEAD(to_free);

	spin_lock_irqsave(&pool->lock, flags);
	list_splice_init(&pool->deferred_free, &to_free);
	spin_unlock_irqrestore(&pool->lock, flags);

	free_list(pool, &to_free);
}

static int ring(struct smcmsg_pool *pool, bool admin, u64 word)
{
	struct tenstorrent_device *tt_dev = pool->tt_dev;
	unsigned long deadline = jiffies + msecs_to_jiffies(SMCMSG_RING_TIMEOUT_MS);
	int r;

	lockdep_assert_held(&pool->cfg_mutex);

	if (!tt_dev->dev_class->smcmsg_ring)
		return -ENODEV;

	for (;;) {
		r = tt_dev->dev_class->smcmsg_ring(tt_dev, admin, word);
		if (r != -EAGAIN)
			return r;
		if (time_after(jiffies, deadline))
			return -EBUSY;
		usleep_range(50, 100);
	}
}

static void scan_arm(struct smcmsg_pool *pool, unsigned long delay)
{
	queue_delayed_work(system_wq, &pool->scan_work, delay);
}

// Look for completions and expired deadlines.  Runs from the MSI, and on a
// timer while anything is outstanding, which covers lost or disabled MSIs.
static void smcmsg_scan(struct work_struct *work)
{
	struct smcmsg_pool *pool = container_of(to_delayed_work(work), struct smcmsg_pool, scan_work);
	struct device *dev = &pool->tt_dev->pdev->dev;
	bool any_inflight = false, any_lost = false, timed_out = false;
	unsigned long flags;
	LIST_HEAD(to_free);
	u32 i;

	spin_lock_irqsave(&pool->lock, flags);

	if (!pool->cpu) {	// freed at removal
		spin_unlock_irqrestore(&pool->lock, flags);
		return;
	}

	for (i = 0; i < pool->num_slots; i++) {
		struct smcmsg_slot *slot = &pool->slots[i];
		struct smc_msg_frame *f = slot_frame(pool, i);

		if (slot->state != SLOT_INFLIGHT && slot->state != SLOT_LOST)
			continue;

		if (READ_ONCE(f->cpl.completed) == slot->tag) {
			// Firmware wrote completed last: read the response only after it.
			dma_rmb();

			if (slot->state == SLOT_INFLIGHT) {
				slot_deliver(pool, slot, 0, &f->cpl);
				pool->stat_completed++;
			} else {
				pool->stat_late++;
			}

			slot_free(pool, slot, &to_free);
			continue;
		}

		if (slot->state == SLOT_INFLIGHT && time_after(jiffies, slot->deadline)) {
			bool acked = READ_ONCE(f->cpl.received) == SMC_MSG_RECEIVED_MAGIC;

			dev_warn_ratelimited(dev, "SMC message %s (tag %#x) timed out: firmware %s\n",
					     opcode_name(slot->opcode), slot->tag,
					     acked ? "is still handling it" : "never took the doorbell");

			slot_deliver(pool, slot, -ETIMEDOUT, NULL);
			slot->state = SLOT_LOST;
			pool->inflight--;
			pool->stat_timeouts++;
			if (!acked)
				pool->stat_timeouts_unacked++;
			timed_out = true;
		}

		if (slot->state == SLOT_INFLIGHT)
			any_inflight = true;
		else
			any_lost = true;
	}

	spin_unlock_irqrestore(&pool->lock, flags);

	free_list(pool, &to_free);
	wake_up_all(&pool->idle_wq);

	// A timeout may mean firmware restarted; check off this path.
	if (timed_out)
		mod_delayed_work(system_wq, &pool->recover_work, 0);

	if (any_inflight)
		scan_arm(pool, 1);
	else if (any_lost)
		scan_arm(pool, msecs_to_jiffies(SMCMSG_LOST_POLL_MS));
}

void smcmsg_interrupt(struct tenstorrent_device *tt_dev)
{
	struct smcmsg_pool *pool = tt_dev->smcmsg;

	if (pool && READ_ONCE(pool->active))
		mod_delayed_work(system_wq, &pool->scan_work, 0);
}

struct smcmsg_submission {
	u16 opcode;
	u8 target;
	u16 flags;
	const void *args;
	u16 arg_len;
	u64 bulk_iova;
	u32 bulk_len;
	bool kernel;
	struct smcmsg_waiter *waiter;
	struct smcmsg_client *client;
	struct smcmsg_ucpl *ucpl;
	struct dmabuf *bulk;
	u32 slot;		// OUT
};

// Queue a message.  On success its owner (waiter or client) will be completed
// exactly once; on failure it never is, and the caller keeps sub->ucpl.
static int smcmsg_submit(struct smcmsg_pool *pool, struct smcmsg_submission *sub)
{
	const struct smc_msg_opcode_info *info = smc_msg_opcode_lookup(sub->opcode);
	struct smcmsg_slot *slot = NULL;
	struct smc_msg_frame *f;
	unsigned long flags;
	LIST_HEAD(to_free);
	u32 i, gen;
	int r;

	if (!info)
		return -EOPNOTSUPP;

	spin_lock_irqsave(&pool->lock, flags);

	if (!pool->accepting) {
		r = -ENODEV;
		goto out_unlock;
	}

	// Keep slots back for the kernel, and stop one fd from taking the rest.
	if ((!sub->kernel && pool->free_slots <= SMCMSG_KERNEL_RESERVED) ||
	    (sub->client && sub->client->inflight >= SMCMSG_FD_CREDITS)) {
		r = -EAGAIN;
		goto out_unlock;
	}

	for (i = 0; i < pool->num_slots; i++) {
		u32 n = (pool->next_slot + i) % pool->num_slots;

		if (pool->slots[n].state == SLOT_FREE) {
			slot = &pool->slots[n];
			sub->slot = n;
			break;
		}
	}

	if (!slot) {
		r = sub->kernel ? -EBUSY : -EAGAIN;
		goto out_unlock;
	}

	pool->next_slot = (sub->slot + 1) % pool->num_slots;
	pool->free_slots--;
	if (++slot->seq == 0)	// tag 0 would match a zeroed completed word
		slot->seq = 1;
	slot->tag = SMC_MSG_TAG(slot->seq, sub->slot);
	slot->opcode = sub->opcode;
	slot->state = SLOT_RESERVED;
	slot->pool_gen = gen = pool->gen;
	if (sub->client)
		sub->client->inflight++;

	spin_unlock_irqrestore(&pool->lock, flags);

	mutex_lock(&pool->cfg_mutex);

	// A setup or teardown may have reset the pool since we reserved.
	spin_lock_irqsave(&pool->lock, flags);
	if (pool->gen != gen || !pool->accepting) {
		r = -ENODEV;
		goto out_unreserve;
	}
	spin_unlock_irqrestore(&pool->lock, flags);

	f = slot_frame(pool, sub->slot);
	memset(f, 0, sizeof(*f));
	f->req.tag = slot->tag;
	f->req.opcode = sub->opcode;
	f->req.target = sub->target;
	f->req.flags = sub->flags;
	f->req.arg_len = sub->arg_len;
	f->req.bulk_iova = sub->bulk_iova;
	f->req.bulk_len = sub->bulk_len;
	memcpy(f->req.args, sub->args, sub->arg_len);

	spin_lock_irqsave(&pool->lock, flags);
	slot->state = SLOT_INFLIGHT;
	slot->deadline = jiffies + msecs_to_jiffies(info->timeout_ms);
	slot->waiter = sub->waiter;
	slot->client = sub->client;
	slot->ucpl = sub->ucpl;
	slot->bulk = sub->bulk;
	if (slot->bulk)
		slot->bulk->smc_refs++;
	pool->inflight++;
	pool->stat_submitted++;
	spin_unlock_irqrestore(&pool->lock, flags);

	// The frame must be in memory before the doorbell reaches the device.
	wmb();

	r = ring(pool, false, SMC_MSG_DB_SUBMIT(slot->tag));
	if (r) {
		// Nothing was rung, so firmware will never see this slot.  If the
		// scan already timed it out, its owner has had its completion.
		spin_lock_irqsave(&pool->lock, flags);
		if (slot->state == SLOT_INFLIGHT) {
			slot->waiter = NULL;
			slot->client = NULL;
			slot->ucpl = NULL;
			if (sub->client)
				sub->client->inflight--;
			pool->stat_submitted--;
		} else {
			r = 0;
		}
		slot_free(pool, slot, &to_free);
		spin_unlock_irqrestore(&pool->lock, flags);
		mutex_unlock(&pool->cfg_mutex);
		free_list(pool, &to_free);
		return r;
	}

	mutex_unlock(&pool->cfg_mutex);

	scan_arm(pool, 1);
	return 0;

out_unreserve:
	// fail_all leaves reservations alone; pool_setup didn't count this one.
	slot->state = SLOT_FREE;
	if (sub->slot < pool->num_slots)
		pool->free_slots++;
	if (sub->client)
		sub->client->inflight--;
	spin_unlock_irqrestore(&pool->lock, flags);
	mutex_unlock(&pool->cfg_mutex);
	return r;

out_unlock:
	spin_unlock_irqrestore(&pool->lock, flags);
	return r;
}

int smcmsg_call(struct tenstorrent_device *tt_dev, u16 opcode, const void *args, u16 arg_len,
		struct smcmsg_result *res)
{
	const struct smc_msg_opcode_info *info = smc_msg_opcode_lookup(opcode);
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	struct smcmsg_waiter w = { .res = res };
	struct smcmsg_submission sub = {
		.opcode = opcode,
		.args = args,
		.arg_len = arg_len,
		.kernel = true,
		.waiter = &w,
	};
	unsigned long flags;
	int r;

	if (!pool)
		return -ENODEV;
	if (!info || arg_len > SMC_MSG_ARGS_MAX)
		return -EINVAL;

	init_completion(&w.done);

	r = smcmsg_submit(pool, &sub);
	if (r)
		return r;

	// The scan completes us at the deadline.  If it somehow doesn't, give up
	// a little later; the slot stays LOST until firmware answers.
	if (!wait_for_completion_timeout(&w.done, msecs_to_jiffies(info->timeout_ms + SMCMSG_WAIT_SLACK_MS))) {
		spin_lock_irqsave(&pool->lock, flags);
		if (pool->slots[sub.slot].waiter == &w) {
			pool->slots[sub.slot].waiter = NULL;
			pool->slots[sub.slot].state = SLOT_LOST;
			pool->inflight--;
			pool->stat_timeouts++;
			w.error = -ETIMEDOUT;
		}
		spin_unlock_irqrestore(&pool->lock, flags);
	}

	return w.error;
}

// Set the pool up with firmware.  Caller holds cfg_mutex.
static int pool_setup(struct smcmsg_pool *pool)
{
	struct device *dev = &pool->tt_dev->pdev->dev;
	struct smc_msg_ctrl *ctrl = pool_ctrl(pool);
	unsigned long deadline;
	unsigned long flags;
	u32 num_slots, version, max_bulk, epoch;
	int r;

	fail_all(pool, -EIO);

	memset(pool->cpu, 0, pool->size);
	wmb();

	r = ring(pool, true, SMC_MSG_DB_POOL_SETUP(pool->iova, SMCMSG_LOG2N));
	if (r)
		return r;

	// Firmware writes magic last.
	deadline = jiffies + msecs_to_jiffies(SMCMSG_SETUP_TIMEOUT_MS);
	while (READ_ONCE(ctrl->magic) != SMC_MSG_CTRL_MAGIC) {
		if (time_after(jiffies, deadline)) {
			dev_err(dev, "Firmware did not set up the SMC message pool\n");
			return -ETIMEDOUT;
		}
		usleep_range(100, 200);
	}
	dma_rmb();

	version = READ_ONCE(ctrl->version);
	num_slots = READ_ONCE(ctrl->num_slots);
	max_bulk = READ_ONCE(ctrl->max_bulk);
	epoch = READ_ONCE(ctrl->fw_epoch);

	if ((version >> 16) != SMC_MSG_PROTO_VERSION_MAJOR || num_slots == 0 ||
	    num_slots > SMCMSG_MAX_SLOTS || !is_power_of_2(num_slots)) {
		dev_err(dev, "Unsupported SMC message pool: version %#x, %u slots\n", version, num_slots);
		return -EPROTO;
	}

	spin_lock_irqsave(&pool->lock, flags);
	pool->num_slots = num_slots;
	pool->max_bulk = max_bulk;
	pool->fw_epoch = epoch;
	pool->free_slots = 0;
	for (u32 i = 0; i < num_slots; i++)
		if (pool->slots[i].state == SLOT_FREE)
			pool->free_slots++;
	pool->next_slot = 0;
	pool->active = true;
	pool->accepting = true;
	spin_unlock_irqrestore(&pool->lock, flags);

	// Firmware dropped whatever the old pool had running, so the orphans
	// are no longer reachable.
	free_deferred(pool);

	return 0;
}

void smcmsg_start(struct tenstorrent_device *tt_dev)
{
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	struct smc_msg_PING_args ping = { .value = 0x1234 };
	struct smcmsg_result res;
	int r;

	if (!pool)
		return;

	mutex_lock(&pool->cfg_mutex);
	r = pool_setup(pool);
	mutex_unlock(&pool->cfg_mutex);

	if (r == -ENODEV)
		return;	// firmware has no mailbox
	if (r) {
		dev_err(&tt_dev->pdev->dev, "SMC messaging unavailable: %d\n", r);
		return;
	}

	r = smcmsg_call(tt_dev, SMC_MSG_OP_PING, &ping, sizeof(ping), &res);
	if (r || res.status != SMC_MSG_STATUS_OK) {
		dev_err(&tt_dev->pdev->dev, "SMC messaging PING failed: %d, status %u\n", r, r ? 0 : res.status);
		return;
	}

	dev_info(&tt_dev->pdev->dev, "SMC messaging ready: %u slots, firmware epoch %#x, PING in %u us\n",
		 pool->num_slots, pool->fw_epoch, res.fw_elapsed_us);
}

void smcmsg_stop(struct tenstorrent_device *tt_dev, bool drain, int error)
{
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	struct smc_msg_ctrl *ctrl;
	unsigned long deadline;
	unsigned long flags;
	bool acked = false;
	u32 seq;

	if (!pool)
		return;

	cancel_delayed_work_sync(&pool->recover_work);

	mutex_lock(&pool->cfg_mutex);

	if (!pool->active) {
		mutex_unlock(&pool->cfg_mutex);
		return;
	}

	spin_lock_irqsave(&pool->lock, flags);
	pool->accepting = false;
	spin_unlock_irqrestore(&pool->lock, flags);

	if (drain && !wait_event_timeout(pool->idle_wq, READ_ONCE(pool->inflight) == 0,
					 msecs_to_jiffies(SMCMSG_DRAIN_TIMEOUT_MS)))
		dev_warn(&tt_dev->pdev->dev, "%u SMC messages still in flight at teardown\n",
			 READ_ONCE(pool->inflight));

	ctrl = pool_ctrl(pool);
	seq = ++pool->teardown_seq;
	if (ring(pool, true, SMC_MSG_DB_POOL_TEARDOWN(seq)) == 0) {
		deadline = jiffies + msecs_to_jiffies(SMCMSG_TEARDOWN_TIMEOUT_MS);
		while (!(acked = READ_ONCE(ctrl->teardown_ack) == seq) && !time_after(jiffies, deadline))
			usleep_range(100, 200);
	}

	fail_all(pool, error);

	// Once firmware acknowledges, it no longer touches host memory.
	if (acked)
		free_deferred(pool);
	else
		dev_warn(&tt_dev->pdev->dev, "Firmware did not acknowledge SMC message pool teardown\n");

	mutex_unlock(&pool->cfg_mutex);

	cancel_delayed_work_sync(&pool->scan_work);
}

// After a timeout: if firmware restarted behind our back, its new instance
// knows nothing of the pool.  Fail what was in flight and set up again.
static void smcmsg_recover(struct work_struct *work)
{
	struct smcmsg_pool *pool = container_of(to_delayed_work(work), struct smcmsg_pool, recover_work);
	struct tenstorrent_device *tt_dev = pool->tt_dev;
	u32 epoch;
	int r;

	// Reset and remove hold reset_rwsem for write while they cancel this.
	if (!down_read_trylock(&tt_dev->reset_rwsem)) {
		mod_delayed_work(system_wq, &pool->recover_work, msecs_to_jiffies(SMCMSG_RETRY_MS));
		return;
	}

	if (tt_dev->detached || tt_dev->needs_hw_init || !tt_dev->fw_ready || !READ_ONCE(pool->active) ||
	    !tt_dev->dev_class->smcmsg_fw_epoch)
		goto out;

	mutex_lock(&pool->cfg_mutex);	// the hook may move to a new mailbox
	r = tt_dev->dev_class->smcmsg_fw_epoch(tt_dev, &epoch);
	mutex_unlock(&pool->cfg_mutex);
	if (r == 0 && epoch == READ_ONCE(pool->fw_epoch))
		goto out;

	if (r)
		dev_warn(&tt_dev->pdev->dev, "SMC mailbox is gone; firmware restarted?\n");
	else
		dev_warn(&tt_dev->pdev->dev, "Firmware restarted (epoch %#x, was %#x); setting up SMC messaging again\n",
			 epoch, READ_ONCE(pool->fw_epoch));

	smcmsg_start(tt_dev);

out:
	up_read(&tt_dev->reset_rwsem);
}

int smcmsg_init(struct tenstorrent_device *tt_dev)
{
	struct smcmsg_pool *pool;

	if (!tt_dev->dev_class->smcmsg_ring || !tt_dev->dma_capable)
		return 0;

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return -ENOMEM;

	pool->tt_dev = tt_dev;
	pool->size = SMC_MSG_POOL_SIZE(SMCMSG_MAX_SLOTS);
	// dma_alloc_coherent aligns to the allocation's page order, which covers
	// the 4 KiB the doorbell needs.
	pool->cpu = dma_alloc_coherent(&tt_dev->pdev->dev, pool->size, &pool->iova, GFP_KERNEL);
	if (!pool->cpu) {
		kfree(pool);
		return -ENOMEM;
	}
	WARN_ON(!IS_ALIGNED(pool->iova, SMC_MSG_POOL_ALIGN));

	mutex_init(&pool->cfg_mutex);
	spin_lock_init(&pool->lock);
	INIT_LIST_HEAD(&pool->deferred_free);
	init_waitqueue_head(&pool->idle_wq);
	INIT_DELAYED_WORK(&pool->scan_work, smcmsg_scan);
	INIT_DELAYED_WORK(&pool->recover_work, smcmsg_recover);

	tt_dev->smcmsg = pool;
	return 0;
}

void smcmsg_free_dma(struct tenstorrent_device *tt_dev)
{
	struct smcmsg_pool *pool = tt_dev->smcmsg;

	if (!pool)
		return;

	cancel_delayed_work_sync(&pool->recover_work);
	cancel_delayed_work_sync(&pool->scan_work);

	mutex_lock(&pool->cfg_mutex);
	fail_all(pool, -ENODEV);
	mutex_unlock(&pool->cfg_mutex);

	free_deferred(pool);

	if (pool->cpu) {
		dma_free_coherent(&tt_dev->pdev->dev, pool->size, pool->cpu, pool->iova);
		pool->cpu = NULL;
	}
}

void smcmsg_release(struct tenstorrent_device *tt_dev)
{
	kfree(tt_dev->smcmsg);
	tt_dev->smcmsg = NULL;
}

void smcmsg_client_init(struct smcmsg_client *client)
{
	INIT_LIST_HEAD(&client->completions);
	client->inflight = 0;
}

// Drop the fd's completions, delivered or not.  Its messages still in flight
// complete to nobody.  Runs before the fd's DMA buffers are released, so that
// smcmsg_dmabuf_orphan sees every reference.
void smcmsg_client_release(struct chardev_private *priv)
{
	struct smcmsg_pool *pool = priv->device->smcmsg;
	struct smcmsg_client *client = &priv->smc;
	struct smcmsg_ucpl *u, *tmp;
	unsigned long flags;
	LIST_HEAD(done);
	u32 i;

	if (!pool)
		return;

	spin_lock_irqsave(&pool->lock, flags);

	for (i = 0; i < SMCMSG_MAX_SLOTS; i++) {
		struct smcmsg_slot *slot = &pool->slots[i];

		if (slot->client == client) {
			slot->client = NULL;
			list_add_tail(&slot->ucpl->node, &done);
			slot->ucpl = NULL;
		}
	}

	list_splice_tail_init(&client->completions, &done);
	client->inflight = 0;

	spin_unlock_irqrestore(&pool->lock, flags);

	list_for_each_entry_safe(u, tmp, &done, node)
		kfree(u);
}

bool smcmsg_dmabuf_orphan(struct tenstorrent_device *tt_dev, struct dmabuf *buf)
{
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	unsigned long flags;
	bool held;

	if (!pool)
		return false;

	spin_lock_irqsave(&pool->lock, flags);
	held = buf->smc_refs > 0;
	if (held)
		buf->smc_orphaned = true;
	spin_unlock_irqrestore(&pool->lock, flags);

	return held;
}

static bool client_stale(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;

	return READ_ONCE(tt_dev->detached) || atomic_long_read(&tt_dev->reset_gen) != priv->open_reset_gen;
}

bool smcmsg_client_readable(struct chardev_private *priv)
{
	struct smcmsg_pool *pool = priv->device->smcmsg;
	unsigned long flags;
	bool readable;

	if (!pool)
		return false;

	spin_lock_irqsave(&pool->lock, flags);
	readable = !list_empty(&priv->smc.completions);
	spin_unlock_irqrestore(&pool->lock, flags);

	return readable;
}

ssize_t smcmsg_read(struct chardev_private *priv, char __user *buf, size_t count, bool nonblock)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	const size_t rec = sizeof(struct tenstorrent_smc_completion);
	unsigned long flags;
	size_t copied = 0;
	int r;

	if (count < rec)
		return -EINVAL;
	if (!pool)
		return -ENODEV;

	for (;;) {
		if (smcmsg_client_readable(priv))
			break;
		if (client_stale(priv))
			return -ENODEV;
		if (nonblock)
			return -EAGAIN;

		r = wait_event_interruptible(tt_dev->event_waitqueue,
					     smcmsg_client_readable(priv) || client_stale(priv));
		if (r)
			return r;
	}

	while (count - copied >= rec) {
		struct smcmsg_ucpl *u;

		spin_lock_irqsave(&pool->lock, flags);
		u = list_first_entry_or_null(&priv->smc.completions, struct smcmsg_ucpl, node);
		if (u)
			list_del(&u->node);
		spin_unlock_irqrestore(&pool->lock, flags);

		if (!u)
			break;

		if (copy_to_user(buf + copied, &u->c, rec)) {
			spin_lock_irqsave(&pool->lock, flags);
			list_add(&u->node, &priv->smc.completions);
			spin_unlock_irqrestore(&pool->lock, flags);
			return copied ? copied : -EFAULT;
		}

		kfree(u);
		copied += rec;
	}

	return copied;
}

long smcmsg_ioctl_submit(struct chardev_private *priv, struct tenstorrent_smc_submit __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	const struct smc_msg_opcode_info *info;
	struct tenstorrent_smc_submit in;
	struct smcmsg_submission sub = { 0 };
	struct dmabuf *bulk = NULL;
	u32 argsz;
	long r;

	if (get_user(argsz, &arg->argsz))
		return -EFAULT;
	if (argsz < sizeof(in))
		return -EINVAL;
	if (copy_from_user(&in, arg, sizeof(in)))
		return -EFAULT;

	if (in.flags & ~TENSTORRENT_SMC_SUBMIT_NO_MSI || in.reserved0 || in.arg_len > SMC_MSG_ARGS_MAX)
		return -EINVAL;

	info = smc_msg_opcode_lookup(in.opcode);
	if (!info)
		return -EOPNOTSUPP;
	if (info->attrs & SMC_MSG_OPF_KERNEL_ONLY)
		return -EPERM;
	if ((info->attrs & SMC_MSG_OPF_CAP_ADMIN) && !capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!pool || !READ_ONCE(pool->active))
		return -ENODEV;

	sub.opcode = in.opcode;
	sub.target = in.target;
	sub.args = in.args;
	sub.arg_len = in.arg_len;
	sub.client = &priv->smc;
	if (in.flags & TENSTORRENT_SMC_SUBMIT_NO_MSI)
		sub.flags |= SMC_MSG_FLAG_NO_MSI;

	switch (in.bulk_dir) {
	case TENSTORRENT_SMC_BULK_NONE:
		if (in.bulk_buf_index || in.bulk_len || in.bulk_offset ||
		    (info->attrs & (SMC_MSG_OPF_BULK_IN | SMC_MSG_OPF_BULK_OUT)))
			return -EINVAL;
		break;
	case TENSTORRENT_SMC_BULK_IN:
		if (!(info->attrs & SMC_MSG_OPF_BULK_IN))
			return -EINVAL;
		sub.flags |= SMC_MSG_FLAG_BULK_IN;
		break;
	case TENSTORRENT_SMC_BULK_OUT:
		if (!(info->attrs & SMC_MSG_OPF_BULK_OUT))
			return -EINVAL;
		sub.flags |= SMC_MSG_FLAG_BULK_OUT;
		break;
	default:
		return -EINVAL;
	}

	if (in.bulk_dir != TENSTORRENT_SMC_BULK_NONE) {
		bulk = tenstorrent_lookup_dmabuf(priv, in.bulk_buf_index);
		if (!bulk || in.bulk_len == 0 || !IS_ALIGNED(in.bulk_len, 4) || !IS_ALIGNED(in.bulk_offset, 4) ||
		    in.bulk_len > READ_ONCE(pool->max_bulk) || in.bulk_offset > bulk->size ||
		    in.bulk_len > bulk->size - in.bulk_offset)
			return -EINVAL;

		sub.bulk = bulk;
		sub.bulk_iova = bulk->phys + in.bulk_offset;
		sub.bulk_len = in.bulk_len;
	}

	sub.ucpl = kzalloc(sizeof(*sub.ucpl), GFP_KERNEL);
	if (!sub.ucpl)
		return -ENOMEM;
	sub.ucpl->c.cookie = in.cookie;
	sub.ucpl->c.opcode = in.opcode;

	r = smcmsg_submit(pool, &sub);
	if (r)
		kfree(sub.ucpl);

	return r;
}

static int smcmsg_stats_show(struct seq_file *s, void *unused)
{
	struct tenstorrent_device *tt_dev = s->private;
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	static const char *const states = "-RIL";
	char map[SMCMSG_MAX_SLOTS + 1];
	struct smc_msg_ctrl ctrl = { 0 };
	unsigned long flags;
	u32 i;

	if (!pool)
		return 0;

	spin_lock_irqsave(&pool->lock, flags);
	for (i = 0; i < pool->num_slots; i++)
		map[i] = states[pool->slots[i].state];
	map[i] = '\0';
	if (pool->cpu)
		memcpy(&ctrl, pool_ctrl(pool), sizeof(ctrl));

	seq_printf(s, "active: %d\naccepting: %d\nslots: %u\nfree: %u\ninflight: %u\nmax_bulk: %u\n"
		   "fw_epoch: %#x\nslot_map: %s\n",
		   pool->active, pool->accepting, pool->num_slots, pool->free_slots, pool->inflight,
		   pool->max_bulk, pool->fw_epoch, map);
	seq_printf(s, "submitted: %llu\ncompleted: %llu\ntimeouts: %llu\ntimeouts_unacked: %llu\nlate: %llu\nfailed: %llu\n",
		   pool->stat_submitted, pool->stat_completed, pool->stat_timeouts, pool->stat_timeouts_unacked,
		   pool->stat_late, pool->stat_failed);
	spin_unlock_irqrestore(&pool->lock, flags);

	seq_printf(s, "fw_pool_gen: %u\nfw_teardown_ack: %u\n"
		   "fw_err_bad_doorbell: %u\nfw_err_bad_slot: %u\nfw_err_bad_tag: %u\nfw_err_not_ready: %u\n"
		   "fw_err_overflow: %u\nfw_err_host_io: %u\nfw_err_bad_args: %u\nfw_err_bad_bulk: %u\nfw_err_busy: %u\n",
		   ctrl.pool_gen, ctrl.teardown_ack, ctrl.err_bad_doorbell, ctrl.err_bad_slot, ctrl.err_bad_tag,
		   ctrl.err_not_ready, ctrl.err_overflow, ctrl.err_host_io, ctrl.err_bad_args, ctrl.err_bad_bulk,
		   ctrl.err_busy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(smcmsg_stats);

// Test hook: write "bad_tag", "bad_slot" or "bad_doorbell" to ring a doorbell
// firmware must drop and count, or "ping" to send a PING from the kernel.
static ssize_t smcmsg_inject_write(struct file *file, const char __user *ubuf, size_t len, loff_t *ppos)
{
	struct tenstorrent_device *tt_dev = file->private_data;
	struct smcmsg_pool *pool = tt_dev->smcmsg;
	char cmd[16] = { 0 };
	u64 word;
	int r;

	if (!pool)
		return -ENODEV;
	if (copy_from_user(cmd, ubuf, min(len, sizeof(cmd) - 1)))
		return -EFAULT;
	strim(cmd);

	down_read(&tt_dev->reset_rwsem);
	if (tt_dev->detached || !READ_ONCE(pool->active)) {
		r = -ENODEV;
		goto out;
	}

	if (!strcmp(cmd, "ping")) {
		struct smc_msg_PING_args args = { .value = 41 };
		struct smcmsg_result res;
		struct smc_msg_PING_rsp rsp;

		r = smcmsg_call(tt_dev, SMC_MSG_OP_PING, &args, sizeof(args), &res);
		if (!r) {
			memcpy(&rsp, res.rsp, sizeof(rsp));
			r = (res.status == SMC_MSG_STATUS_OK && rsp.value == 42) ? 0 : -EPROTO;
		}
		goto out;
	}

	if (!strcmp(cmd, "bad_tag"))	// the frame in slot 0 never carries sequence 0
		word = SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(0, 0));
	else if (!strcmp(cmd, "bad_slot"))
		word = SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(1, READ_ONCE(pool->num_slots)));
	else if (!strcmp(cmd, "bad_doorbell"))
		word = 0x7Full << SMC_MSG_DB_OP_SHIFT;
	else {
		r = -EINVAL;
		goto out;
	}

	mutex_lock(&pool->cfg_mutex);
	r = ring(pool, false, word);
	mutex_unlock(&pool->cfg_mutex);

out:
	up_read(&tt_dev->reset_rwsem);
	return r ? r : len;
}

static const struct file_operations smcmsg_inject_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = smcmsg_inject_write,
};

void smcmsg_debugfs_init(struct tenstorrent_device *tt_dev)
{
	if (!tt_dev->smcmsg)
		return;

	debugfs_create_file("smcmsg", 0444, tt_dev->debugfs_root, tt_dev, &smcmsg_stats_fops);
	debugfs_create_file("smcmsg_inject", 0200, tt_dev->debugfs_root, tt_dev, &smcmsg_inject_fops);
}
