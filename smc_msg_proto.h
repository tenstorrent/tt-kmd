/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SMC messaging wire protocol: the doorbell words, the 256-byte slot frame, the pool control
 * block, status codes and the opcode table.
 *
 * This header is the single definition of the protocol. Firmware, the KMD and host tools build
 * from it, so it must stay free of Zephyr and kernel dependencies: it uses only fixed-width
 * integer types and plain C, and compiles as C11 or C++. The KMD carries a verbatim copy.
 *
 * Designed for Grendel, prototyped on Blackhole. See "[DRAFT] SMC Messaging" (syseng wiki).
 */

#ifndef TENSTORRENT_SMC_MSG_PROTO_H_
#define TENSTORRENT_SMC_MSG_PROTO_H_

#if defined(__KERNEL__)
#include <linux/types.h>
#else
#include <stdint.h>
#endif

#if defined(__cplusplus)
#define SMC_MSG_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define SMC_MSG_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* Protocol version reported in the control block: major in [31:16], minor in [15:0]. */
#define SMC_MSG_PROTO_VERSION_MAJOR 0
#define SMC_MSG_PROTO_VERSION_MINOR 1
#define SMC_MSG_PROTO_VERSION                                                                      \
	(((uint32_t)SMC_MSG_PROTO_VERSION_MAJOR << 16) | SMC_MSG_PROTO_VERSION_MINOR)

/*
 * Doorbell: one 64-bit word per operation, written to the host mailbox.
 *
 *   SUBMIT         [63:56] op 0x01  [55:48] reserved  [47:16] tag  [15:0] slot
 *   POOL_SETUP     [63:56] op 0x10  [55:4] pool IOVA[63:12]  [3:0] log2(N)
 *   POOL_TEARDOWN  [63:56] op 0x11  [55:32] reserved  [31:0] teardown sequence number
 *
 * Op 0x00 is ignored, so a stray zero does nothing. SUBMIT goes on the message channel;
 * POOL_SETUP and POOL_TEARDOWN go on the admin channel, which firmware serves first.
 */
#define SMC_MSG_DB_OP_SHIFT         56
#define SMC_MSG_DB_OP_NONE          0x00
#define SMC_MSG_DB_OP_SUBMIT        0x01
#define SMC_MSG_DB_OP_POOL_SETUP    0x10
#define SMC_MSG_DB_OP_POOL_TEARDOWN 0x11

#define SMC_MSG_DB_OP(word) ((uint8_t)((word) >> SMC_MSG_DB_OP_SHIFT))

#define SMC_MSG_DB_SUBMIT(tag)                                                                     \
	(((uint64_t)SMC_MSG_DB_OP_SUBMIT << SMC_MSG_DB_OP_SHIFT) |                                 \
	 ((uint64_t)(uint32_t)(tag) << 16) | ((uint64_t)(tag) & 0xFFFF))
#define SMC_MSG_DB_SUBMIT_TAG(word)      ((uint32_t)((word) >> 16))
#define SMC_MSG_DB_SUBMIT_SLOT(word)     ((uint16_t)((word) & 0xFFFF))
#define SMC_MSG_DB_SUBMIT_RESERVED(word) ((uint8_t)((word) >> 48))

#define SMC_MSG_DB_POOL_SETUP(iova, log2n)                                                         \
	(((uint64_t)SMC_MSG_DB_OP_POOL_SETUP << SMC_MSG_DB_OP_SHIFT) |                             \
	 ((((uint64_t)(iova) >> 12) & 0xFFFFFFFFFFFFFull) << 4) | ((uint64_t)(log2n) & 0xF))
#define SMC_MSG_DB_POOL_SETUP_IOVA(word)  ((((uint64_t)(word) >> 4) & 0xFFFFFFFFFFFFFull) << 12)
#define SMC_MSG_DB_POOL_SETUP_LOG2N(word) ((uint8_t)((word) & 0xF))

