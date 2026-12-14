// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/scatterlist.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "keraunos.h"
#include "module.h"
#include "sg_helpers.h"
#include "tlb.h"

// --- TLBAppIn0 (BAR0) geometry ----------------------------------------------
// 256 entries, each a 16MB window: BAR0 offset = (entry << 24) | within.
#define APPIN0_WINDOW_SHIFT	24
#define APPIN0_WINDOW_SIZE	(1u << APPIN0_WINDOW_SHIFT)	// 16MB
#define APPIN0_WINDOW_MASK	(APPIN0_WINDOW_SIZE - 1)
#define APPIN0_ENTRIES_PER_BANK	64
#define APPIN0_ENTRY_COUNT	256

// The inbound TLB target-address field is 52 bits wide.
#define KERAUNOS_TLB_ADDRESS_SIZE	(1ULL << 52)

// Entries 0-163 are statically programmed by emulation/FW bring-up
// (Tensix/Mimir/Keraunos config). 164-255 are genuinely free in every code
// path, so claim the first free one for the kernel's scalar access window and
// hand the rest to userspace through the TLB allocator.
#define APPIN0_FIRST_FREE_ENTRY	164
#define KERNEL_APPIN0_ENTRY	APPIN0_FIRST_FREE_ENTRY
// The block IO DMA engine reaches device memory through its own entry: a
// transfer lasts far longer than the scalar path's spinlocked access.
#define KERNEL_DMA_APPIN0_ENTRY	(APPIN0_FIRST_FREE_ENTRY + 1)
#define KERNEL_RESERVED_APPIN0_ENTRIES	(APPIN0_FIRST_FREE_ENTRY + 2)

// --- TLBSysIn0 (BAR2) bootstrap ---------------------------------------------
// BAR2 offset = (sysin0_entry << 14) | within_16KB_window. Bring-up programs
// SysIn0[2] -> 0x1804_4000, the base of the four APPIN0 config banks, so a
// write into that window reaches any AppIn0 entry's config registers.
#define SYSIN0_WINDOW_SHIFT	KERAUNOS_SYSIN0_WINDOW_SHIFT
#define SYSIN0_WINDOW_SIZE	KERAUNOS_SYSIN0_WINDOW_SIZE
#define SYSIN0_WINDOW_MASK	(SYSIN0_WINDOW_SIZE - 1)
#define SYSIN0_TLBCFG_ENTRY	1
#define SYSIN0_APPIN0_ENTRY	2
#define KERNEL_SYSIN0_ENTRY	13
// Aperture onto the PCIe DMA engine registers for block IO. Bring-up leaves
// this entry alone, and it is below the write-combining entries that staging
// owns; it is programmed on every block IO call.
#define KERNEL_DMA_SYSIN0_ENTRY	14
#define TLBCFG_SYSIN0_OFFSET	0x3000
#define APPIN0_BANK_STRIDE	0x1000	// distance between APPIN00..APPIN03 banks
#define TLB_CFG_ENTRY_SIZE	0x40	// 64 bytes per TLB config entry
#define TLB_CFG_ADDR_OFFSET	0x00	// qword: target_addr | valid
// attr_p0..p7: a 256-bit user-bit field, eight 32-bit words. The inbound APP
// path passes attr[4:0] on as the AXI cache and user bits of the access:
// attr[4] drives AxCACHE to 0x0 rather than 0xF, and attr[3:0] is the AxQOS
// id. Only attr[4] is exposed; the QoS id is left 0 until something above
// the driver needs it and its meaning is confirmed. The rest of the field is
// carried by the entry and ignored here.
//
// tt_pcie's inbound_tlbapp names these no_cacheable and qosid, and ttsim's
// Keraunos model reads them the same way. An earlier reading of the field as
// the NOC's 9-bit security header (cce_cmd_snoop plus sec_group_id) never
// explained why the same bit forces AxCACHE to 0; this one does.
#define TLB_CFG_ATTR_OFFSET	0x20
#define TLB_CFG_ATTR_WORDS	8
#define TLB_ATTR_NONCACHEABLE	BIT(4)
#define TLB_CFG_VALID		0x1

// BAR2 offset of the config qword for AppIn0 entry, reached via SysIn0[2].
static u32 keraunos_appin0_cfg_offset(u32 entry)
{
	u32 bank = entry / APPIN0_ENTRIES_PER_BANK;
	u32 idx = entry % APPIN0_ENTRIES_PER_BANK;

	return (SYSIN0_APPIN0_ENTRY << SYSIN0_WINDOW_SHIFT)
	       + bank * APPIN0_BANK_STRIDE
	       + idx * TLB_CFG_ENTRY_SIZE;
}

// SysIn0[1] exposes the first 16KB of TLBCFG, including all SysIn0 entries.
static u32 keraunos_sysin0_cfg_offset(u32 entry)
{
	return (SYSIN0_TLBCFG_ENTRY << SYSIN0_WINDOW_SHIFT)
	       + TLBCFG_SYSIN0_OFFSET + entry * TLB_CFG_ENTRY_SIZE;
}

// iomem base of SysIn0 entry's 16KB BAR2 window. Windows at or above
// KERAUNOS_BAR2_WC_FIRST_ENTRY come from the write-combining mapping; the
// rest from the uncached one. NULL if the relevant mapping is absent.
static u8 __iomem *keraunos_sysin0_window(struct keraunos_device *kd, u32 entry)
{
	u32 off = entry << SYSIN0_WINDOW_SHIFT;

	if (entry >= KERAUNOS_BAR2_WC_FIRST_ENTRY)
		return kd->bar2_wc ? kd->bar2_wc + (off - KERAUNOS_BAR2_WC_OFFSET) : NULL;

	return kd->bar2 ? kd->bar2 + off : NULL;
}

// Keraunos uses a flat SPA rather than NOC coordinates. Validate both the
// generic NOC request fields and the Keraunos address range.
static int keraunos_check_access(struct keraunos_device *kd, u32 x, u32 y, u64 addr, u32 width, int noc)
{
	if (x != 0 || y != 0 || noc != 0)
		return -EINVAL;

	if (width != 1 && width != 2 && width != 4 && width != 8)
		return -EINVAL;

	if (addr & (width - 1))
		return -EINVAL;

	if (addr > KERAUNOS_TLB_ADDRESS_SIZE - width)
		return -EINVAL;

	if (!kd->bar0_kernel_tlb || !kd->bar2)
		return -ENODEV;		// kernel TLB window unavailable

	return 0;
}

