// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note

#ifndef TTDRIVER_IOCTL_H_INCLUDED
#define TTDRIVER_IOCTL_H_INCLUDED

#include <linux/types.h>
#include <linux/ioctl.h>

#define TENSTORRENT_DRIVER_VERSION 2

#define TENSTORRENT_IOCTL_MAGIC 0xFA

#define TENSTORRENT_IOCTL_GET_DEVICE_INFO	_IO(TENSTORRENT_IOCTL_MAGIC, 0)
#define TENSTORRENT_IOCTL_GET_HARVESTING	_IO(TENSTORRENT_IOCTL_MAGIC, 1)
#define TENSTORRENT_IOCTL_QUERY_MAPPINGS	_IO(TENSTORRENT_IOCTL_MAGIC, 2)
#define TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF	_IO(TENSTORRENT_IOCTL_MAGIC, 3)
#define TENSTORRENT_IOCTL_FREE_DMA_BUF		_IO(TENSTORRENT_IOCTL_MAGIC, 4)
#define TENSTORRENT_IOCTL_GET_DRIVER_INFO	_IO(TENSTORRENT_IOCTL_MAGIC, 5)
#define TENSTORRENT_IOCTL_RESET_DEVICE		_IO(TENSTORRENT_IOCTL_MAGIC, 6)
#define TENSTORRENT_IOCTL_PIN_PAGES		_IO(TENSTORRENT_IOCTL_MAGIC, 7)
#define TENSTORRENT_IOCTL_LOCK_CTL		_IO(TENSTORRENT_IOCTL_MAGIC, 8)
#define TENSTORRENT_IOCTL_MAP_PEER_BAR		_IO(TENSTORRENT_IOCTL_MAGIC, 9)
#define TENSTORRENT_IOCTL_UNPIN_PAGES		_IO(TENSTORRENT_IOCTL_MAGIC, 10)
#define TENSTORRENT_IOCTL_ALLOCATE_TLB		_IO(TENSTORRENT_IOCTL_MAGIC, 11)
#define TENSTORRENT_IOCTL_FREE_TLB		_IO(TENSTORRENT_IOCTL_MAGIC, 12)
#define TENSTORRENT_IOCTL_CONFIGURE_TLB		_IO(TENSTORRENT_IOCTL_MAGIC, 13)
#define TENSTORRENT_IOCTL_SET_NOC_CLEANUP		_IO(TENSTORRENT_IOCTL_MAGIC, 14)
#define TENSTORRENT_IOCTL_SET_POWER_STATE		_IO(TENSTORRENT_IOCTL_MAGIC, 15)
#define TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF		_IO(TENSTORRENT_IOCTL_MAGIC, 16)
#define TENSTORRENT_IOCTL_SMC_MSG		_IO(TENSTORRENT_IOCTL_MAGIC, 17)
#define TENSTORRENT_IOCTL_NOC_READ		_IO(TENSTORRENT_IOCTL_MAGIC, 18)
#define TENSTORRENT_IOCTL_NOC_WRITE		_IO(TENSTORRENT_IOCTL_MAGIC, 19)
#define TENSTORRENT_IOCTL_READ_EVENTS		_IO(TENSTORRENT_IOCTL_MAGIC, 20)
#define TENSTORRENT_IOCTL_DMA_ENABLE		_IO(TENSTORRENT_IOCTL_MAGIC, 25)
#define TENSTORRENT_IOCTL_DMA_TRANSFER		_IO(TENSTORRENT_IOCTL_MAGIC, 26)

// For tenstorrent_mapping.mapping_id. These are not array indices.
#define TENSTORRENT_MAPPING_UNUSED		0
#define TENSTORRENT_MAPPING_RESOURCE0_UC	1
#define TENSTORRENT_MAPPING_RESOURCE0_WC	2
#define TENSTORRENT_MAPPING_RESOURCE1_UC	3
#define TENSTORRENT_MAPPING_RESOURCE1_WC	4
#define TENSTORRENT_MAPPING_RESOURCE2_UC	5
#define TENSTORRENT_MAPPING_RESOURCE2_WC	6

#define TENSTORRENT_MAX_DMA_BUFS	256
#define TENSTORRENT_MAX_INBOUND_TLBS	256

#define TENSTORRENT_RESOURCE_LOCK_COUNT 64

struct tenstorrent_get_device_info_in {
	__u32 output_size_bytes;
};

struct tenstorrent_get_device_info_out {
	__u32 output_size_bytes;
	__u16 vendor_id;
	__u16 device_id;
	__u16 subsystem_vendor_id;
	__u16 subsystem_id;
	__u16 bus_dev_fn;	// [0:2] function, [3:7] device, [8:15] bus
	__u16 max_dma_buf_size_log2;	// Since 1.0
	__u16 pci_domain;		// Since 1.23
	__u16 flags;			// TENSTORRENT_DEVICE_INFO_*, since 2.13; 0 from older drivers
};