#define SMC_MSG_DB_POOL_TEARDOWN(seq)                                                              \
	(((uint64_t)SMC_MSG_DB_OP_POOL_TEARDOWN << SMC_MSG_DB_OP_SHIFT) | (uint32_t)(seq))
#define SMC_MSG_DB_POOL_TEARDOWN_SEQ(word) ((uint32_t)(word))

/*
 * Pool: a control block followed by N slots, in host memory the KMD allocates. N is a power of
 * two. The pool is 4 KiB aligned because POOL_SETUP carries only IOVA[63:12].
 */
#define SMC_MSG_CTRL_SIZE         256
#define SMC_MSG_SLOT_SIZE         256
#define SMC_MSG_POOL_ALIGN        4096
#define SMC_MSG_LOG2N_MAX         15
#define SMC_MSG_ARGS_MAX          96
#define SMC_MSG_RSP_MAX           96
#define SMC_MSG_POOL_SIZE(n)      (SMC_MSG_CTRL_SIZE + (uint64_t)(n) * SMC_MSG_SLOT_SIZE)
#define SMC_MSG_SLOT_OFFSET(slot) (SMC_MSG_CTRL_SIZE + (uint64_t)(slot) * SMC_MSG_SLOT_SIZE)

/* Tag: sequence number in [31:16], slot in [15:0]. The same tag is in the doorbell and frame. */
#define SMC_MSG_TAG(seq, slot) (((uint32_t)(uint16_t)(seq) << 16) | (uint16_t)(slot))
#define SMC_MSG_TAG_SEQ(tag)   ((uint16_t)((tag) >> 16))
#define SMC_MSG_TAG_SLOT(tag)  ((uint16_t)(tag))

/* Firmware writes this to received as soon as it accepts the doorbell. */
#define SMC_MSG_RECEIVED_MAGIC 0x00C0FFEEu

/* Frame flags */
#define SMC_MSG_FLAG_NO_MSI   (1u << 0) /* Don't raise an MSI on completion; the host polls. */
#define SMC_MSG_FLAG_BULK_IN  (1u << 1) /* Bulk data moves device -> host. */
#define SMC_MSG_FLAG_BULK_OUT (1u << 2) /* Bulk data moves host -> device. */
#define SMC_MSG_FLAGS_VALID   (SMC_MSG_FLAG_NO_MSI | SMC_MSG_FLAG_BULK_IN | SMC_MSG_FLAG_BULK_OUT)

/* Header and arguments: bytes 0x00-0x7F, written by the KMD. */
struct smc_msg_frame_req {
	uint32_t tag;                   /* 0x00 */
	uint16_t opcode;                /* 0x04 */
	uint8_t target;                 /* 0x06: 0 is Keraunos (the host-facing SMC) */
	uint8_t reserved0;              /* 0x07 */
	uint16_t flags;                 /* 0x08: SMC_MSG_FLAG_* */
	uint16_t arg_len;               /* 0x0A: bytes used in args */
	uint8_t reserved1[4];           /* 0x0C */
	uint64_t bulk_iova;             /* 0x10: filled in by the KMD, never by user space */
	uint32_t bulk_len;              /* 0x18 */
	uint8_t reserved2[4];           /* 0x1C */
	uint8_t args[SMC_MSG_ARGS_MAX]; /* 0x20 */
};

/* Completion and response: bytes 0x80-0xFF, written by firmware, completed last. */
struct smc_msg_frame_cpl {
	uint32_t received;      /* 0x80: SMC_MSG_RECEIVED_MAGIC once the doorbell is accepted */
	uint32_t completed;     /* 0x84: equals tag when the response is complete */
	uint32_t status;        /* 0x88: enum smc_msg_status, or an opcode-specific code */
	uint16_t rsp_len;       /* 0x8C: bytes used in rsp */
	uint8_t reserved0[2];   /* 0x8E */
	uint32_t bulk_actual;   /* 0x90: bulk bytes actually moved */
	uint32_t fw_elapsed_us; /* 0x94: from dispatch to completion */
	uint8_t reserved1[8];   /* 0x98 */
	uint8_t rsp[SMC_MSG_RSP_MAX]; /* 0xA0 */
};

