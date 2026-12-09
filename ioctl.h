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

// Development-only ioctls are numbered from 0x80. Their ABI is unstable: they
// may change or disappear in any release.
#define TENSTORRENT_IOCTL_DEV_STAGE_BUNDLE	_IO(TENSTORRENT_IOCTL_MAGIC, 0x80)
#define TENSTORRENT_IOCTL_NOC_BLOCK_IO		_IO(TENSTORRENT_IOCTL_MAGIC, 0x81)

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
	// Per-window transaction attributes. Only Keraunos carries these today; an
	// architecture whose windows have nowhere to put them ignores them, the
	// same way Wormhole ignores static_vc.
	//
	// @noncacheable: 1 drives AxCACHE to 0 instead of 0xF, marking accesses
	//                through the window non-cacheable.
	__u8 noncacheable;
	__u8 reserved0[2];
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
 * @addr.
 *
 * On Keraunos, @addr is a flat 52-bit system physical address and @x, @y, and
 * @noc are unused and must be 0. Setting TENSTORRENT_NOC_FLAG_KLA instead
 * interprets @addr as a Keraunos-local address and accesses it through a SYSIN0
 * TLB aperture. Wormhole and Blackhole reject this flag.
 *
 * The KMD cannot validate that @addr refers to anything meaningful; it only
 * enforces that @addr is naturally aligned to @width.
 *
 * @argsz: Must be sizeof(struct tenstorrent_noc_io).
 * @flags: Zero or TENSTORRENT_NOC_FLAG_KLA.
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
#define TENSTORRENT_NOC_FLAG_KLA	(1 << 0)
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
 * TENSTORRENT_IOCTL_DEV_STAGE_BUNDLE - Stage a firmware bundle (development)
 *
 * Development-only, unstable ABI; requires CAP_SYS_ADMIN. Keraunos only.
 *
 * Runs the host side of the Grendel Boot Specification §6.6 bundle-staging
 * handshake once, synchronously, with a caller-supplied bundle:
 *
 *   1. Wait for K-SMC scratch[12] to show WAIT_FOR_BUNDLE.
 *   2. Copy @size bytes from @data into the fixed K-SMC SRAM staging window.
 *   3. Flush the copy, then write BUNDLE_STAGED, keeping HOST_BUNDLE_SEQ.
 *   4. With TENSTORRENT_STAGE_BUNDLE_FAKE_SEP_VALIDATION: wait for
 *      BUNDLE_READY_FOR_VALIDATION in scratch[10] and set BUNDLE_VALIDATED
 *      on K-SEP's behalf, for targets without a SEP (ttsim).
 *   5. Unless TENSTORRENT_STAGE_BUNDLE_NO_WAIT is set: wait for scratch[12]
 *      to leave BUNDLE_STAGED.
 *
 * The bundle is opaque to the driver: a complete Manifest + Payload image,
 * laid out as it should appear at the start of the staging window.
 *
 * Long term the driver stages bundles itself with request_firmware(); this
 * ioctl exists so arbitrary bundles can be loaded during bring-up.
 *
 * @argsz: Must be sizeof(struct tenstorrent_stage_bundle).
 * @flags: Zero or more TENSTORRENT_STAGE_BUNDLE_* flags.
 * @seq: Expected HOST_BUNDLE_SEQ (0 = BUN2, 1 = BUN3 on MK). A mismatch is
 *       logged but not fatal, because current firmware never sets the field.
 * @timeout_ms: Overall deadline for all waits; 0 selects the default (60s).
 * @data: Userspace address of the bundle.
 * @size: Bundle length in bytes; nonzero, a multiple of 8, and no larger than
 *        the staging window.
 * @boot_state: Out: the last scratch[12] value the driver read, also on error.
 * @reserved0: Must be 0.
 *
 * Returns 0 on success, -ETIMEDOUT if the deadline passed, -EINTR if
 * interrupted by a signal, -EIO if firmware reported BOOT_ERROR, or -ENODEV
 * if the device went away.
 */
struct tenstorrent_stage_bundle {
	__u32 argsz;
	__u32 flags;
#define TENSTORRENT_STAGE_BUNDLE_FAKE_SEP_VALIDATION	(1 << 0)
#define TENSTORRENT_STAGE_BUNDLE_NO_WAIT		(1 << 1)
	__u32 seq;
	__u32 timeout_ms;
	__u64 data;
	__u64 size;
	__u32 boot_state;
	__u32 reserved0;
};

/**
 * TENSTORRENT_IOCTL_NOC_BLOCK_IO - Move a block of data between a user buffer
 *                                  and a device address with the DMA engine
 *
 * Development-only, unstable ABI; requires CAP_SYS_ADMIN. Keraunos only.
 *
 * Pins @user_addr..@user_addr+@len for the duration of the call, then moves the
 * data with the endpoint's PCIe DMA engine (one fixed channel, see the
 * keraunos_hdma_channel module parameter) and returns when it has finished or
 * failed. Like NOC_READ and NOC_WRITE, @addr is a flat 52-bit system physical
 * address and the KMD cannot tell whether it names anything meaningful: an
 * access to an unmapped or unclocked address can fail the transfer or hang the
 * SoC.
 *
 * Only one block transfer runs at a time per device; concurrent callers wait.
 * If the engine does not stop after a timeout, the driver deliberately leaks the
 * pinned pages (so a still-running engine cannot write freed memory), fails this
 * and later calls with -EBUSY, and clears the condition on device reset.
 *
 * @argsz: Must be sizeof(struct tenstorrent_noc_block_io).
 * @flags: Exactly one of TENSTORRENT_NOC_BLOCK_IO_READ (device to user buffer)
 *         or TENSTORRENT_NOC_BLOCK_IO_WRITE (user buffer to device).
 * @user_addr: Userspace buffer; must be a multiple of 8.
 * @addr: Device system physical address; must be a multiple of 8.
 * @len: Length in bytes; nonzero, a multiple of 8, at most 64 MiB.
 * @timeout_ms: Deadline for each engine transfer, not for the call: the driver
 *              splits a request (at 4 MiB, at 16 MiB device address boundaries
 *              and wherever the buffer is not contiguous for the device) and
 *              each piece gets the full time. 0 selects the default
 *              (2000 ms); at most 600000. The default suits silicon: on an
 *              emulator one 64 KiB piece can already take longer.
 * @reserved0: Must be 0.
 * @bytes_done: Out: bytes completed, also on error.
 *
 * Returns 0 on success, -EPERM without CAP_SYS_ADMIN, -EOPNOTSUPP if the device
 * has no DMA engine or cannot do DMA, -EINVAL for bad arguments, -EFAULT for a
 * bad user buffer, -ENODEV if the device went away, -EINTR if a signal arrived
 * while waiting for another caller's transfer (nothing was moved), -EIO if the
 * engine reported an error, -ETIMEDOUT if a deadline passed, or -EBUSY as above.
 */
struct tenstorrent_noc_block_io {
	__u32 argsz;
	__u32 flags;
#define TENSTORRENT_NOC_BLOCK_IO_READ	(1 << 0)
#define TENSTORRENT_NOC_BLOCK_IO_WRITE	(1 << 1)
	__u64 user_addr;
	__u64 addr;
	__u64 len;
	__u32 timeout_ms;
	__u32 reserved0;
	__u64 bytes_done;
};

#endif