// tenstorrent_get_device_info_out.flags
// Device DMA does not snoop CPU caches (e.g. SpacemiT K3 PCIe, with or without IOMMU translation).
// Pinned cacheable user memory (PIN_PAGES, hugepages) is then unsafe for device<->host data without
// explicit cache maintenance; ALLOCATE_DMA_BUF memory is mapped uncached and stays coherent.
#define TENSTORRENT_DEVICE_INFO_DMA_NONCOHERENT 1

struct tenstorrent_get_device_info {
	struct tenstorrent_get_device_info_in in;
	struct tenstorrent_get_device_info_out out;
};

struct tenstorrent_query_mappings_in {
	__u32 output_mapping_count;
	__u32 reserved;
};

struct tenstorrent_mapping {
	__u32 mapping_id;
	__u32 reserved;
	__u64 mapping_base;
	__u64 mapping_size;
};

struct tenstorrent_query_mappings_out {
	struct tenstorrent_mapping mappings[0];
};

struct tenstorrent_query_mappings {
	struct tenstorrent_query_mappings_in in;
	struct tenstorrent_query_mappings_out out;
};

// tenstorrent_allocate_dma_buf_in.flags
#define TENSTORRENT_ALLOCATE_DMA_BUF_NOC_DMA 2
// Map for NOC DMA taking the NOC window bottom-up (lowest free address, as PIN_PAGES does) instead
// of top-down. Implies NOC_DMA. Lets a DMA buffer stand in for pinned sysmem at the NOC address
// user space expects. Since 2.13; older drivers ignore unknown flags, so pass NOC_DMA as well to
// get a (top-down) NOC mapping from them.
#define TENSTORRENT_ALLOCATE_DMA_BUF_NOC_BOTTOM_UP 4

struct tenstorrent_allocate_dma_buf_in {
	__u32 requested_size;
	__u8  buf_index;	// [0,TENSTORRENT_MAX_DMA_BUFS)
	__u8  flags;
	__u8  reserved0[2];
	__u64 reserved1[2];
};

struct tenstorrent_allocate_dma_buf_out {
	__u64 physical_address;	// or IOVA
	__u64 mapping_offset;
	__u32 size;
	__u32 reserved0;
	__u64 noc_address;	// valid if NOC_DMA or NOC_BOTTOM_UP is set
	__u64 reserved1;
};

struct tenstorrent_allocate_dma_buf {
	struct tenstorrent_allocate_dma_buf_in in;
	struct tenstorrent_allocate_dma_buf_out out;
};

struct tenstorrent_free_dma_buf_in {
};

struct tenstorrent_free_dma_buf_out {
};

struct tenstorrent_free_dma_buf {
	struct tenstorrent_free_dma_buf_in in;
	struct tenstorrent_free_dma_buf_out out;
};

struct tenstorrent_get_driver_info_in {
	__u32 output_size_bytes;
};

struct tenstorrent_get_driver_info_out {
	__u32 output_size_bytes;
	__u32 driver_version;		// IOCTL API version
	__u8 driver_version_major;
	__u8 driver_version_minor;
	__u8 driver_version_patch;
	__u8 reserved0;
};

struct tenstorrent_get_driver_info {
	struct tenstorrent_get_driver_info_in in;
	struct tenstorrent_get_driver_info_out out;
};

// After USER_RESET, ASIC_RESET and ASIC_DMC_RESET the device is restricted
// until POST_RESET succeeds: only GET_DEVICE_INFO, GET_DRIVER_INFO and
// RESET_DEVICE are accepted, and mmap fails with ENODEV on every fd.

// legacy tenstorrent_reset_device_in.flags
#define TENSTORRENT_RESET_DEVICE_RESTORE_STATE 0
#define TENSTORRENT_RESET_DEVICE_RESET_PCIE_LINK 1
#define TENSTORRENT_RESET_DEVICE_CONFIG_WRITE 2

// tenstorrent_reset_device_in.flags
#define TENSTORRENT_RESET_DEVICE_USER_RESET 3
#define TENSTORRENT_RESET_DEVICE_ASIC_RESET 4
#define TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET 5
#define TENSTORRENT_RESET_DEVICE_POST_RESET 6
#define TENSTORRENT_RESET_DEVICE_POST_RESET_POLL 7

// POST_RESET re-initializes the device after a reset and reports the outcome
// in out.result. If the reset has not reached the chip yet, that is reported
// as a failure, so the caller must first wait for the reset marker to clear.
// It then waits for firmware to come up, for up to a minute or two depending
// on the chip. If firmware does not, the device is re-initialized as far as is
// possible without it, and that is reported as success.
//
// POST_RESET_POLL never waits. While the reset has not reached the chip or
// firmware has not come up, it fails with EAGAIN, leaving out untouched; call
// it again until it returns anything else. The caller decides how long to
// keep trying. Otherwise it behaves as POST_RESET does, except after a reset
// that removes and re-adds the device: probe waits for firmware itself, and
// POST_RESET_POLL reports failure if firmware did not come up in time.