struct smc_msg_frame {
	struct smc_msg_frame_req req;
	struct smc_msg_frame_cpl cpl;
};

SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_frame_req) == 0x80, "request half is 128 bytes");
SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_frame_cpl) == 0x80, "completion half is 128 bytes");
SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_frame) == SMC_MSG_SLOT_SIZE, "frame fills a slot");

/* Offsets within a slot, for code that writes fields one at a time. */
#define SMC_MSG_FRAME_RECEIVED_OFFSET  0x80
#define SMC_MSG_FRAME_COMPLETED_OFFSET 0x84
#define SMC_MSG_FRAME_STATUS_OFFSET    0x88

/*
 * Control block: the first 256 bytes of the pool, written by firmware. The KMD zeroes it before
 * POOL_SETUP; firmware fills it in and writes magic last, so magic == SMC_MSG_CTRL_MAGIC means
 * the pool is set up. Firmware later bumps the error counters, and writes teardown_ack last
 * when it acknowledges POOL_TEARDOWN.
 */
#define SMC_MSG_CTRL_MAGIC 0x50434D53u /* "SMCP" */

struct smc_msg_ctrl {
	uint32_t magic;          /* 0x00 */
	uint32_t version;        /* 0x04: SMC_MSG_PROTO_VERSION */
	uint32_t num_slots;      /* 0x08: N accepted; a power of two no larger than requested */
	uint32_t max_bulk;       /* 0x0C: largest bulk_len firmware accepts */
	uint32_t chiplets_ready; /* 0x10: bit n set if target n is present and ready */
	uint32_t fw_epoch;       /* 0x14: changes on every firmware boot */
	uint32_t pool_gen;       /* 0x18: counts POOL_SETUPs since firmware booted */
	uint32_t teardown_ack;   /* 0x1C: sequence number of the last POOL_TEARDOWN acknowledged */
	/* Error counters. Doorbells counted here were dropped without writing to their slot. */
	uint32_t err_bad_doorbell; /* 0x20: unknown op or non-zero reserved bits */
	uint32_t err_bad_slot;     /* 0x24: slot >= N, or doorbell slot != tag slot */
	uint32_t err_bad_tag;      /* 0x28: frame tag != doorbell tag */
	uint32_t err_not_ready;    /* 0x2C: SUBMIT with no pool, or while tearing down */
	uint32_t err_overflow;     /* 0x30: doorbells lost because the FIFO overflowed */
	uint32_t err_host_io;      /* 0x34: host memory access failed */
	/* Requests that completed with an error status. */
	uint32_t err_bad_args; /* 0x38 */
	uint32_t err_bad_bulk; /* 0x3C */
	uint32_t err_busy;     /* 0x40: no free context to run the request */
	uint32_t reserved[47]; /* 0x44 */
};

SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_ctrl) == SMC_MSG_CTRL_SIZE, "control block size");

/* Status: one field. 1-255 are generic; 256 and up are defined beside each opcode. */
enum smc_msg_status {
	SMC_MSG_STATUS_OK = 0,
	SMC_MSG_STATUS_UNKNOWN_OPCODE = 1,
	SMC_MSG_STATUS_BAD_ARGS = 2,
	SMC_MSG_STATUS_BAD_TARGET = 3,
	SMC_MSG_STATUS_BAD_BULK = 4,
	SMC_MSG_STATUS_BUSY = 5,
	SMC_MSG_STATUS_CHIPLET_TIMEOUT = 6,
	SMC_MSG_STATUS_IO = 7,
	SMC_MSG_STATUS_OPCODE_BASE = 256,
};

/*
 * Execution class: which firmware thread runs the handler. No handler runs on the dispatcher.
 * Each class has one thread, which takes its requests in doorbell order.
 */