static int keraunos_check_kla_access(struct keraunos_device *kd, u64 addr, u32 width)
{
	if (width != 1 && width != 2 && width != 4 && width != 8)
		return -EINVAL;

	if (addr & (width - 1))
		return -EINVAL;

	if (addr > KERAUNOS_TLB_ADDRESS_SIZE - width)
		return -EINVAL;

	if (!kd->bar2)
		return -ENODEV;

	return 0;
}

// Write one inbound TLB config entry in 32-bit pieces: libttsim's Keraunos
// model rejects 64-bit accesses to TLB config. The high address word goes
// first so the entry never turns valid with a stale upper address.
static void keraunos_write_tlb_cfg(u8 __iomem *cfg, u64 aligned, u32 attr)
{
	unsigned int i;

	writel(upper_32_bits(aligned), cfg + TLB_CFG_ADDR_OFFSET + 4);
	writel(lower_32_bits(aligned) | TLB_CFG_VALID, cfg + TLB_CFG_ADDR_OFFSET);

	// All eight words, not just the one that carries anything: an entry handed
	// back to the pool and reused must not inherit the last owner's attributes.
	writel(attr, cfg + TLB_CFG_ATTR_OFFSET);
	for (i = 1; i < TLB_CFG_ATTR_WORDS; i++)
		writel(0, cfg + TLB_CFG_ATTR_OFFSET + i * sizeof(u32));

	(void)readl(cfg + TLB_CFG_ADDR_OFFSET);
}

// Point an AppIn0 entry at addr's 16MB window. The caller owns the entry and
// must serialize programming against data-side accesses through that aperture.
static void keraunos_program_appin0(struct keraunos_device *kd, u32 entry, u64 addr, u32 attr)
{
	u64 aligned = addr & ~(u64)APPIN0_WINDOW_MASK;

	keraunos_write_tlb_cfg(kd->bar2 + keraunos_appin0_cfg_offset(entry), aligned, attr);
}

// Point a SysIn0 entry at addr's 16KB KLA window. The caller owns the entry
// and must serialize programming against data-side accesses through it.
static void keraunos_program_sysin0(struct keraunos_device *kd, u32 entry, u64 addr)
{
	u64 aligned = addr & ~(u64)SYSIN0_WINDOW_MASK;

	keraunos_write_tlb_cfg(kd->bar2 + keraunos_sysin0_cfg_offset(entry), aligned, 0);
}

// Point the reserved kernel entry at addr and return its BAR0 iomem address.
// Caller must hold kernel_tlb_lock.
static u8 __iomem *keraunos_program_window(struct keraunos_device *kd, u64 addr)
{
	keraunos_program_appin0(kd, KERNEL_APPIN0_ENTRY, addr, 0);
	return kd->bar0_kernel_tlb + (addr & APPIN0_WINDOW_MASK);
}

// Point the reserved kernel SysIn0 entry at addr and return its BAR2 address.
// Caller must hold kernel_tlb_lock.
static u8 __iomem *keraunos_program_kla_window(struct keraunos_device *kd, u64 addr)
{
	keraunos_program_sysin0(kd, KERNEL_SYSIN0_ENTRY, addr);
	return keraunos_sysin0_window(kd, KERNEL_SYSIN0_ENTRY)
	       + (addr & SYSIN0_WINDOW_MASK);
}

// Kernel-mediated scalar read of an arbitrary system physical address.
static int keraunos_noc_read(struct tenstorrent_device *tt_dev, u32 x, u32 y,
			     u64 addr, void *value, u32 width, int noc)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u8 __iomem *win;
	int ret = keraunos_check_access(kd, x, y, addr, width, noc);

	if (ret)
		return ret;

	spin_lock(&kd->kernel_tlb_lock);
	win = keraunos_program_window(kd, addr);

	switch (width) {
	case 1: *(u8 *)value = ioread8(win); break;
	case 2: *(u16 *)value = ioread16(win); break;
	case 4: *(u32 *)value = ioread32(win); break;
	case 8: *(u64 *)value = ioread64(win); break;
	}

	spin_unlock(&kd->kernel_tlb_lock);

	return 0;
}

// Kernel-mediated scalar write to an arbitrary system physical address.
static int keraunos_noc_write(struct tenstorrent_device *tt_dev, u32 x, u32 y,
			      u64 addr, const void *value, u32 width, int noc)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u8 __iomem *win;
	int ret = keraunos_check_access(kd, x, y, addr, width, noc);

	if (ret)
		return ret;

	spin_lock(&kd->kernel_tlb_lock);
	win = keraunos_program_window(kd, addr);

	switch (width) {
	case 1: iowrite8(*(const u8 *)value, win); break;
	case 2: iowrite16(*(const u16 *)value, win); break;
	case 4: iowrite32(*(const u32 *)value, win); break;
	case 8: iowrite64(*(const u64 *)value, win); break;
	}

	spin_unlock(&kd->kernel_tlb_lock);

	return 0;
}

static int keraunos_kla_read(struct tenstorrent_device *tt_dev, u64 addr, void *value, u32 width)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u8 __iomem *win;
	int ret = keraunos_check_kla_access(kd, addr, width);

	if (ret)
		return ret;

	spin_lock(&kd->kernel_tlb_lock);
	win = keraunos_program_kla_window(kd, addr);

	switch (width) {
	case 1:
		*(u8 *)value = ioread8(win);
		break;
	case 2:
		*(u16 *)value = ioread16(win);
		break;
	case 4:
		*(u32 *)value = ioread32(win);
		break;
	case 8:
		*(u64 *)value = ioread64(win);
		break;
	}

	spin_unlock(&kd->kernel_tlb_lock);

	return 0;
}

static int keraunos_kla_write(struct tenstorrent_device *tt_dev, u64 addr,
			      const void *value, u32 width)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u8 __iomem *win;
	int ret = keraunos_check_kla_access(kd, addr, width);

	if (ret)
		return ret;

	spin_lock(&kd->kernel_tlb_lock);
	win = keraunos_program_kla_window(kd, addr);

	switch (width) {
	case 1:
		iowrite8(*(const u8 *)value, win);
		break;
	case 2:
		iowrite16(*(const u16 *)value, win);
		break;
	case 4:
		iowrite32(*(const u32 *)value, win);
		break;
	case 8:
		iowrite64(*(const u64 *)value, win);
		break;
	}

	spin_unlock(&kd->kernel_tlb_lock);

	return 0;
}

// --- TLB window pool --------------------------------------------------------
// Userspace owns AppIn0 entries of its own through ALLOCATE_TLB/CONFIGURE_TLB
// and reaches them by mmap()ing the matching 16MB slice of BAR0, so a transfer
// is built out of loads and stores rather than a driver round trip per access.