struct tenstorrent_reset_device_in {
	__u32 output_size_bytes;
	__u32 flags;
};

struct tenstorrent_reset_device_out {
	__u32 output_size_bytes;
	__u32 result;
};

struct tenstorrent_reset_device {
	struct tenstorrent_reset_device_in in;
	struct tenstorrent_reset_device_out out;
};

// tenstorrent_pin_pages_in.flags
#define TENSTORRENT_PIN_PAGES_CONTIGUOUS 1	// app attests that the pages are physically contiguous
#define TENSTORRENT_PIN_PAGES_NOC_DMA 2		// app wants to use the pages for NOC DMA
#define TENSTORRENT_PIN_PAGES_NOC_TOP_DOWN 4	// NOC DMA will be allocated top-down (default is bottom-up)
#define TENSTORRENT_PIN_PAGES_READ_ONLY 8	// device will only read; IOMMU enforced, requires IOMMU translation
#define TENSTORRENT_PIN_PAGES_NO_PRIVATE_FILE 16	// fail with EXDEV if any of the range is a MAP_PRIVATE file mapping

struct tenstorrent_pin_pages_in {
	__u32 output_size_bytes;
	__u32 flags;
	__u64 virtual_address;
	__u64 size;
};

struct tenstorrent_pin_pages_out {
	__u64 physical_address;	// or IOVA
};

struct tenstorrent_pin_pages_out_extended {
	__u64 physical_address;	// or IOVA
	__u64 noc_address;
};

// unpinning subset of a pinned buffer is not supported
// Fails with -EBUSY while the fd has a DMA_TRANSFER queued or running, whichever of its pinnings the
// transfer uses, or if the DMA engine didn't stop after one.
struct tenstorrent_unpin_pages_in {
	__u64 virtual_address;	// original VA used to pin, not current VA if remapped
	__u64 size;
	__u64 reserved;
};

struct tenstorrent_unpin_pages_out {
};

struct tenstorrent_unpin_pages {
	struct tenstorrent_unpin_pages_in in;
	struct tenstorrent_unpin_pages_out out;
};

struct tenstorrent_pin_pages {
	struct tenstorrent_pin_pages_in in;
	struct tenstorrent_pin_pages_out out;
};

// tenstorrent_lock_ctl_in.flags
#define TENSTORRENT_LOCK_CTL_ACQUIRE 0		// out.value: 1 = acquired, 0 = held by another
#define TENSTORRENT_LOCK_CTL_RELEASE 1		// out.value: 1 = released, 0 = not held by us
#define TENSTORRENT_LOCK_CTL_TEST 2		// out.value: bit 0 = held by us, bit 1 = held by any
#define TENSTORRENT_LOCK_CTL_ACQUIRE_BLOCKING 3	// blocks until acquired, out.value: 1

// Conventional lock indices for ERISC cores
#define TENSTORRENT_LOCK_INDEX_ETH00 0
#define TENSTORRENT_LOCK_INDEX_ETH01 1
#define TENSTORRENT_LOCK_INDEX_ETH02 2
#define TENSTORRENT_LOCK_INDEX_ETH03 3
#define TENSTORRENT_LOCK_INDEX_ETH04 4
#define TENSTORRENT_LOCK_INDEX_ETH05 5
#define TENSTORRENT_LOCK_INDEX_ETH06 6
#define TENSTORRENT_LOCK_INDEX_ETH07 7
#define TENSTORRENT_LOCK_INDEX_ETH08 8
#define TENSTORRENT_LOCK_INDEX_ETH09 9
#define TENSTORRENT_LOCK_INDEX_ETH10 10
#define TENSTORRENT_LOCK_INDEX_ETH11 11
#define TENSTORRENT_LOCK_INDEX_ETH12 12
#define TENSTORRENT_LOCK_INDEX_ETH13 13
#define TENSTORRENT_LOCK_INDEX_ETH14 14
#define TENSTORRENT_LOCK_INDEX_ETH15 15

struct tenstorrent_lock_ctl_in {
	__u32 output_size_bytes;
	__u32 flags;
	__u8  index;
	__u8  reserved[3];
};

struct tenstorrent_lock_ctl_out {
	__u8 value;
	__u8 reserved[3];
};

struct tenstorrent_lock_ctl {
	struct tenstorrent_lock_ctl_in in;
	struct tenstorrent_lock_ctl_out out;
};