enum smc_msg_class {
	SMC_MSG_CLASS_DEFERRED = 0, /* deferred worker thread; may sleep or poll hardware */
	SMC_MSG_CLASS_BULK = 1, /* bulk-data worker thread; moves bulk data to or from the host */
};

/* Opcode attributes */
#define SMC_MSG_OPF_KERNEL_ONLY (1u << 0) /* the KMD refuses it from user space */
#define SMC_MSG_OPF_CAP_ADMIN   (1u << 1) /* user space needs CAP_SYS_ADMIN */
#define SMC_MSG_OPF_BULK_IN     (1u << 2) /* takes a device -> host bulk buffer */
#define SMC_MSG_OPF_BULK_OUT    (1u << 3) /* takes a host -> device bulk buffer */

/*
 * The opcode table. One line per opcode:
 *
 *   X(name, opcode, class, timeout_ms, attributes)
 *
 * timeout_ms is the worst-case latency: the KMD fails the request with -ETIMEDOUT after it.
 * An opcode is in SMC_MSG_CLASS_BULK exactly when it has SMC_MSG_OPF_BULK_IN or _OUT.
 * Argument and response structs are struct smc_msg_<name>_args and _rsp below; opcodes with no
 * arguments or response have no struct.
 */
#define SMC_MSG_OPCODE_TABLE(X)                                                                    \
	X(PING, 0x0001, SMC_MSG_CLASS_DEFERRED, 100, 0)                                            \
	X(GET_INFO, 0x0002, SMC_MSG_CLASS_DEFERRED, 100, 0)                                        \
	X(READ_TELEM, 0x0003, SMC_MSG_CLASS_DEFERRED, 100, 0)                                      \
	X(TELEM_START, 0x0100, SMC_MSG_CLASS_DEFERRED, 1000, SMC_MSG_OPF_KERNEL_ONLY)              \
	X(TELEM_STOP, 0x0101, SMC_MSG_CLASS_DEFERRED, 1000, SMC_MSG_OPF_KERNEL_ONLY)               \
	X(LOG_START, 0x0102, SMC_MSG_CLASS_DEFERRED, 1000, SMC_MSG_OPF_KERNEL_ONLY)                \
	X(LOG_STOP, 0x0103, SMC_MSG_CLASS_DEFERRED, 1000, SMC_MSG_OPF_KERNEL_ONLY)                 \
	X(TEST_SLEEP, 0x0F00, SMC_MSG_CLASS_DEFERRED, 1000, 0)                                     \
	X(TEST_PENDING, 0x0F01, SMC_MSG_CLASS_DEFERRED, 1000, 0)                                   \
	X(TEST_BULK_FILL, 0x0F02, SMC_MSG_CLASS_BULK, 5000, SMC_MSG_OPF_BULK_IN)                   \
	X(TEST_BULK_CRC, 0x0F03, SMC_MSG_CLASS_BULK, 5000, SMC_MSG_OPF_BULK_OUT)                   \
	X(TEST_ADMIN, 0x0F04, SMC_MSG_CLASS_DEFERRED, 100, SMC_MSG_OPF_CAP_ADMIN)

#define SMC_MSG_OPCODE_ENUM_ENTRY(name, code, cls, timeout, attrs) SMC_MSG_OP_##name = code,
enum smc_msg_opcode {
	SMC_MSG_OPCODE_TABLE(SMC_MSG_OPCODE_ENUM_ENTRY)
};
#undef SMC_MSG_OPCODE_ENUM_ENTRY

/* The Bulk class and the bulk attributes must agree: firmware routes by class, and the KMD and
 * firmware accept a bulk buffer by attribute.
 */