static int keraunos_describe_tlb(struct tenstorrent_device *tt_dev, int tlb,
				 struct tlb_descriptor *desc)
{
	if (tlb < 0 || (u32)tlb >= tt_dev->tlb_counts[0])
		return -EINVAL;

	desc->bar = 0;
	desc->size = APPIN0_WINDOW_SIZE;
	desc->bar_offset = (unsigned long)tlb << APPIN0_WINDOW_SHIFT;

	return 0;
}

// Wormhole and Blackhole encode a NOC endpoint in the TLB entry itself; an
// AppIn0 entry instead holds a system physical address that the ATT routes. The
// address carries its own target, so no coordinate is accepted here either --
// the same contract keraunos_check_access() applies to the scalar path.
static int keraunos_configure_tlb(struct tenstorrent_device *tt_dev, int tlb,
				  struct tenstorrent_noc_tlb_config *config)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u32 attr;

	if (tlb < 0 || (u32)tlb >= tt_dev->tlb_counts[0])
		return -EINVAL;

	// A Keraunos entry is a target address plus an attribute field that reaches
	// only the AXI cache and user bits: it has no coordinate, no multicast group, no
	// NOC selector, no ordering and no virtual channel. Those fields are ignored
	// here, the same way Wormhole ignores static_vc and Blackhole ignores what its
	// register has no room for -- userspace is what knows which of them a given
	// architecture can honour.

	if (config->noncacheable > 1 || config->reserved0[0] || config->reserved0[1])
		return -EINVAL;

	// Not possible to program a 16MB window that doesn't start on a 16MB
	// boundary. keraunos_program_appin0() masks the address down because the
	// scalar path adds the offset back; here the caller keeps the remainder,
	// so a misaligned window would silently move the target instead.
	if (config->addr & APPIN0_WINDOW_MASK)
		return -EINVAL;

	if (config->addr > KERAUNOS_TLB_ADDRESS_SIZE - APPIN0_WINDOW_SIZE)
		return -EINVAL;

	// Reprogramming reaches the config banks through the BAR2 control plane.
	if (!kd->bar2)
		return -ENODEV;

	attr = config->noncacheable ? TLB_ATTR_NONCACHEABLE : 0;

	// The owning fd holds this entry exclusively (tt_dev->tlbs) and is the
	// only thing accessing its BAR0 window, so unlike the kernel's shared
	// entry there is nothing here to serialize against.
	keraunos_program_appin0(kd, tlb, config->addr, attr);

	return 0;
}

static bool keraunos_init(struct tenstorrent_device *tt_dev)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;
	resource_size_t bar0_len = pci_resource_len(pdev, 0);
	resource_size_t bar2_len = pci_resource_len(pdev, 2);
	unsigned long window_off = (unsigned long)KERNEL_APPIN0_ENTRY << APPIN0_WINDOW_SHIFT;
	u32 usable_windows;

	// The UC and WC halves of BAR2 must not share a page (see keraunos.h),
	// and the kernel's scalar KLA aperture must live in the UC half.
	BUILD_BUG_ON(!IS_ALIGNED(KERAUNOS_BAR2_WC_OFFSET, PAGE_SIZE));
	BUILD_BUG_ON(KERNEL_SYSIN0_ENTRY >= KERAUNOS_BAR2_WC_FIRST_ENTRY);
	// So must the DMA engine's register aperture: keraunos_noc_block_io()
	// only checks that the uncached mapping exists.
	BUILD_BUG_ON(KERNEL_DMA_SYSIN0_ENTRY >= KERAUNOS_BAR2_WC_FIRST_ENTRY);

	dev_info(&pdev->dev, "Keraunos init_device\n");

	spin_lock_init(&kd->kernel_tlb_lock);
	mutex_init(&kd->staging_mutex);
	mutex_init(&kd->dma_mutex);

	// Map BAR2 (control plane) in two pieces: the uncached low part, through
	// which we reprogram TLB config via SysIn0, and the write-combining top
	// windows reserved for bulk kernel transfers.
	if (bar2_len >= KERAUNOS_BAR2_SIZE) {
		kd->bar2 = pci_iomap_range(pdev, 2, 0, KERAUNOS_BAR2_WC_OFFSET);
		if (!kd->bar2)
			dev_warn(&pdev->dev, "Keraunos: BAR2 iomap failed; NOC access disabled\n");

		kd->bar2_wc = pci_iomap_wc_range(pdev, 2, KERAUNOS_BAR2_WC_OFFSET, KERAUNOS_BAR2_WC_SIZE);
		if (!kd->bar2_wc)
			dev_warn(&pdev->dev, "Keraunos: BAR2 WC iomap failed; WC aperture unavailable\n");
	} else {
		dev_warn(&pdev->dev,
			 "Keraunos: BAR2 (0x%llx) smaller than SysIn0 (0x%x); NOC access disabled\n",
			 (unsigned long long)bar2_len, KERAUNOS_BAR2_SIZE);
	}

	// Map just the 16MB BAR0 window owned by our reserved AppIn0 entry.
	if (window_off + APPIN0_WINDOW_SIZE <= bar0_len) {
		kd->bar0_kernel_tlb = pci_iomap_range(pdev, 0, window_off, APPIN0_WINDOW_SIZE);
		if (!kd->bar0_kernel_tlb)
			dev_warn(&pdev->dev, "Keraunos: BAR0 kernel TLB window iomap failed; NOC access disabled\n");
	} else {
		dev_warn(&pdev->dev,
			 "Keraunos: BAR0 (0x%llx) too small for AppIn0 entry %u window; NOC access disabled\n",
			 (unsigned long long)bar0_len, KERNEL_APPIN0_ENTRY);
	}

	// Only the windows BAR0 actually exposes can be handed out; a short BAR0
	// just yields fewer of them.
	usable_windows = min_t(u64, bar0_len >> APPIN0_WINDOW_SHIFT, APPIN0_ENTRY_COUNT);
	tt_dev->tlb_counts[0] = usable_windows;

	// Reserve bring-up's static entries along with the kernel's own scalar
	// window, so the TLB allocator never hands any of them to userspace.
	bitmap_set(tt_dev->tlbs, 0, KERNEL_RESERVED_APPIN0_ENTRIES);

	if (usable_windows > KERNEL_RESERVED_APPIN0_ENTRIES)
		dev_info(&pdev->dev, "Keraunos: %u TLB windows for userspace\n",
			 usable_windows - KERNEL_RESERVED_APPIN0_ENTRIES);
	else
		dev_warn(&pdev->dev,
			 "Keraunos: BAR0 (0x%llx) exposes no TLB windows past bring-up's\n",
			 (unsigned long long)bar0_len);

	return true;
}