struct tenstorrent_map_peer_bar_in {
	__u32 peer_fd;
	__u32 peer_bar_index;
	__u32 peer_bar_offset;
	__u32 peer_bar_length;
	__u32 flags;
	__u32 reserved;
};

struct tenstorrent_map_peer_bar_out {
	__u64 dma_address;
	__u64 reserved;
};

struct tenstorrent_map_peer_bar {
	struct tenstorrent_map_peer_bar_in in;
	struct tenstorrent_map_peer_bar_out out;
};

struct tenstorrent_allocate_tlb_in {
	__u64 size;
	__u64 reserved;
};

struct tenstorrent_allocate_tlb_out {
	__u32 id;
	__u32 reserved0;
	__u64 mmap_offset_uc;
	__u64 mmap_offset_wc;
	__u64 reserved1;
};

struct tenstorrent_allocate_tlb {
	struct tenstorrent_allocate_tlb_in in;
	struct tenstorrent_allocate_tlb_out out;
};

struct tenstorrent_free_tlb_in {
	__u32 id;
};

struct tenstorrent_free_tlb_out {
};

struct tenstorrent_free_tlb {
	struct tenstorrent_free_tlb_in in;
	struct tenstorrent_free_tlb_out out;
};

struct tenstorrent_noc_tlb_config {
	__u64 addr;
	__u16 x_end;
	__u16 y_end;
	__u16 x_start;
	__u16 y_start;
	__u8 noc;
	__u8 mcast;
	__u8 ordering;
	__u8 linked;
	__u8 static_vc;
	__u8 reserved0[3];
	__u32 reserved1[2];
};

struct tenstorrent_configure_tlb_in {
	__u32 id;
	__u32 reserved;
	struct tenstorrent_noc_tlb_config config;
};

struct tenstorrent_configure_tlb_out {
	__u64 reserved;
};

struct tenstorrent_configure_tlb {
	struct tenstorrent_configure_tlb_in in;
	struct tenstorrent_configure_tlb_out out;
};

/**
 * TENSTORRENT_IOCTL_SET_NOC_CLEANUP - Register a cleanup action
 *
 * Registers an automatic NOC write operation that the driver will perform on
 * the device when the file descriptor is closed. This provides a reliable
 * cleanup mechanism for device-side software in case the host-side userspace
 * application terminates abnormally (e.g. segfault, OOM killer).
 *
 * A previously registered action can be cleared by setting @enabled to 0.
 *
 * @argsz: Must be sizeof(struct tenstorrent_set_noc_cleanup).
 * @flags: Reserved for future use, must be 0.
 * @enabled: Set to 1 to register the action, or 0 to clear it.
 * @x: X coordinate of the NOC tile to write to.
 * @y: Y coordinate of the NOC tile to write to.
 * @noc: NOC ID to write to; must be 0 or 1.
 * @addr: NOC address to write to; must be 4-byte aligned.
 * @data: Data to write to the NOC tile; upper 32 bits are ignored.
 */
struct tenstorrent_set_noc_cleanup {
	__u32 argsz;
	__u32 flags;
	__u8 enabled;
	__u8 x;
	__u8 y;
	__u8 noc;
	__u32 reserved0;
	__u64 addr;
	__u64 data;
};

/**
 * TENSTORRENT_IOCTL_SET_POWER_STATE - Set the power state of the device
 *
 * The driver tracks the requested power state for each open file descriptor and
 * sends aggregated updates to the firmware as needed.
 *
 * Aggregation logic:
 * - For the power flags bitfield: the final state will be a bitwise OR of all
 *   requested states, ensuring a setting is enabled if any client requests it.
 * - For the power settings array: the final value for each setting will be the
 *   maximum value requested across all clients.
 *
 * Behavior at open():
 * - With O_APPEND: Initial state is 0 (all off), no aggregation is triggered.
 *   The client is expected to request power via SET_POWER_STATE.
 * - Without O_APPEND (legacy): Initial state is high power, aggregation is
 *   triggered immediately.
 *
 * Behavior at close():
 * - If the power_policy module parameter is enabled (default), the client's
 *   contribution is removed and the aggregated state is recomputed. When the
 *   last client closes, the device will return to low power.
 * - If power_policy is disabled, no aggregation is triggered on close.
 *
 * After a reset:
 * - A reset returns firmware to its default power state. If power_policy is
 *   enabled, POST_RESET and RESTORE_STATE recompute the aggregated state from
 *   the fd that issued the reset and any fds opened since, and send it, as
 *   probe does. If none of them has voted, the device returns to low power; a
 *   legacy (no O_APPEND) resetter holds it at all-on until that fd closes.
 *
 * @argsz: Must be sizeof(struct tenstorrent_power_state).
 * @flags: Reserved for future use, must be 0.
 * @reserved0: Must be 0.
 * @validity: Defines which flags in power_flags and which entries in
 *            power_settings are valid. This is a bitfield where bits 0-3
 *            specify the number of valid flags (0-15), and bits 4-7 specify the
 *            number of valid settings (0-14). Use TT_POWER_VALIDITY() to
 *            construct this value.
 * @power_flags: Bitmask for on/off power features. Use TT_POWER_FLAG_* defines.
 * @power_settings: Array for numeric power settings.
 */