#define SMC_MSG_ASSERT_CLASS(name, code, cls, timeout, attrs)                                      \
	SMC_MSG_STATIC_ASSERT(                                                                     \
		((cls) == SMC_MSG_CLASS_BULK) ==                                                   \
			(((attrs) & (SMC_MSG_OPF_BULK_IN | SMC_MSG_OPF_BULK_OUT)) != 0),           \
		#name ": in the Bulk class exactly when it has a bulk attribute");
SMC_MSG_OPCODE_TABLE(SMC_MSG_ASSERT_CLASS)
#undef SMC_MSG_ASSERT_CLASS

/** PING: echo value + 1. */
struct smc_msg_PING_args {
	uint32_t value;
};
struct smc_msg_PING_rsp {
	uint32_t value; /* args.value + 1 */
	uint32_t fw_epoch;
};

/** GET_INFO: describe the firmware and the messaging core. No arguments. */
struct smc_msg_GET_INFO_rsp {
	uint32_t proto_version; /* SMC_MSG_PROTO_VERSION */
	uint32_t fw_version;    /* firmware bundle version, 0 if unknown */
	uint32_t fw_epoch;
	uint32_t num_slots;
	uint32_t max_bulk;
	uint32_t chiplets_ready;
	uint32_t uptime_ms;
	uint32_t pool_gen;
};

/** READ_TELEM: read one telemetry tag. */
struct smc_msg_READ_TELEM_args {
	uint16_t tag;
	uint16_t reserved;
};
struct smc_msg_READ_TELEM_rsp {
	uint32_t value;
};
#define SMC_MSG_READ_TELEM_STATUS_NO_TAG (SMC_MSG_STATUS_OPCODE_BASE + 0) /* tag not published */

/** TELEM_START: stream telemetry into a host region. Kernel only. */
struct smc_msg_TELEM_START_args {
	uint64_t region_iova;
	uint32_t region_size;
	uint32_t period_ms;
};
struct smc_msg_TELEM_START_rsp {
	uint32_t frames_in_ring;
};

/** LOG_START: forward firmware logs into a host region. Kernel only. */
struct smc_msg_LOG_START_args {
	uint64_t region_iova;
	uint32_t region_size;
	uint32_t reserved;
};

/** TEST_SLEEP: sleep on the deferred worker. Exercises out-of-order completion and timeouts. */
struct smc_msg_TEST_SLEEP_args {
	uint32_t ms;
};
struct smc_msg_TEST_SLEEP_rsp {
	uint32_t slept_ms;
};

/**
 * TEST_PENDING: the handler returns at once and a timer completes the request ms later, so no
 * thread is held while it waits. Response is args.value + 1.
 */
struct smc_msg_TEST_PENDING_args {
	uint32_t ms;
	uint32_t value;
};
struct smc_msg_TEST_PENDING_rsp {
	uint32_t value;
};

/** TEST_BULK_FILL: write bulk_len bytes to the host: little-endian word i is seed + i. */
struct smc_msg_TEST_BULK_FILL_args {
	uint32_t seed;
};

/** TEST_BULK_CRC: read bulk_len bytes from the host and return their CRC-32 (IEEE). */
struct smc_msg_TEST_BULK_CRC_rsp {
	uint32_t crc32;
};

/** TEST_ADMIN: does nothing. Exercises the capability check. */

#define SMC_MSG_ASSERT_ARGS_FIT(name)                                                              \
	SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_##name##_args) <= SMC_MSG_ARGS_MAX,            \
			      #name " args")
#define SMC_MSG_ASSERT_RSP_FIT(name)                                                               \
	SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_##name##_rsp) <= SMC_MSG_RSP_MAX, #name " rs"  \
											    "p")
SMC_MSG_ASSERT_ARGS_FIT(PING);
SMC_MSG_ASSERT_RSP_FIT(PING);
SMC_MSG_ASSERT_RSP_FIT(GET_INFO);
SMC_MSG_ASSERT_ARGS_FIT(READ_TELEM);
SMC_MSG_ASSERT_RSP_FIT(READ_TELEM);
SMC_MSG_ASSERT_ARGS_FIT(TELEM_START);
SMC_MSG_ASSERT_RSP_FIT(TELEM_START);
SMC_MSG_ASSERT_ARGS_FIT(LOG_START);
SMC_MSG_ASSERT_ARGS_FIT(TEST_SLEEP);
SMC_MSG_ASSERT_RSP_FIT(TEST_SLEEP);
SMC_MSG_ASSERT_ARGS_FIT(TEST_PENDING);
SMC_MSG_ASSERT_RSP_FIT(TEST_PENDING);
SMC_MSG_ASSERT_ARGS_FIT(TEST_BULK_FILL);
SMC_MSG_ASSERT_RSP_FIT(TEST_BULK_CRC);
#undef SMC_MSG_ASSERT_ARGS_FIT
#undef SMC_MSG_ASSERT_RSP_FIT