static void keraunos_log_boot_state(struct tenstorrent_device *tt_dev);

static bool keraunos_init_hardware(struct tenstorrent_device *tt_dev)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);

	keraunos_log_boot_state(tt_dev);
	// A reset puts the DMA engine back in its power-on state.
	kd->hdma_wedged = false;
	return true;
}

// --- SMC host-visible boot state --------------------------------------------

// Read K-SMC scratch[12], the host-visible boot state word. Raw; callers
// decode with the KERAUNOS_BOOT_* masks. Fails if BAR2 is unmapped.
static int keraunos_read_boot_state(struct keraunos_device *kd, u32 *word)
{
	return keraunos_kla_read(&kd->tt, KERAUNOS_SMC_BOOT_STATE_KLA, word, sizeof(*word));
}

// Raw hex on purpose: the field layout is the boot spec's ABI, not ours, and
// it is still moving pre-silicon. Decode in userspace.
static ssize_t boot_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u32 word;
	ssize_t ret;

	// The group outlives the detach and spans resets; serialize against
	// both the remove handler and the reset window.
	down_read(&tt_dev->reset_rwsem);
	if (tt_dev->detached)
		ret = -ENODEV;
	else if (tt_dev->needs_hw_init)
		ret = -ENODATA;
	else
		ret = keraunos_read_boot_state(kd, &word);
	up_read(&tt_dev->reset_rwsem);
	if (ret)
		return ret;

	return scnprintf(buf, PAGE_SIZE, "0x%08x\n", word);
}
static DEVICE_ATTR_RO(boot_state);

static struct attribute *keraunos_boot_attrs[] = {
	&dev_attr_boot_state.attr,
	NULL,
};

// Unnamed: attributes appear directly in the device's sysfs directory.
static const struct attribute_group keraunos_boot_group = {
	.attrs = keraunos_boot_attrs,
};

static const struct attribute_group *keraunos_dev_groups[] = {
	&keraunos_boot_group,
	NULL,
};

// --- Host bundle staging (Grendel Boot Specification §6.6) ------------------
//
// TODO: this is the development ioctl's engine. Long term the same sequence
// runs from an async worker at probe, fed by request_firmware_nowait()
// (boot spec §8.4), walking HOST_BUNDLE_SEQ 0, 1, ... until SIP_READY.

#define STAGING_POLL_MS			10
#define STAGING_DEFAULT_TIMEOUT_MS	60000

static u32 boot_state_of(u32 word)
{
	return word & KERAUNOS_BOOT_STATE_MASK;
}

static u32 boot_seq_of(u32 word)
{
	return (word & KERAUNOS_BOOT_BUNDLE_SEQ_MASK) >> KERAUNOS_BOOT_BUNDLE_SEQ_SHIFT;
}

// Poll the KLA word at addr until (word & mask) == want, or with !equal until
// it differs. *word receives the last value read. Fails early if scratch[12]
// reports BOOT_ERROR.
static int keraunos_poll_kla(struct keraunos_device *kd, u64 addr, u32 mask, u32 want,
			     bool equal, unsigned long deadline, u32 *word)
{
	for (;;) {
		int ret = keraunos_kla_read(&kd->tt, addr, word, sizeof(*word));

		if (ret)
			return ret;
		if (addr == KERAUNOS_SMC_BOOT_STATE_KLA &&
		    boot_state_of(*word) == KERAUNOS_BOOT_ERROR)
			return -EIO;
		if (((*word & mask) == want) == equal)
			return 0;
		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
		if (msleep_interruptible(STAGING_POLL_MS))
			return -EINTR;
	}
}

// Wait for posted writes through the WC aperture to reach the device: wmb()
// drains the CPU's combining buffers, and a config read, which is
// non-posted, cannot complete ahead of the writes before it. Config space
// rather than a BAR read because it is safe if the device is going away.
static int keraunos_flush_wc(struct keraunos_device *kd)
{
	u16 vendor_id;

	wmb();
	if (pci_read_config_word(kd->tt.pdev, PCI_VENDOR_ID, &vendor_id) || vendor_id == U16_MAX)
		return -ENODEV;

	return 0;
}

// Copy len bytes from userspace to KLA addr through the WC SysIn0 entries,
// one KERAUNOS_BAR2_WC_SIZE span at a time. Caller holds staging_mutex.
//
// TODO: DMA. CPU copies through a 64KB aperture are the simple first cut;
// this is the only function that needs to change for another transport.
static int keraunos_copy_to_kla(struct keraunos_device *kd, u64 addr,
				const u8 __user *src, size_t len, void *bounce)
{
	while (len) {
		u64 base = addr & ~(u64)SYSIN0_WINDOW_MASK;
		u32 off = addr - base;
		size_t chunk = min_t(size_t, len, KERAUNOS_BAR2_WC_SIZE - off);
		u32 i;
		int ret;

		if (copy_from_user(bounce, src, chunk))
			return -EFAULT;

		// The WC entries are adjacent in BAR2, so pointing them at
		// adjacent 16KB targets gives one contiguous 64KB aperture. Each
		// config write ends in a read-back, so the new targets are in
		// place before any data goes through them.
		for (i = 0; i < KERAUNOS_BAR2_WC_ENTRIES; i++)
			keraunos_program_sysin0(kd, KERAUNOS_BAR2_WC_FIRST_ENTRY + i,
						base + (u64)i * SYSIN0_WINDOW_SIZE);

		// 64-bit stores: SMC SRAM takes them, and fixed-width writes
		// avoid the byte/halfword tails memcpy_toio() may emit.
		__iowrite64_copy(kd->bar2_wc + off, bounce, chunk / 8);

		// Drain before the entries are retargeted or released.
		ret = keraunos_flush_wc(kd);
		if (ret)
			return ret;

		addr += chunk;
		src += chunk;
		len -= chunk;
	}

	return 0;
}

static int keraunos_stage_bundle_locked(struct keraunos_device *kd,
					struct tenstorrent_stage_bundle *args, void *bounce)
{
	struct device *dev = &kd->tt.pdev->dev;
	u32 timeout_ms = args->timeout_ms ?: STAGING_DEFAULT_TIMEOUT_MS;
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	u32 word;
	u32 val;
	int ret;

	// 1. Firmware opens the window.
	ret = keraunos_poll_kla(kd, KERAUNOS_SMC_BOOT_STATE_KLA, KERAUNOS_BOOT_STATE_MASK,
				KERAUNOS_BOOT_WAIT_FOR_BUNDLE, true, deadline, &word);
	args->boot_state = word;
	if (ret)
		return ret;