struct tenstorrent_power_state {
	__u32 argsz;
	__u32 flags;
	__u8 reserved0;
	__u8 validity;
#define TT_POWER_VALIDITY_FLAGS(n)      (((n) & 0xF) << 0)
#define TT_POWER_VALIDITY_SETTINGS(n)   (((n) & 0xF) << 4)
#define TT_POWER_VALIDITY(flags_count, settings_count) \
	(TT_POWER_VALIDITY_FLAGS(flags_count) | TT_POWER_VALIDITY_SETTINGS(settings_count))
	__u16 power_flags;
#define TT_POWER_FLAG_MAX_AI_CLK        (1U << 0) /* 1=Max AI Clock,  0=Min AI Clock */
#define TT_POWER_FLAG_MRISC_PHY_WAKEUP  (1U << 1) /* 1=PHY Wakeup,    0=PHY Powerdown */
#define TT_POWER_FLAG_TENSIX_ENABLE     (1U << 2) /* 1=Enable Tensix, 0=Clock Gate Tensix */
#define TT_POWER_FLAG_L2CPU_ENABLE      (1U << 3) /* 1=Enable L2CPU,  0=Clock Gate L2CPU */
	__u16 power_settings[14];
};

/**
 * TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF - export a TLB window as a dma-buf
 *
 * Wraps a previously-allocated TLB window (see TENSTORRENT_IOCTL_ALLOCATE_TLB)
 * in a dma-buf and returns a file descriptor for it. The fd can be handed to
 * another device's driver -- e.g. an RDMA NIC via ibv_reg_dmabuf_mr() -- so
 * that device can perform peer-to-peer PCIe DMA into/out of the window, which
 * routes onto the NOC according to the window's configuration (CONFIGURE_TLB).
 *
 * The exported region is [offset, offset + size); a size of 0 means the
 * remainder of the window starting at offset.
 *
 * The region is a PCI BAR aperture with no backing pages, so importers must
 * support peer-to-peer DMA. Both importers that implement move_notify and
 * importers that pin the mapping are accepted.
 *
 * Resetting the device under in-flight P2P DMA can wedge the host hard enough
 * to require out-of-band recovery, and a pin-only importer cannot be revoked to
 * prevent the in-flight DMA. RESET_DEVICE is therefore refused with -EBUSY
 * while any export is live.
 *
 * An export pins its window: FREE_TLB or close() of the owning fd does not
 * return the window to the allocation pool while the export is live, so the
 * window cannot be reallocated and reconfigured to redirect a live importer's
 * DMA elsewhere on the NOC. The window is freed only once the dma-buf is
 * released.
 *
 * @argsz: Must be sizeof(struct tenstorrent_export_tlb_dmabuf).
 * @flags: Reserved for future use, must be 0.
 * @tlb_id: A TLB window id returned by TENSTORRENT_IOCTL_ALLOCATE_TLB.
 * @fd: OUT: the dma-buf file descriptor.
 * @offset: Byte offset within the window at which the export begins; must be
 *          page-aligned.
 * @size: Number of bytes to export; 0 means to the end of the window. A
 *        non-zero size must be a multiple of the page size.
 */
struct tenstorrent_export_tlb_dmabuf {
	__u32 argsz;
	__u32 flags;
	__u32 tlb_id;
	__s32 fd;
	__u64 offset;
	__u64 size;
};

/**
 * TENSTORRENT_IOCTL_SMC_MSG - exchange a message with the system management controller
 *
 * The driver owns the SMC message queue and multiplexes it across all open
 * file descriptors, so that concurrent processes can talk to the system
 * management firmware without corrupting each other's messages.  Each fd may
 * have at most one message outstanding at a time.
 *
 * The operation is selected by @flags:
 *
 * - POST submits @message.  Returns -EBUSY if this fd already has a message
 *   outstanding.
 * - POLL checks for the response.  On success the response is written back to
 *   @message and the fd may POST again.  The driver does not interpret the
 *   firmware status in @message[0]; a response with a nonzero status is still
 *   a successful POLL.  Returns -EAGAIN if the message is still pending or
 *   -ESRCH if nothing is outstanding.  If the exchange itself failed (the
 *   driver could not reach the queue, or the firmware never responded), POLL
 *   returns the corresponding errno (e.g. -EIO, -ETIMEDOUT); the message is
 *   consumed and the fd may POST again.
 * - ABANDON cancels any outstanding message; the response, if any, is
 *   discarded when it arrives.  Always returns 0.
 *
 * POST and POLL may not be combined; a caller POSTs and then POLLs one or more
 * times.  ABANDON is mutually exclusive with POST and POLL.  An outstanding
 * message is implicitly abandoned when the fd is closed.
 *
 * Returns -EOPNOTSUPP on hardware without a usable message queue (e.g.
 * firmware too old to publish a queue).
 *
 * @argsz: Must be sizeof(struct tenstorrent_smc_msg).
 * @flags: Exactly one of TENSTORRENT_SMC_MSG_POST, _POLL, or _ABANDON.
 * @queue_index: Must be 0 (reserved for future multi-queue support).
 * @reserved0: Must be 0.
 * @message: Request on POST, response on a successful POLL.
 */
