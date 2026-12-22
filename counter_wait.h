// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#ifndef TTDRIVER_COUNTER_WAIT_H_INCLUDED
#define TTDRIVER_COUNTER_WAIT_H_INCLUDED

#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

struct chardev_private;
struct io_uring_cmd;
struct tenstorrent_device;
struct tenstorrent_wait_counter;

// The device's pending TENSTORRENT_URING_CMD_WAIT_COUNTER commands.
struct counter_waits {
	spinlock_t lock;		// Taken from the interrupt handler
	struct list_head pending;	// struct counter_wait.node
	unsigned int npending;
	bool timeout_armed;		// timeout_work is queued for next_deadline
	unsigned long next_deadline;	// jiffies
	struct delayed_work timeout_work;
};

void tenstorrent_counter_wait_init(struct tenstorrent_device *tt_dev);
int tenstorrent_counter_wait_submit(struct chardev_private *priv, struct io_uring_cmd *cmd,
				    const struct tenstorrent_wait_counter *args);
void tenstorrent_counter_wait_interrupt(struct tenstorrent_device *tt_dev);
void tenstorrent_counter_wait_fail_all(struct tenstorrent_device *tt_dev);

#endif