	// TODO: enforce once firmware sets HOST_BUNDLE_SEQ; today every bundle
	// arrives with seq 0.
	if (boot_seq_of(word) != args->seq)
		dev_info(dev, "Keraunos: staging bundle seq %u but firmware shows seq %u\n",
			 args->seq, boot_seq_of(word));

	// 2. Copy, flushed by keraunos_copy_to_kla() before it returns.
	ret = keraunos_copy_to_kla(kd, KERAUNOS_SMC_STAGING_KLA,
				   u64_to_user_ptr(args->data), args->size, bounce);
	if (ret)
		return ret;

	// 3. The one value the producer writes. HOST_BUNDLE_SEQ stays as
	// firmware set it; BOOT_ERROR_CODE is meaningless outside BOOT_ERROR.
	word &= ~(KERAUNOS_BOOT_STATE_MASK | KERAUNOS_BOOT_ERROR_CODE_MASK);
	word |= KERAUNOS_BOOT_BUNDLE_STAGED;
	ret = keraunos_kla_write(&kd->tt, KERAUNOS_SMC_BOOT_STATE_KLA, &word, sizeof(word));
	if (ret)
		return ret;
	args->boot_state = word;

	dev_info(dev, "Keraunos: staged %llu byte bundle (seq %u)\n", args->size, boot_seq_of(word));

	// 4. Development: no K-SEP to validate the bundle, so stand in for it.
	if (args->flags & TENSTORRENT_STAGE_BUNDLE_FAKE_SEP_VALIDATION) {
		ret = keraunos_poll_kla(kd, KERAUNOS_SMC_BUNDLE_VALIDATION_KLA,
					KERAUNOS_BUNDLE_READY_FOR_VALIDATION,
					KERAUNOS_BUNDLE_READY_FOR_VALIDATION, true, deadline, &val);
		if (ret)
			goto out;

		val |= KERAUNOS_BUNDLE_VALIDATED;
		ret = keraunos_kla_write(&kd->tt, KERAUNOS_SMC_BUNDLE_VALIDATION_KLA, &val, sizeof(val));
		if (ret)
			goto out;
	}

	// 5. Consumer takes the bundle. Wait for any move off BUNDLE_STAGED:
	// CONSUMED can be brief, and the next WAIT_FOR_BUNDLE or SIP_READY
	// also means the bundle was taken.
	// TODO: drop NO_WAIT once firmware writes BUNDLE_CONSUMED for every
	// bundle; K-BL1 currently jumps to MIS without doing so for BUN3.
	if (!(args->flags & TENSTORRENT_STAGE_BUNDLE_NO_WAIT)) {
		ret = keraunos_poll_kla(kd, KERAUNOS_SMC_BOOT_STATE_KLA, KERAUNOS_BOOT_STATE_MASK,
					KERAUNOS_BOOT_BUNDLE_STAGED, false, deadline, &word);
		args->boot_state = word;
		return ret;
	}

out:
	if (keraunos_kla_read(&kd->tt, KERAUNOS_SMC_BOOT_STATE_KLA, &word, sizeof(word)) == 0)
		args->boot_state = word;

	return ret;
}

static int keraunos_stage_bundle(struct tenstorrent_device *tt_dev, struct tenstorrent_stage_bundle *args)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	void *bounce;
	int ret;

	if (!kd->bar2 || !kd->bar2_wc)
		return -ENODEV;

	if (args->size == 0 || args->size % 8 || args->size > KERAUNOS_SMC_STAGING_SIZE)
		return -EINVAL;

	bounce = kvmalloc(KERAUNOS_BAR2_WC_SIZE, GFP_KERNEL);
	if (!bounce)
		return -ENOMEM;

	// TODO: this holds reset_rwsem (shared) across firmware waits of up to
	// timeout_ms, so a device reset waits for staging to finish.
	ret = mutex_lock_interruptible(&kd->staging_mutex);
	if (!ret) {
		ret = keraunos_stage_bundle_locked(kd, args, bounce);
		mutex_unlock(&kd->staging_mutex);
	}

	kvfree(bounce);
	return ret;
}

// Log the boot state word; called whenever the hardware is (re)initialized.
static void keraunos_log_boot_state(struct tenstorrent_device *tt_dev)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	u32 word;
	int r;

	r = keraunos_read_boot_state(kd, &word);
	if (r)
		dev_info(&tt_dev->pdev->dev, "Keraunos: SMC boot state unreadable: %d\n", r);
	else
		dev_info(&tt_dev->pdev->dev, "Keraunos: SMC boot state 0x%08x (state %u, bundle seq %u)\n",
			 word, word & KERAUNOS_BOOT_STATE_MASK,
			 (word & KERAUNOS_BOOT_BUNDLE_SEQ_MASK) >> KERAUNOS_BOOT_BUNDLE_SEQ_SHIFT);
}

// --- Reset --------------------------------------------------------------------
// The only reset the host can give Keraunos by itself is a PCIe function-level
// reset. It resets the endpoint function (config space, and whatever the SMC
// firmware's FLR handler quiesces before it acknowledges) and leaves the link
// up. The address translation firmware programmed (PCIE_REMAP, the TLB tables)
// is outside the function and survives: on emulation the TLB tables read back
// identical before and after an FLR. So the sequence is
//   ASIC_RESET: quiesce the function, FLR, wait for config space to answer;
//   POST_RESET: the common code restores config space from the copy saved at
//               probe, then restore_reset_state() checks the result.
// Firmware must service the FLR (write app_flr_pf_done); until it does the
// function does not answer config requests, and pcie_flr() gives up after the
// kernel's reset-ready timeout (60 s).

#define KERAUNOS_FLR_READY_TIMEOUT_MS	60000u

static void keraunos_save_reset_state(struct tenstorrent_device *tt_dev)
{
	// Nothing beyond the config space the common code saves at probe.
}

// COMMAND and the six BAR registers, as the device has them now.
static void keraunos_read_config(struct pci_dev *pdev, u16 *command, u32 bars[6])
{
	int i;

	pci_read_config_word(pdev, PCI_COMMAND, command);
	for (i = 0; i < 6; i++)
		pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0 + 4 * i, &bars[i]);
}