struct tenstorrent_smc_msg {
	__u32 argsz;
	__u32 flags;
#define TENSTORRENT_SMC_MSG_POST	(1 << 0)
#define TENSTORRENT_SMC_MSG_POLL	(1 << 1)
#define TENSTORRENT_SMC_MSG_ABANDON	(1 << 2)
	__u32 queue_index;
	__u32 reserved0;
	__u32 message[8];
};

/**
 * TENSTORRENT_IOCTL_NOC_READ - Read a small value from a NOC endpoint
 * TENSTORRENT_IOCTL_NOC_WRITE - Write a small value to a NOC endpoint
 *
 * These perform a single 1, 2, 4, or 8 byte read or write to a NOC address.
 * The transfer is mediated by the kernel using a reserved address window, so
 * it remains safe across device reset: a reset invalidates the file
 * descriptor (subsequent calls return -ENODEV) rather than letting userspace
 * fault on a zapped MMIO mapping. This trades throughput and latency for
 * robustness, which suits long-running device management and telemetry tools.
 *
 * The target endpoint is identified by NOC coordinates (@x, @y) plus a local
 * @addr. @flags is reserved for future addressing modes (e.g. hardware without
 * X/Y coordinates) and must currently be 0.
 *
 * The KMD cannot validate that @addr refers to anything meaningful; it only
 * enforces that @addr is naturally aligned to @width.
 *
 * @argsz: Must be sizeof(struct tenstorrent_noc_io).
 * @flags: Reserved for future use, must be 0.
 * @x: X coordinate of the NOC endpoint; must be in the range 0-63.
 * @y: Y coordinate of the NOC endpoint; must be in the range 0-63.
 * @noc: NOC ID to use; must be 0 or 1.
 * @width: Transfer width in bytes; must be 1, 2, 4, or 8.
 * @reserved0: Must be 0.
 * @addr: NOC address; must be aligned to @width.
 * @value: For NOC_READ, receives the value (zero-extended to 64 bits). For
 *         NOC_WRITE, the value to write (only the low @width bytes are used).
 */
struct tenstorrent_noc_io {
	__u32 argsz;
	__u32 flags;
	__u16 x;
	__u16 y;
	__u8 noc;
	__u8 width;
	__u8 reserved0[2];
	__u64 addr;
	__u64 value;
};

// tenstorrent_event.type.  Types 0x0000-0x7FFF are defined by firmware (in
// tt-system-firmware's device_events.h) and passed through without
// interpretation.  The driver's own types are 0x8000 and up.
#define TENSTORRENT_EVENT_TYPE_FW_EVENTS_LOST		0x8000	// data[0]: firmware records lost

/**
 * struct tenstorrent_event - One device event record
 *
 * @seq: Driver sequence number.  Consecutive per device, starting at 0 when
 *       the device is probed.
 * @host_time_ns: CLOCK_MONOTONIC when the driver received the record.
 * @device_time: Firmware timestamp: the ARC reference clock since firmware
 *               boot, in 20 ns ticks.  0 for driver types.
 * @type: A firmware type, or TENSTORRENT_EVENT_TYPE_*.
 * @source: Who raised the event, as firmware defines it: the kind of sender
 *          in bits 15:12 (0 none, 1 tile, 2 ARC, 3 GDDR controller) and its
 *          ID in bits 11:0.  A tile's ID is its translated NOC coordinates,
 *          x | y << 6.  0 for driver types.
 * @cause: Type-specific subcode.
 * @data: Type-specific data.  Firmware records use data[0..2]; data[3] is 0.
 */
struct tenstorrent_event {
	__u64 seq;
	__u64 host_time_ns;
	__u64 device_time;
	__u16 type;
	__u16 source;
	__u32 cause;
	__u32 data[4];
};

// tenstorrent_read_events.flags
#define TENSTORRENT_READ_EVENTS_FROM_OLDEST	(1 << 0)

// tenstorrent_read_events.status
#define TENSTORRENT_READ_EVENTS_STATUS_FW_ATTACHED	(1 << 0)	// Firmware publishes events

