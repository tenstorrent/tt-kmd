// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Asynchronous SMC messaging (the Grendel protocol, prototyped on Blackhole).
//
// The driver owns a pool of 256-byte message slots in host memory.  A message
// is written into a free slot and announced with a doorbell word; firmware
// writes the response back into the same slot, with completed == tag last,
// and raises an MSI.  Messages complete in any order.  Each has a deadline
// from the opcode table: a message that misses it completes with -ETIMEDOUT
// and its slot stays LOST until firmware's late completion arrives.
//
// The wire format and opcode table are in smc_msg_proto.h, shared verbatim
// with firmware.  The device class supplies the doorbell (smcmsg_ring) and
// calls smcmsg_start once firmware is up, smcmsg_stop before it goes away.

#ifndef TTDRIVER_SMCMSG_H_INCLUDED
#define TTDRIVER_SMCMSG_H_INCLUDED

#include <linux/list.h>
#include <linux/poll.h>
#include <linux/types.h>

#include "smc_msg_proto.h"

struct tenstorrent_device;
struct chardev_private;
struct dmabuf;
struct tenstorrent_smc_submit;

// Per-fd state, embedded in struct chardev_private.  Guarded by the pool lock.
struct smcmsg_client {
	struct list_head completions;	// struct smcmsg_ucpl, oldest first
	unsigned int inflight;		// messages submitted and not yet completed
};

// A firmware response, for kernel callers.
struct smcmsg_result {
	u32 status;
	u16 rsp_len;
	u32 bulk_actual;
	u32 fw_elapsed_us;
	u8 rsp[SMC_MSG_RSP_MAX];
};

// Device lifetime.  init allocates (at init_device); start sets the pool up
// with firmware (init_hardware, after reset and resume) and does nothing if
// firmware has no mailbox; stop tears it down and fails what is left with
// @error, first waiting up to a second for in-flight messages if @drain;
// free_dma releases the device-visible memory once the device can no longer
// reach it; release frees the rest when the device structure goes.
int smcmsg_init(struct tenstorrent_device *tt_dev);
void smcmsg_start(struct tenstorrent_device *tt_dev);
void smcmsg_stop(struct tenstorrent_device *tt_dev, bool drain, int error);
void smcmsg_free_dma(struct tenstorrent_device *tt_dev);
void smcmsg_release(struct tenstorrent_device *tt_dev);

// Called from the device's MSI handler.
void smcmsg_interrupt(struct tenstorrent_device *tt_dev);

void smcmsg_debugfs_init(struct tenstorrent_device *tt_dev);

// Send a message and wait for its response.  Returns 0 when firmware answered
// (its status is in res->status), -ETIMEDOUT, -EIO if firmware restarted,
// -ENODEV if the pool is not set up, -EBUSY if no slot is free.  May sleep.
int smcmsg_call(struct tenstorrent_device *tt_dev, u16 opcode, const void *args, u16 arg_len,
		struct smcmsg_result *res);

// Per-fd entry points.
void smcmsg_client_init(struct smcmsg_client *client);
void smcmsg_client_release(struct chardev_private *priv);
bool smcmsg_client_readable(struct chardev_private *priv);
long smcmsg_ioctl_submit(struct chardev_private *priv, struct tenstorrent_smc_submit __user *arg);
ssize_t smcmsg_read(struct chardev_private *priv, char __user *buf, size_t count, bool nonblock);

// Called for each of a closing fd's DMA buffers.  Returns true if messages in
// flight still use it: the caller must then leave it allocated, and smcmsg
// frees it once the device is done with it.
bool smcmsg_dmabuf_orphan(struct tenstorrent_device *tt_dev, struct dmabuf *buf);

#endif