static bool keraunos_reset(struct tenstorrent_device *tt_dev, u32 reset_flag)
{
	struct pci_dev *pdev = tt_dev->pdev;
	struct device *dev = &pdev->dev;
	unsigned long deadline, started = jiffies;
	u16 command;
	u32 devcap, bars[6];
	int ret;

	if (reset_flag != TENSTORRENT_RESET_DEVICE_ASIC_RESET) {
		dev_err(dev, "Keraunos: reset type %u is not supported\n", reset_flag);
		return false;
	}

	pcie_capability_read_dword(pdev, PCI_EXP_DEVCAP, &devcap);
	if (!(devcap & PCI_EXP_DEVCAP_FLR)) {
		dev_err(dev, "Keraunos: the function does not advertise FLR\n");
		return false;
	}

	// Stop the function decoding memory and mastering the bus, as the PCI
	// core does before a reset, and leave the reset marker set: the FLR
	// clears COMMAND, which is how POST_RESET knows a reset happened.
	pci_write_config_word(pdev, PCI_COMMAND, PCI_COMMAND_INTX_DISABLE | PCI_COMMAND_PARITY);

	ret = pcie_flr(pdev);
	if (ret) {
		dev_err(dev, "Keraunos: FLR failed: %d (does firmware service the FLR interrupt?)\n", ret);
		return false;
	}

	// pcie_flr() does not wait when the function advertises Immediate
	// Readiness, which this one does, but the function only answers config
	// requests again once SMC firmware has serviced the FLR (1 s to 10 s
	// on emulation). Until then config reads return all-ones.
	deadline = jiffies + msecs_to_jiffies(KERAUNOS_FLR_READY_TIMEOUT_MS);
	for (;;) {
		u16 vendor;

		pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor);
		if (vendor == pdev->vendor)
			break;
		if (time_after(jiffies, deadline)) {
			dev_err(dev, "Keraunos: no config response %u ms after FLR (vendor 0x%04x); does firmware service the FLR interrupt?\n",
				KERAUNOS_FLR_READY_TIMEOUT_MS, vendor);
			return false;
		}
		msleep(20);
	}
	dev_info(dev, "Keraunos: function answered %u ms after FLR\n",
		 jiffies_to_msecs(jiffies - started));

	keraunos_read_config(pdev, &command, bars);
	dev_info(dev, "Keraunos post-FLR: COMMAND 0x%04x BAR0 0x%08x%08x BAR2 0x%08x%08x BAR4 0x%08x%08x\n",
		 command, bars[1], bars[0], bars[3], bars[2], bars[5], bars[4]);
	if (command & PCI_COMMAND_PARITY) {
		dev_err(dev, "Keraunos: FLR left COMMAND 0x%04x set (reset marker not cleared)\n", command);
		return false;
	}

	return true;
}

// Runs after the common code has restored config space. Nothing device-side
// needs putting back (see above); check that the restore took and that the
// control plane answers again.
static void keraunos_restore_reset_state(struct tenstorrent_device *tt_dev)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;
	struct device *dev = &pdev->dev;
	u16 command;
	u32 bars[6], word;
	bool ok = true;
	int i;

	keraunos_read_config(pdev, &command, bars);
	if (!(command & PCI_COMMAND_MEMORY))
		ok = false;
	for (i = 0; i < 6; i += 2) {
		u64 want = pci_bus_address(pdev, i);
		u64 have = ((u64)bars[i + 1] << 32) | (bars[i] & PCI_BASE_ADDRESS_MEM_MASK);

		if (pci_resource_len(pdev, i) && have != want)
			ok = false;
	}
	if (ok)
		dev_info(dev, "Keraunos restore: config OK (COMMAND 0x%04x)\n", command);
	else
		dev_err(dev, "Keraunos restore: config NOT restored: COMMAND 0x%04x BAR0 0x%08x%08x BAR2 0x%08x%08x BAR4 0x%08x%08x\n",
			command, bars[1], bars[0], bars[3], bars[2], bars[5], bars[4]);

	if (keraunos_read_boot_state(kd, &word) == 0 && word != 0xFFFFFFFF)
		dev_info(dev, "Keraunos: post-reset SMC boot state 0x%08x (state %u, bundle seq %u)\n",
			 word, word & KERAUNOS_BOOT_STATE_MASK,
			 (word & KERAUNOS_BOOT_BUNDLE_SEQ_MASK) >> KERAUNOS_BOOT_BUNDLE_SEQ_SHIFT);
	else
		dev_err(dev, "Keraunos: SMC boot state unreadable over BAR2 after reset\n");
}

static void keraunos_cleanup_hardware(struct tenstorrent_device *tt_dev)
{
	dev_info(&tt_dev->pdev->dev, "Keraunos cleanup_hardware (stub)\n");
}

static void keraunos_cleanup(struct tenstorrent_device *tt_dev)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);

	dev_info(&tt_dev->pdev->dev, "Keraunos cleanup_device\n");

	if (kd->bar0_kernel_tlb) {
		pci_iounmap(tt_dev->pdev, kd->bar0_kernel_tlb);
		kd->bar0_kernel_tlb = NULL;
	}
	if (kd->bar2_wc) {
		pci_iounmap(tt_dev->pdev, kd->bar2_wc);
		kd->bar2_wc = NULL;
	}
	if (kd->bar2) {
		pci_iounmap(tt_dev->pdev, kd->bar2);
		kd->bar2 = NULL;
	}
}

static int keraunos_set_power_state(struct tenstorrent_device *tt_dev,
				    struct tenstorrent_power_state *power_state)
{
	dev_info(&tt_dev->pdev->dev, "Keraunos set_power_state (stub)\n");
	return 0;
}

// --- Block IO through the PCIe DMA engine (DesignWare HDMA) -------------------
// The engine's register block is SMN/KLA 0x1843_0000 (DBI + 0x38_0000, HDMA v0
// layout). Channel n is at 0x200 * n; its read (host to device) channel is at
// +0x100 from the write (device to host) one. The engine addresses device
// memory by BAR0 offset, i.e. through the AppIn0 table, so a transfer points the
// kernel's DMA AppIn0 entry at the target window and gives the engine an offset
// into that entry's BAR0 range.
//
// Completion is polled. INT_STAT only latches STOP/ABORT when the channel's
// local interrupt enables are on, and those drive edma_int into the SMC's
// interrupt controller (a level that the SMC firmware cannot clear), so they
// are left off. Without them a finished transfer reads as: channel stopped, no
// bytes left. Stopped with bytes left for a few polls in a row is an abort.
#define HDMA_KLA		0x18430000ull
#define HDMA_CH_STRIDE		0x200u
#define HDMA_RD_OFFSET		0x100u
#define HDMA_MAX_CHANNELS	4u
#define HDMA_MAX_XFER		(4u << 20)	// the firmware's own limit; hardware limit unconfirmed