/**
 * TENSTORRENT_IOCTL_READ_EVENTS - Read device event records
 *
 * The driver keeps the last 256 event records for each device, numbered by
 * tenstorrent_event.seq.  Records come from firmware and from the driver
 * itself, including firmware records published before the driver found the
 * device, such as errors at boot.  A device reset discards them all.
 *
 * Each fd has a cursor: the seq of the next record it will read.  It starts
 * at open() just past the newest record, so an fd sees only records that
 * arrive after it was opened.  READ_EVENTS copies records from the cursor
 * onwards, up to @capacity of them, and advances the cursor past them.  If
 * records the fd had not read were discarded to make room, the cursor first
 * moves to the oldest record kept, and @lost says how many were skipped.
 * Skipped records always come before the first record a call returns: the
 * records of one call are consecutive.  A call returns only records that
 * existed when it began, so it may return fewer than @capacity while more
 * have arrived since; poll() reports those.
 * Reading does not consume records: every fd has its own cursor.
 *
 * poll() on the fd reports EPOLLIN | EPOLLPRI while the fd has unread
 * records, and EPOLLERR | EPOLLHUP once the fd is no longer usable (device
 * removed, or reset after the fd was opened).
 *
 * If TENSTORRENT_READ_EVENTS_STATUS_FW_ATTACHED is clear in @status, firmware
 * does not publish events (it is too old, or the device is not ready), and no
 * records will appear.  A call with @capacity 0 reads nothing and
 * changes nothing, so it can be used to check this.
 *
 * @argsz: Must be sizeof(struct tenstorrent_read_events).
 * @flags: TENSTORRENT_READ_EVENTS_FROM_OLDEST moves the cursor to the oldest
 *         record kept before reading.
 * @entry_size: OUT: sizeof(struct tenstorrent_event).
 * @capacity: Number of records that fit at @events_ptr.
 * @count: OUT: number of records written to @events_ptr.
 * @lost: OUT: records this fd skipped since its previous read, all of them
 *        before the first record returned, saturating at 2^32 - 1.  A call
 *        that fails reports nothing and leaves the cursor alone, so the next
 *        call reports what was skipped.
 * @status: OUT: TENSTORRENT_READ_EVENTS_STATUS_* bits.
 * @reserved: Must be 0.
 * @events_ptr: User address of an array of @capacity struct tenstorrent_event.
 */
struct tenstorrent_read_events {
	__u32 argsz;
	__u32 flags;
	__u32 entry_size;
	__u32 capacity;
	__u32 count;
	__u32 lost;
	__u32 status;
	__u32 reserved;
	__u64 events_ptr;
};

/**
 * TENSTORRENT_IOCTL_DMA_ENABLE - Reserve the device's DMA engine resources
 *
 * Driver-run DMA needs nine 2 MiB TLB windows. They come from the pool that
 * ALLOCATE_TLB serves and are shared by every fd that enables DMA on the
 * device: the first one takes them, and they return to the pool when the last
 * one is closed. They cannot be freed, configured, mapped or exported through
 * the TLB ioctls.
 *
 * Enabling DMA again on the same fd has no effect. There is no way to disable
 * it other than closing the fd. A device reset that invalidates the fd also
 * ends its use of the windows; the fd that issued the reset keeps it.
 *
 * Returns:
 * - -EOPNOTSUPP: the device is not a Blackhole, its firmware is not running
 *   (perhaps only not yet, soon after a reset) or does not leave an HDMA channel
 *   to the driver (that takes 19.18.0 or newer), or the driver did not get the
 *   interrupt vector that DMA completions need.
 *   Vectors are assigned when the driver binds to the device, so after an
 *   in-place update from older firmware the driver must be reloaded.
 * - -ENOSPC: fewer than nine 2 MiB windows are free. None are taken.
 * - -EINVAL: @argsz is too small, or @flags is not 0.
 * - -E2BIG: @argsz covers non-zero bytes past the end of the struct as this
 *   driver knows it, or is larger than a page.
 *
 * @argsz: The caller's sizeof(struct tenstorrent_dma_enable). May be larger than
 *         the driver's, as long as the extra bytes are 0.
 * @flags: Reserved for future use, must be 0.
 */
struct tenstorrent_dma_enable {
	__u32 argsz;
	__u32 flags;
};

#define TENSTORRENT_DMA_MAX_DESCS 1024
#define TENSTORRENT_DMA_MAX_BYTES (1ULL << 32)	// In all descriptors of a request together
#define TENSTORRENT_DMA_NO_DESC 0xFFFFFFFFu	// error_index: no descriptor is at fault

// tenstorrent_dma_transfer.direction
#define TENSTORRENT_DMA_HOST_TO_DEVICE 1
#define TENSTORRENT_DMA_DEVICE_TO_HOST 2	// Not implemented