/* Attributes of an opcode from the table, for code that looks them up at run time. */
struct smc_msg_opcode_info {
	const char *name;
	uint16_t opcode;
	uint8_t cls;
	uint8_t attrs;
	uint32_t timeout_ms;
};

#define SMC_MSG_OPCODE_INFO_ENTRY(n, code, c, timeout, a)                                          \
	{.name = #n, .opcode = (code), .cls = (c), .attrs = (a), .timeout_ms = (timeout)},

/* Look up an opcode in the table, or NULL if it isn't one. */
static inline const struct smc_msg_opcode_info *smc_msg_opcode_lookup(uint16_t opcode)
{
	static const struct smc_msg_opcode_info table[] = {
		SMC_MSG_OPCODE_TABLE(SMC_MSG_OPCODE_INFO_ENTRY)};
	unsigned int i;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (table[i].opcode == opcode) {
			return &table[i];
		}
	}

	return 0;
}

#undef SMC_MSG_OPCODE_INFO_ENTRY

/*
 * Blackhole prototype transport.
 *
 * Grendel's host mailbox is a hardware 64-bit FIFO. Blackhole has none the host can reach, so
 * firmware emulates one in its CSM. The host finds this block through word 2 of the legacy
 * message queue info block (RESET_SCRATCH[11]); firmware without SMC messaging leaves it zero.
 *
 * To ring a doorbell the host checks wptr - rptr < depth, writes the word to
 * fifo[wptr % depth], advances wptr, and writes doorbell_msi to the ARC MSI catcher FIFO, where
 * 0 is reserved for the legacy queue. Firmware advances rptr as it takes words. Pointers are
 * free-running.
 */
#define SMC_MSG_BH_MBOX_MAGIC   0x58424D53u /* "SMBX" */
#define SMC_MSG_BH_MBOX_VERSION 1
#define SMC_MSG_BH_ADMIN_DEPTH  4
#define SMC_MSG_BH_MSG_DEPTH    64
#define SMC_MSG_BH_DOORBELL_MSI 0x534D4730u /* "SMG0" */

struct smc_msg_bh_mbox {
	uint32_t magic;                              /* 0x00 */
	uint32_t version;                            /* 0x04 */
	uint32_t fw_epoch;                           /* 0x08: as in the control block */
	uint32_t doorbell_msi;                       /* 0x0C: value to write to the MSI catcher */
	uint32_t admin_depth;                        /* 0x10 */
	uint32_t msg_depth;                          /* 0x14 */
	uint32_t admin_wptr;                         /* 0x18: host writes */
	uint32_t admin_rptr;                         /* 0x1C: firmware writes */
	uint32_t msg_wptr;                           /* 0x20: host writes */
	uint32_t msg_rptr;                           /* 0x24: firmware writes */
	uint32_t reserved[6];                        /* 0x28 */
	uint64_t admin_fifo[SMC_MSG_BH_ADMIN_DEPTH]; /* 0x40 */
	uint64_t msg_fifo[SMC_MSG_BH_MSG_DEPTH];     /* 0x60 */
};

SMC_MSG_STATIC_ASSERT(sizeof(struct smc_msg_bh_mbox) == 0x60 + 8 * SMC_MSG_BH_MSG_DEPTH,
		      "Blackhole mailbox layout");

#endif /* TENSTORRENT_SMC_MSG_PROTO_H_ */