#define HDMA_CH_EN		0x00u
#define HDMA_DOORBELL		0x04u
#define HDMA_XFER_SIZE		0x1Cu
#define HDMA_SAR_LO		0x20u
#define HDMA_SAR_HI		0x24u
#define HDMA_DAR_LO		0x28u
#define HDMA_DAR_HI		0x2Cu
#define HDMA_CONTROL1		0x34u
#define HDMA_CH_STAT		0x80u
#define HDMA_INT_STAT		0x84u
#define HDMA_INT_SETUP		0x88u
#define HDMA_INT_CLEAR		0x8Cu

#define HDMA_INT_STOP		BIT(0)
#define HDMA_INT_WATERMARK	BIT(1)
#define HDMA_INT_ABORT		BIT(2)
#define HDMA_DB_START		1u
#define HDMA_DB_STOP		2u
#define HDMA_CH_STAT_MASK	3u
#define HDMA_CH_STAT_STOPPED	3u
#define HDMA_CH_STAT_ABORTED	2u

#define HDMA_ABORT_POLLS	20u	// consecutive stopped-with-bytes-left polls
#define HDMA_SPIN_POLLS		8u 	// poll without sleeping this many times
#define HDMA_STOP_WAIT_MS	100u
#define HDMA_STOP_MIN_POLLS	4u
#define BLOCK_IO_DEFAULT_TIMEOUT_MS	2000u

// Channel 3 stays clear of channel 0, which the firmware's DMA test uses.
static unsigned int keraunos_hdma_channel = 3;
module_param_named(keraunos_hdma_channel, keraunos_hdma_channel, uint, 0444);
MODULE_PARM_DESC(keraunos_hdma_channel, "Keraunos PCIe DMA engine channel used for block IO (0-3, default 3)");

// Test knob: cap one engine transfer, so that small requests exercise the
// splitting loop.
static unsigned int keraunos_hdma_max_xfer = HDMA_MAX_XFER;
module_param_named(keraunos_hdma_max_xfer, keraunos_hdma_max_xfer, uint, 0444);
MODULE_PARM_DESC(keraunos_hdma_max_xfer, "Testing only: split block IO into pieces of at most this many bytes (multiple of 8, default 4 MiB)");

// Test knob: OR this routing nibble into bits 63:60 of the engine's local
// address. Nibble 2 is reserved and makes the local access fail, which aborts
// the channel. Used only to exercise the abort path.
static unsigned int keraunos_hdma_test_nibble;
module_param_named(keraunos_hdma_test_nibble, keraunos_hdma_test_nibble, uint, 0444);
MODULE_PARM_DESC(keraunos_hdma_test_nibble, "Testing only: routing nibble ORed into the HDMA local address (default 0)");

// Registers restored after a transfer; CH_EN first so the channel is disabled
// before the rest are put back.
static const u32 hdma_saved_regs[] = {
	HDMA_CH_EN, HDMA_CONTROL1, HDMA_INT_SETUP, HDMA_XFER_SIZE,
	HDMA_SAR_LO, HDMA_SAR_HI, HDMA_DAR_LO, HDMA_DAR_HI,
};

// Not running: stopped (3) or aborted (2). The engine reports an abort in
// CH_STAT even when INT_STAT does not latch it (local interrupt enables off).
static bool hdma_stopped(u8 __iomem *ch)
{
	u32 st = readl(ch + HDMA_CH_STAT) & HDMA_CH_STAT_MASK;

	return st == HDMA_CH_STAT_STOPPED || st == HDMA_CH_STAT_ABORTED;
}