/**
 * struct tenstorrent_dma_desc - One contiguous copy between host and device
 *
 * @host_addr: Host address as the device sees it: the physical_address that
 *             PIN_PAGES or ALLOCATE_DMA_BUF returned on this fd, plus an offset.
 *             The whole copy must lie inside one such range.
 * @noc_addr: Address at the NOC endpoint. No alignment is needed, and the copy may
 *            cross TLB window boundaries.
 * @size: Bytes to copy, not 0.
 * @x: NOC X coordinate, at most 63.
 * @y: NOC Y coordinate, at most 63.
 * @noc: NOC to use, 0 or 1.
 * @reserved: Must be 0.
 */
struct tenstorrent_dma_desc {
	__u64 host_addr;
	__u64 noc_addr;
	__u32 size;
	__u16 x;
	__u16 y;
	__u8 noc;
	__u8 reserved[7];
};

/**
 * TENSTORRENT_IOCTL_DMA_TRANSFER - Copy between host and device memory by DMA
 *
 * Only host-to-device copies are implemented so far. Needs DMA_ENABLE on the same
 * fd first. Requests from every fd on a device share one queue, and the engine
 * runs them one at a time, first come, first served.
 *
 * Blocks until the engine is done. Returns 0 once it has read all host memory of
 * the request and issued every write to the NOC. That doesn't mean the writes have
 * landed. They use relaxed ordering: there is no landing order between the
 * descriptors of a request, nor between requests, even if one is submitted after
 * the other has returned. As with writes through a TLB window, nothing reports
 * that a write has landed: a caller that has to know reads back what it wrote
 * until it matches, which tells nothing where the old contents were the same.
 *
 * -EIO and -ETIMEDOUT mean that any part of the request may have been transferred:
 * - -EIO: the engine aborted the request, or a reset or removal of the device cut
 *   it short.
 * - -ETIMEDOUT: the engine took too long.
 *
 * With any other error, nothing has been transferred:
 * - -EINVAL: @argsz is too small, @flags or @reserved is not 0, @direction or
 *   @count is out of range, or a descriptor is invalid, which includes host memory
 *   outside the fd's own pinned pages and DMA buffers. Unless @argsz is too
 *   small, @error_index is then set: to the index of an invalid descriptor, or to
 *   TENSTORRENT_DMA_NO_DESC if no descriptor is at fault.
 * - -E2BIG: the descriptors add up to more than TENSTORRENT_DMA_MAX_BYTES, or
 *   @argsz is rejected as for DMA_ENABLE.
 * - -EFAULT: the request or its descriptors can't be read, or @error_index can't
 *   be written.
 * - -ENOMEM: no memory for the request.
 * - -EPERM: DMA is not enabled on this fd.
 * - -EOPNOTSUPP: @direction is not implemented, or as for DMA_ENABLE. Firmware can
 *   change in a reset.
 * - -ENXIO: the engine can't be used. If it doesn't stop after an error, that is so
 *   until a chip reset, also for the requests already queued. The DMA windows stay
 *   reserved until then, even if every fd is closed.
 * - -ENODEV: the device was reset or removed before the request started.
 *
 * Only a fatal signal ends the wait early. What the engine is copying at that
 * moment is still waited for, which takes a few seconds at most.
 *
 * UNPIN_PAGES fails with -EBUSY while a DMA_TRANSFER on the same fd is queued or
 * running, or if the engine didn't stop after one. Closing the fd in that last
 * case leaves its pinned pages and DMA buffers allocated until a chip reset or
 * until the driver unbinds.
 *
 * Host addresses are checked but NOC addresses are not, as with TLB windows.
 *
 * An asynchronous way to submit the same request would name it by a ticket the
 * driver returns, or by the user_data of an io_uring entry. Errors found when
 * submitting, with @error_index, would still be reported there. The result would
 * be one 32-bit status with the values above, 0 or a negative errno, in a
 * completion record or in the res of the io_uring completion.
 *
 * @argsz: The caller's sizeof(struct tenstorrent_dma_transfer), as for DMA_ENABLE.
 * @flags: Reserved for future use, must be 0.
 * @direction: TENSTORRENT_DMA_HOST_TO_DEVICE. TENSTORRENT_DMA_DEVICE_TO_HOST fails
 *             with -EOPNOTSUPP.
 * @count: Number of descriptors, 1 to TENSTORRENT_DMA_MAX_DESCS.
 * @descs: User pointer to an array of @count struct tenstorrent_dma_desc.
 * @error_index: Out only. Written only with -EINVAL, see above.
 * @reserved: Must be 0.
 */
struct tenstorrent_dma_transfer {
	__u32 argsz;
	__u32 flags;
	__u32 direction;
	__u32 count;
	__u64 descs;
	__u32 error_index;
	__u32 reserved;
};

#endif