// Run one block-mode transfer on a channel. Returns 0 when it finished, -EIO if
// the engine aborted, -ETIMEDOUT if the deadline passed. Sets *wedged if the
// channel would not stop after a timeout, so it may still touch memory.
static int keraunos_hdma_xfer(struct tenstorrent_device *tt_dev, u8 __iomem *ch,
			      u64 sar, u64 dar, u32 len, unsigned long deadline,
			      bool *wedged)
{
	u32 save[ARRAY_SIZE(hdma_saved_regs)];
	unsigned int i, polls = 0, stuck = 0;
	u32 int_setup = 0;
	int ret;

	for (i = 0; i < ARRAY_SIZE(hdma_saved_regs); i++) {
		save[i] = readl(ch + hdma_saved_regs[i]);
		if (hdma_saved_regs[i] == HDMA_INT_SETUP)
			int_setup = save[i];
	}

	// Stale status off, channel on, STOP and ABORT unmasked in the status
	// register; the local interrupt enables are left as they were (off).
	writel(HDMA_INT_STOP | HDMA_INT_WATERMARK | HDMA_INT_ABORT, ch + HDMA_INT_CLEAR);
	writel(1, ch + HDMA_CH_EN);
	writel(int_setup & ~(HDMA_INT_STOP | HDMA_INT_ABORT), ch + HDMA_INT_SETUP);
	writel(0, ch + HDMA_CONTROL1);	// block mode
	writel(len, ch + HDMA_XFER_SIZE);
	writel(lower_32_bits(sar), ch + HDMA_SAR_LO);
	writel(upper_32_bits(sar), ch + HDMA_SAR_HI);
	writel(lower_32_bits(dar), ch + HDMA_DAR_LO);
	writel(upper_32_bits(dar), ch + HDMA_DAR_HI);
	writel(HDMA_DB_START, ch + HDMA_DOORBELL);

	for (;;) {
		u32 ist = readl(ch + HDMA_INT_STAT);
		u32 left = readl(ch + HDMA_XFER_SIZE);
		// Read once, and after XFER_SIZE: sampled the other way round, a
		// channel that aborts between the two reads would show as still
		// running with a stale byte count.
		u32 st = readl(ch + HDMA_CH_STAT) & HDMA_CH_STAT_MASK;

		if (ist & HDMA_INT_ABORT) {
			ret = -EIO;
			break;
		}
		if (ist & HDMA_INT_STOP) {
			ret = 0;
			break;
		}
		if (st == HDMA_CH_STAT_ABORTED) {
			ret = -EIO;
			break;
		}
		if (st == HDMA_CH_STAT_STOPPED) {
			if (left == 0) {
				ret = 0;
				break;
			}
			if (++stuck >= HDMA_ABORT_POLLS) {
				ret = -EIO;
				break;
			}
		} else {
			stuck = 0;
		}
		if (time_after(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (++polls > HDMA_SPIN_POLLS)
			usleep_range(20, 100);
	}

	if (ret == -EIO)
		dev_warn(&tt_dev->pdev->dev,
			 "Keraunos HDMA: transfer aborted (SAR 0x%llx DAR 0x%llx len %u, INT_STAT 0x%x)\n",
			 sar, dar, len, readl(ch + HDMA_INT_STAT));

	if (ret == -ETIMEDOUT) {
		unsigned long stop_by = jiffies + msecs_to_jiffies(HDMA_STOP_WAIT_MS);

		dev_warn(&tt_dev->pdev->dev,
			 "Keraunos HDMA: transfer timed out (SAR 0x%llx DAR 0x%llx len %u, CH_STAT 0x%x INT_STAT 0x%x XFER_SIZE %u); stopping the channel\n",
			 sar, dar, len, readl(ch + HDMA_CH_STAT), readl(ch + HDMA_INT_STAT),
			 readl(ch + HDMA_XFER_SIZE));
		writel(HDMA_DB_STOP, ch + HDMA_DOORBELL);
		// Poll at least a few times whatever the clock says: one MMIO
		// round trip can outlast HDMA_STOP_WAIT_MS on an emulator, and
		// giving up before the first read would report a false wedge.
		for (i = 0; !hdma_stopped(ch) &&
			    (time_before(jiffies, stop_by) || i < HDMA_STOP_MIN_POLLS); i++)
			usleep_range(100, 500);
		if (!hdma_stopped(ch)) {
			dev_err(&tt_dev->pdev->dev,
				"Keraunos HDMA: channel did not stop; block IO disabled until reset\n");
			*wedged = true;
			return ret;	// leave the registers alone
		}
	}

	writel(HDMA_INT_STOP | HDMA_INT_WATERMARK | HDMA_INT_ABORT, ch + HDMA_INT_CLEAR);
	for (i = 0; i < ARRAY_SIZE(hdma_saved_regs); i++)
		writel(save[i], ch + hdma_saved_regs[i]);
	return ret;
}

static int keraunos_noc_block_io(struct tenstorrent_device *tt_dev,
				 struct tenstorrent_noc_block_io *args,
				 struct sg_table *dma, unsigned int offset,
				 bool *leak_pages)
{
	struct keraunos_device *kd = tt_dev_to_keraunos_dev(tt_dev);
	const bool to_device = args->flags & TENSTORRENT_NOC_BLOCK_IO_WRITE;
	const u32 timeout_ms = args->timeout_ms ? args->timeout_ms : BLOCK_IO_DEFAULT_TIMEOUT_MS;
	u64 dev_addr = args->addr, remaining = args->len;
	u64 skip = offset;
	struct scatterlist *sg;
	u8 __iomem *ch;
	unsigned int i;
	int ret = 0;

	u32 max_xfer = keraunos_hdma_max_xfer;

	if (max_xfer < 8 || max_xfer > HDMA_MAX_XFER || (max_xfer & 7))
		max_xfer = HDMA_MAX_XFER;
	if (keraunos_hdma_channel >= HDMA_MAX_CHANNELS)
		return -EINVAL;
	if (!kd->bar2)
		return -ENODEV;

	if (mutex_lock_interruptible(&kd->dma_mutex))
		return -EINTR;

	if (kd->hdma_wedged) {
		ret = -EBUSY;
		goto out_unlock;
	}

	// Aperture onto the engine registers; programmed every call so a reset
	// that cleared the TLBs cannot leave it stale.
	keraunos_program_sysin0(kd, KERNEL_DMA_SYSIN0_ENTRY, HDMA_KLA);
	ch = keraunos_sysin0_window(kd, KERNEL_DMA_SYSIN0_ENTRY) +
	     keraunos_hdma_channel * HDMA_CH_STRIDE + (to_device ? HDMA_RD_OFFSET : 0);

	for_each_sgtable_dma_sg(dma, sg, i) {
		u64 seg_addr = sg_dma_address(sg);
		u64 seg_len = sg_dma_len(sg);

		if (skip >= seg_len) {
			skip -= seg_len;
			continue;
		}
		seg_addr += skip;
		seg_len -= skip;
		skip = 0;

		while (seg_len && remaining) {
			u64 window_left = APPIN0_WINDOW_SIZE - (dev_addr & APPIN0_WINDOW_MASK);
			u32 chunk = min_t(u64, min_t(u64, seg_len, remaining),
					  min_t(u64, window_left, max_xfer));
			u64 local = ((u64)KERNEL_DMA_APPIN0_ENTRY << APPIN0_WINDOW_SHIFT) |
				    (dev_addr & APPIN0_WINDOW_MASK);
			bool wedged = false;

			local |= (u64)(keraunos_hdma_test_nibble & 0xf) << 60;

			keraunos_program_appin0(kd, KERNEL_DMA_APPIN0_ENTRY, dev_addr, 0);
			ret = keraunos_hdma_xfer(tt_dev, ch,
						 to_device ? seg_addr : local,
						 to_device ? local : seg_addr,
						 chunk,
						 jiffies + msecs_to_jiffies(timeout_ms),
						 &wedged);
			if (wedged) {
				kd->hdma_wedged = true;
				*leak_pages = true;
			}
			if (ret)
				goto out_unlock;

			cond_resched();	// MMIO can be slow (emulation); do not trip the soft-lockup watchdog
			args->bytes_done += chunk;
			dev_addr += chunk;
			seg_addr += chunk;
			seg_len -= chunk;
			remaining -= chunk;
		}
		if (!remaining)
			break;
	}

	if (remaining)
		ret = -EINVAL;	// the buffer was shorter than len; cannot happen after a successful pin

out_unlock:
	mutex_unlock(&kd->dma_mutex);
	return ret;
}

struct tenstorrent_device_class keraunos_class = {
	.name = "Keraunos",
	.instance_size = sizeof(struct keraunos_device),
	.coherent_dma_bits = 44,
	.streaming_dma_bits = 44,
	.init_device = keraunos_init,
	.init_hardware = keraunos_init_hardware,
	.reset = keraunos_reset,
	.save_reset_state = keraunos_save_reset_state,
	.restore_reset_state = keraunos_restore_reset_state,
	.cleanup_hardware = keraunos_cleanup_hardware,
	.cleanup_device = keraunos_cleanup,
	.set_power_state = keraunos_set_power_state,
	.dev_groups = keraunos_dev_groups,
	.tlb_kinds = 1,
	.tlb_counts = { APPIN0_ENTRY_COUNT },
	.tlb_sizes = { APPIN0_WINDOW_SIZE },
	.describe_tlb = keraunos_describe_tlb,
	.configure_tlb = keraunos_configure_tlb,
	.noc_read = keraunos_noc_read,
	.noc_write = keraunos_noc_write,
	.kla_read = keraunos_kla_read,
	.kla_write = keraunos_kla_write,
	.stage_bundle = keraunos_stage_bundle,
	.noc_block_io = keraunos_noc_block_io,
};
