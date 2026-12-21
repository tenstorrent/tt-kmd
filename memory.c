// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/uaccess.h>
#include <linux/dma-mapping.h>
#include <linux/version.h>
#include <linux/mm.h>
#include <linux/hugetlb.h>

#include <linux/iommu.h>
#include <linux/file.h>
#include <linux/vmalloc.h>
#include <linux/sched/mm.h>
#include <linux/dma-buf.h>
#include <linux/module.h>
#include <linux/dma-resv.h>

#include "chardev.h"
#include "chardev_private.h"
#include "device.h"
#include "memory.h"
#include "ioctl.h"
#include "sg_helpers.h"
#include "tlb.h"

#define BAR0_SIZE (1UL << 29)

// In 7.1:
// 52a9e9cd181f renamed zap_vma_ptes() to zap_special_vma_range()
// 95308225e5ba renamed dma_buf_move_notify() to dma_buf_invalidate_mappings()
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 1, 0)
#define zap_special_vma_range(vma, addr, size) zap_vma_ptes(vma, addr, size)
#define dma_buf_invalidate_mappings(dmabuf) dma_buf_move_notify(dmabuf)
#endif

// 5.10 renamed iommu_flush_tlb_all() to iommu_flush_iotlb_all().
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#define iommu_flush_iotlb_all(domain) iommu_flush_tlb_all(domain)
#endif

// Compatibility for kernels < 5.8 (mmap_sem vs mmap_lock)
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0)
#define mmap_read_lock(mm)       down_read(&(mm)->mmap_sem)
#define mmap_read_lock_killable(mm) down_read_killable(&(mm)->mmap_sem)
#define mmap_read_unlock(mm)     up_read(&(mm)->mmap_sem)
#endif

static int get_sorted_iatu_region_indices(const struct tenstorrent_outbound_iatu_region *regions, int *sorted_indices)
{
	int i;
	int in_use_count = 0;

	// First, collect indices of in-use regions.
	for (i = 0; i < TENSTORRENT_MAX_OUTBOUND_IATU_REGIONS; i++) {
		if (regions[i].priv) {
			sorted_indices[in_use_count++] = i;
		}
	}

	// Insertion sort the collected indices by the corresponding region's base.
	for (i = 1; i < in_use_count; i++) {
		int index = sorted_indices[i];
		u64 base = regions[index].base;
		int j = i - 1;

		while (j >= 0 && regions[sorted_indices[j]].base > base) {
			sorted_indices[j + 1] = sorted_indices[j];
			j--;
		}
		sorted_indices[j + 1] = index;
	}

	return in_use_count;
}

static u64 find_iatu_region_top_down(const struct tenstorrent_outbound_iatu_region *regions, u64 max_addr, u64 size)
{
	int sorted_indices[TENSTORRENT_MAX_OUTBOUND_IATU_REGIONS];
	u64 current_pos = max_addr;
	int in_use_count;
	int i;

	in_use_count = get_sorted_iatu_region_indices(regions, sorted_indices);

	if (in_use_count == 0) {
		// Allocate at top if there's enough space.
		if (size <= (max_addr + 1)) {
			return max_addr - size + 1;
		}
		return U64_MAX; // Size too large for address space.
	}

	// Check each region from top to bottom.
	for (i = in_use_count - 1; i >= 0; i--) {
		const struct tenstorrent_outbound_iatu_region *region = &regions[sorted_indices[i]];

		if ((current_pos - region->limit) >= size)
			return current_pos - size + 1;

		current_pos = region->base - 1;
	}

	// Check gap at the bottom (from 0 to the lowest region).
	if ((current_pos + 1) >= size)
		return current_pos - size + 1;

	return U64_MAX; // No suitable gap found.
}

static u64 find_iatu_region_bottom_up(const struct tenstorrent_outbound_iatu_region *regions, u64 max_addr, u64 size)
{
	int sorted_indices[TENSTORRENT_MAX_OUTBOUND_IATU_REGIONS];
	u64 current_pos = 0;
	int in_use_count;
	int i;

	in_use_count = get_sorted_iatu_region_indices(regions, sorted_indices);

	if (in_use_count == 0) {
		// Allocate at bottom if there's enough space.
		if (size <= max_addr + 1) {
			return 0;
		}
		return U64_MAX;
	}

	// Check each region from bottom to top.
	for (i = 0; i < in_use_count; i++) {
		const struct tenstorrent_outbound_iatu_region *region = &regions[sorted_indices[i]];

		if ((region->base - current_pos) >= size)
			return current_pos;

		current_pos = region->limit + 1;
	}

	// Check gap at the top (from highest region to max_addr).
	if ((max_addr - current_pos + 1) >= size)
		return current_pos;

	return U64_MAX; // No suitable gap found.
}

// returns the region number or a negative error code.
static int configure_outbound_iatu(struct chardev_private *priv, u64 base, u64 limit, u64 target)
{
	struct tenstorrent_device *tt_dev = priv->device;
	int region = -1;
	int i;
	int ret;

	if (base > limit)
		return -EINVAL;

	// Find a free region.
	for (i = 0; i < TENSTORRENT_MAX_OUTBOUND_IATU_REGIONS; ++i) {
		if (tt_dev->outbound_iatus[i].priv == NULL) {
			region = i;
			break;
		}
	}

	if (region < 0)
		return -ENOSPC;

	// Program the hardware.
	ret = tt_dev->dev_class->configure_outbound_atu(tt_dev, region, base, limit, target);
	if (ret)
		return ret;

	// Mark region as in use.
	tt_dev->outbound_iatus[region].priv = priv;
	tt_dev->outbound_iatus[region].base = base;
	tt_dev->outbound_iatus[region].limit = limit;
	tt_dev->outbound_iatus[region].target = target;

	return region;
}

// Return the iATU region number or a negative error code.
static int setup_noc_dma(struct chardev_private *priv, bool top_down, size_t size, u64 target, u64 *noc_address)
{
	struct tenstorrent_device *tt_dev = priv->device;
	u64 max_addr = tt_dev->dev_class->noc_dma_limit;
	u64 base;
	u64 limit;
	int iatu_region;

	if (size == 0)
		return -EINVAL;

	mutex_lock(&tt_dev->iatu_mutex);
	if (top_down)
		base = find_iatu_region_top_down(tt_dev->outbound_iatus, max_addr, size);
	else
		base = find_iatu_region_bottom_up(tt_dev->outbound_iatus, max_addr, size);

	if (base == U64_MAX) {
		mutex_unlock(&tt_dev->iatu_mutex);
		return -ENOMEM;
	}

	limit = base + size - 1;
	iatu_region = configure_outbound_iatu(priv, base, limit, target);
	*noc_address = tt_dev->dev_class->noc_pcie_offset + base;

	mutex_unlock(&tt_dev->iatu_mutex);
	return iatu_region;
}

// GUP copies the pages of a private file mapping into anonymous memory
// before it pins them.  With PMD-mapped page cache, a FOLL_LONGTERM R/O pin
// can loop forever (unshare drops the PMD, the read fault reinstalls it).
// The test is is_cow_mapping(), which gup_must_unshare() uses, open-coded
// for older kernels.  Anonymous VMAs (e.g. private /dev/zero) and hugetlb
// VMAs (MAP_HUGETLB has a vm_file but anonymous pages) are not refused.
// Pages already copied by an earlier write are refused all the same.
static int check_no_private_file_mapping(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	struct vm_area_struct *vma;
	int ret = 0;

	if (mmap_read_lock_killable(mm))
		return -EINTR;

	for (vma = find_vma(mm, start); vma && vma->vm_start < end; vma = find_vma(mm, vma->vm_end)) {
		if (vma->vm_file && !vma_is_anonymous(vma) && !is_vm_hugetlb_page(vma) &&
		    (vma->vm_flags & (VM_SHARED | VM_MAYWRITE)) == VM_MAYWRITE) {
			ret = -EXDEV;
			break;
		}
	}

	mmap_read_unlock(mm);
	return ret;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
static int pin_user_pages_fast_longterm(unsigned long start, int nr_pages, unsigned int gup_flags, struct page **pages)
{
	// vma array allocation removed in 52650c8b466bac399aec213c61d74bfe6f7af1a4.
	return pin_user_pages_fast(start, nr_pages, gup_flags | FOLL_LONGTERM, pages);
}
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static int pin_user_pages_fast_longterm(unsigned long start, int nr_pages, unsigned int gup_flags, struct page **pages)
{
	// Can't use pin_user_pages_fast(FOLL_LONGTERM) because it calls __gup_longterm_locked with vmas = NULL
	// which allocates a contiguous vmas array and that fails often.

	int ret;

	struct vm_area_struct **vmas = kvmalloc_array(nr_pages, sizeof(struct vm_area_struct *), GFP_KERNEL);
	if (vmas == NULL)
		return -ENOMEM;

	// Unlike the _fast variant, this requires the caller to hold mmap_lock.
	if (mmap_read_lock_killable(current->mm)) {
		kvfree(vmas);
		return -EINTR;
	}
	ret = pin_user_pages(start, nr_pages, gup_flags | FOLL_LONGTERM, pages, vmas);
	mmap_read_unlock(current->mm);

	kvfree(vmas);
	return ret;
}
#else
static int pin_user_pages_fast_longterm(unsigned long start, int nr_pages, unsigned int gup_flags, struct page **pages)
{
	// Can't use get_user_pages_fast(FOLL_LONGTERM) because it calls __gup_longterm_locked with vmas = NULL
	// which allocates a contiguous vmas array and that fails often.

	int ret;

	struct vm_area_struct **vmas = kvmalloc_array(nr_pages, sizeof(struct vm_area_struct *), GFP_KERNEL);
	if (vmas == NULL)
		return -ENOMEM;

	// Unlike the _fast variant, this requires the caller to hold mmap_lock.
	if (mmap_read_lock_killable(current->mm)) {
		kvfree(vmas);
		return -EINTR;
	}
	ret = get_user_pages(start, nr_pages, gup_flags | FOLL_LONGTERM, pages, vmas);
	mmap_read_unlock(current->mm);

	kvfree(vmas);
	return ret;
}
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
// unpin_user_pages_dirty_lock is provided by the kernel.
#else
static void unpin_user_pages_dirty_lock(struct page **pages, unsigned long npages, bool make_dirty)
{
	put_user_pages_dirty_lock(pages, npages, make_dirty);
}
#endif

#define MAX_DMA_BUF_SIZE (1u << MAX_DMA_BUF_SIZE_LOG2)

// These are the mmap offsets for various resources. In the user-kernel
// interface they are dynamic (TENSTORRENT_IOCTL_QUERY_MAPPINGS and
// TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF), but they are actually hard-coded.
#define MMAP_OFFSET_RESOURCE0_UC	(U64_C(0) << 36)
#define MMAP_OFFSET_RESOURCE0_WC	(U64_C(1) << 36)
#define MMAP_OFFSET_RESOURCE1_UC	(U64_C(2) << 36)
#define MMAP_OFFSET_RESOURCE1_WC	(U64_C(3) << 36)
#define MMAP_OFFSET_RESOURCE2_UC	(U64_C(4) << 36)
#define MMAP_OFFSET_RESOURCE2_WC	(U64_C(5) << 36)
#define MMAP_OFFSET_TLB_UC		(U64_C(6) << 36)
#define MMAP_OFFSET_TLB_WC		(U64_C(7) << 36)

#define MMAP_RESOURCE_SIZE (U64_C(1) << 36)

// tenstorrent_allocate_dma_buf_in.buf_index is u8 so that sets a limit of
// U8_MAX DMA buffers per fd. 32-bit mmap offsets are divided by PAGE_SIZE,
// so PAGE_SIZE << 32 is the largest possible offset.
#define MMAP_OFFSET_DMA_BUF		((u64)(PAGE_SIZE-U8_MAX-1) << 32)

#define MMAP_SIZE_DMA_BUF (U64_C(1) << 32)

// Clear an outbound iATU slot's bookkeeping without touching the hardware.
static void release_outbound_iatu_slot(struct tenstorrent_device *tt_dev, int iatu_region)
{
	struct tenstorrent_outbound_iatu_region *region = &tt_dev->outbound_iatus[iatu_region];

	lockdep_assert_held(&tt_dev->iatu_mutex);

	region->priv = NULL;
	region->base = 0;
	region->limit = 0;
	region->target = 0;
}

static void teardown_outbound_iatu(struct chardev_private *priv, int iatu_region)
{
	struct tenstorrent_device *tt_dev = priv->device;

	if (iatu_region < 0)
		return;

	mutex_lock(&tt_dev->iatu_mutex);

	// Never reached on a detached device: the remove handler leaves no fd
	// with memory to release.  See tenstorrent_remove_memory_cleanup.
	tt_dev->dev_class->configure_outbound_atu(tt_dev, iatu_region, 0, 0, 0);

	release_outbound_iatu_slot(tt_dev, iatu_region);

	mutex_unlock(&tt_dev->iatu_mutex);
}

// Release the bookkeeping of every outbound iATU region the fd holds, without
// touching the hardware.  Nulling each back-reference makes the fd's later
// teardown of that region a no-op.
static void forget_outbound_iatus(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct pinned_page_range *pinning;
	struct dmabuf *dmabuf;
	unsigned int i;

	mutex_lock(&priv->mutex);
	mutex_lock(&tt_dev->iatu_mutex);

	hash_for_each(priv->dmabufs, i, dmabuf, hash_chain) {
		if (dmabuf->outbound_iatu_region >= 0) {
			release_outbound_iatu_slot(tt_dev, dmabuf->outbound_iatu_region);
			dmabuf->outbound_iatu_region = -1;
		}
	}

	list_for_each_entry(pinning, &priv->pinnings, list) {
		if (pinning->outbound_iatu_region >= 0) {
			release_outbound_iatu_slot(tt_dev, pinning->outbound_iatu_region);
			pinning->outbound_iatu_region = -1;
		}
	}

	mutex_unlock(&tt_dev->iatu_mutex);
	mutex_unlock(&priv->mutex);
}

// Make every open fd forget its outbound iATU regions, releasing the slots
// without touching the hardware.  Caller holds reset_rwsem for write.
//
// The reset ioctl calls this because reset leaves the iATU default-clear,
// which is what a free slot means.  A wedged process would otherwise hold its
// slots until a close() that never comes, and a later close() would disable a
// slot that a post-reset fd has since claimed, or write to a device that is
// mid-reset.  The resetting fd is included: its windows no longer translate.
//
// The remove handler calls this for a device it cannot reach, so that
// releasing the fds' memory does not write to it: a reset has left the iATU
// clear, or the device is absent and cannot do DMA.
void tenstorrent_forget_iatus(struct tenstorrent_device *tt_dev)
{
	struct chardev_private *priv;

	mutex_lock(&tt_dev->chardev_mutex);
	list_for_each_entry(priv, &tt_dev->open_fds_list, open_fd) {
		forget_outbound_iatus(priv);
	}
	mutex_unlock(&tt_dev->chardev_mutex);
}

// Release the DMA memory of every open fd, disabling the outbound iATU regions
// it holds.  Called by the remove handler with reset_rwsem held for write,
// once the device can no longer issue DMA.  The fds may stay open
// indefinitely, and their pinnings and buffers must not outlive the driver's
// binding to the device.  Each fd is left with no memory for close() to
// release.
void tenstorrent_remove_memory_cleanup(struct tenstorrent_device *tt_dev)
{
	struct chardev_private *priv;

	mutex_lock(&tt_dev->chardev_mutex);
	list_for_each_entry(priv, &tt_dev->open_fds_list, open_fd) {
		tenstorrent_memory_cleanup(priv);
	}
	mutex_unlock(&tt_dev->chardev_mutex);
}

static void unpin_pinned_page_range(struct chardev_private *priv,
	struct pinned_page_range *pinning)
{
	enum dma_data_direction dir = pinning->read_only ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL;

	teardown_outbound_iatu(priv, pinning->outbound_iatu_region);

	dma_unmap_sgtable(&priv->device->pdev->dev, &pinning->dma_mapping, dir, 0);
	free_chained_sgt(&pinning->dma_mapping);

	unpin_user_pages_dirty_lock(pinning->pages, pinning->page_count, !pinning->read_only);
	vfree(pinning->pages);

	list_del(&pinning->list);
	kfree(pinning);
}

struct peer_resource_mapping {
	struct list_head list;

	dma_addr_t mapped_address;
	size_t size;
};

// This replaces tenstorrent_query_mappings from ioctl.h with a version
// that uses a flexible array member rather than a zero-length array.
// This keeps UBSAN from triggering when we write the output mappings.
struct tenstorrent_query_mappings_flex {
	struct tenstorrent_query_mappings_in in;
	struct tenstorrent_mapping out_mappings[];
};

long ioctl_query_mappings(struct chardev_private *priv,
			  struct tenstorrent_query_mappings __user *arg_)
{
	struct tenstorrent_query_mappings_flex __user *arg = (struct tenstorrent_query_mappings_flex __user *)arg_;

	struct tenstorrent_mapping mappings[6];
	struct tenstorrent_mapping *next_mapping;

	u32 valid_mappings_to_copy;
	u32 extra_mappings_to_clear;
	u32 valid_mappings;

	resource_size_t resource_len;

	struct tenstorrent_query_mappings_in in;
	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	memset(mappings, 0, sizeof(mappings));
	next_mapping = mappings;

	resource_len = pci_resource_len(priv->device->pdev, 0);
	if (resource_len > 0) {
		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE0_UC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE0_UC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;

		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE0_WC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE0_WC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;
	}

	resource_len = pci_resource_len(priv->device->pdev, 2);
	if (resource_len > 0) {
		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE1_UC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE1_UC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;

		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE1_WC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE1_WC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;
	}

	resource_len = pci_resource_len(priv->device->pdev, 4);
	if (resource_len > 0) {
		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE2_UC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE2_UC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;

		next_mapping->mapping_id = TENSTORRENT_MAPPING_RESOURCE2_WC;
		next_mapping->mapping_base = MMAP_OFFSET_RESOURCE2_WC;
		next_mapping->mapping_size = resource_len;
		next_mapping++;
	}

	valid_mappings = next_mapping - mappings;

	valid_mappings_to_copy = min(in.output_mapping_count, valid_mappings);
	extra_mappings_to_clear = (in.output_mapping_count > valid_mappings)
		? in.output_mapping_count - valid_mappings : 0;

	if (U32_MAX / sizeof(struct tenstorrent_mapping) < extra_mappings_to_clear)
		return -EFAULT;

	if (copy_to_user(&arg->out_mappings, &mappings,
			 valid_mappings_to_copy * sizeof(struct tenstorrent_mapping)))
		return -EFAULT;

	if (clear_user(&arg->out_mappings[valid_mappings_to_copy],
		       extra_mappings_to_clear * sizeof(struct tenstorrent_mapping)))
		return -EFAULT;

	return 0;
}

static struct dmabuf *lookup_dmabuf_by_index(struct chardev_private *priv, u8 buf_index) {
	struct dmabuf *dmabuf;

	hash_for_each_possible(priv->dmabufs, dmabuf, hash_chain, buf_index)
		if (dmabuf->index == buf_index)
			return dmabuf;

	return NULL;
}

static u64 dmabuf_mapping_start(u8 buf_index) {
	return MMAP_OFFSET_DMA_BUF + buf_index * MMAP_SIZE_DMA_BUF;
}

long ioctl_allocate_dma_buf(struct chardev_private *priv,
			    struct tenstorrent_allocate_dma_buf __user *arg)
{
	dma_addr_t dma_handle = 0;
	void *dma_buf_kernel_ptr;
	struct dmabuf *dmabuf;
	long ret = 0;
	int iatu_region = -1;

	struct tenstorrent_allocate_dma_buf_in in;
	struct tenstorrent_allocate_dma_buf_out out;
	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	if (!priv->device->dma_capable)
		return -EINVAL;

	if (in.buf_index >= TENSTORRENT_MAX_DMA_BUFS)
		return -EINVAL;

	if (in.requested_size % PAGE_SIZE != 0
	    || in.requested_size == 0
	    || in.requested_size > MAX_DMA_BUF_SIZE)
		return -EINVAL;

	mutex_lock(&priv->mutex);

	if (lookup_dmabuf_by_index(priv, in.buf_index)) {
		ret = -EINVAL;
		goto out;
	}

	dmabuf = kzalloc(sizeof(*dmabuf), GFP_KERNEL);
	if (!dmabuf) {
		ret = -ENOMEM;
		goto out;
	}

	dma_buf_kernel_ptr = dma_alloc_coherent(&priv->device->pdev->dev,
						in.requested_size,
						&dma_handle, GFP_KERNEL);

	if (dma_buf_kernel_ptr == NULL) {
		kfree(dmabuf);
		ret = -ENOMEM;
		goto out;
	}

	// NOC_BOTTOM_UP implies NOC_DMA, as PIN_PAGES_NOC_TOP_DOWN does for PIN_PAGES.
	if (in.flags & (TENSTORRENT_ALLOCATE_DMA_BUF_NOC_DMA | TENSTORRENT_ALLOCATE_DMA_BUF_NOC_BOTTOM_UP)) {
		bool top_down = !(in.flags & TENSTORRENT_ALLOCATE_DMA_BUF_NOC_BOTTOM_UP);
		ret = setup_noc_dma(priv, top_down, in.requested_size, dma_handle, &out.noc_address);
		if (ret < 0) {
			dma_free_coherent(&priv->device->pdev->dev, in.requested_size, dma_buf_kernel_ptr, dma_handle);
			kfree(dmabuf);
			goto out;
		}
		iatu_region = ret;
		ret = 0;
	}

	dmabuf->index = in.buf_index;
	dmabuf->ptr = dma_buf_kernel_ptr;
	dmabuf->phys = dma_handle;
	dmabuf->size = in.requested_size;
	dmabuf->outbound_iatu_region = iatu_region;

	out.physical_address = (u64)dmabuf->phys;
	out.mapping_offset = dmabuf_mapping_start(in.buf_index);
	out.size = in.requested_size;

	if (copy_to_user(&arg->out, &out, sizeof(out)) != 0) {
		teardown_outbound_iatu(priv, iatu_region);
		dma_free_coherent(&priv->device->pdev->dev, dmabuf->size,
				  dmabuf->ptr, dmabuf->phys);

		kfree(dmabuf);
		ret = -EFAULT;
		goto out;
	}

	hash_add(priv->dmabufs, &dmabuf->hash_chain, dmabuf->index);

out:
	mutex_unlock(&priv->mutex);
	return ret;
}

long ioctl_free_dma_buf(struct chardev_private *priv,
			struct tenstorrent_free_dma_buf __user *arg)
{
	// This is unsupported until I figure out how to block freeing as long
	// as a mapping exists. Otherwise the dma buffer is freed when the
	// struct file is destroyed, and that's safe because the mapping
	// refcounts the file.
	return -EINVAL;
}


bool is_iommu_translated(struct device *dev)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	return domain && domain->type != IOMMU_DOMAIN_IDENTITY;
}

static bool is_pin_pages_size_safe(u64 size)
{
	// With IOMMU enabled on 5.4, 2GB pinnings may succeed, but then soft lockup on process exit.
	// (tt_cdev_release -> unmap_sg -> __unmap_single -> iommu_unmap_page)
	// This doesn't happen in 5.15, but I don't know exactly when it was fixed.
#if LINUX_VERSION_CODE <= KERNEL_VERSION(5, 4, 0)
	return size <= 1 << 30;
#else
	return true;
#endif
}

static bool pinning_exists(struct chardev_private *priv, u64 virtual_address, unsigned long nr_pages)
{
	struct pinned_page_range *pinning;

	lockdep_assert_held(&priv->mutex);

	list_for_each_entry(pinning, &priv->pinnings, list) {
		if (pinning->virtual_address == virtual_address && pinning->page_count == nr_pages)
			return true;
	}

	return false;
}

long ioctl_pin_pages(struct chardev_private *priv,
		     struct tenstorrent_pin_pages __user *arg)
{
	const u32 valid_flags = TENSTORRENT_PIN_PAGES_CONTIGUOUS | TENSTORRENT_PIN_PAGES_NOC_DMA |
				TENSTORRENT_PIN_PAGES_NOC_TOP_DOWN | TENSTORRENT_PIN_PAGES_READ_ONLY |
				TENSTORRENT_PIN_PAGES_NO_PRIVATE_FILE;
	unsigned long nr_pages;
	struct page **pages;
	int pages_pinned;
	struct pinned_page_range *pinning;
	struct sg_table dma_mapping = {};
	long ret;
	u32 bytes_to_copy;
	u64 noc_address = 0;
	int iatu_region = -1;
	bool noc_dma = false;
	bool top_down = false;
	bool read_only = false;
	bool no_private_file = false;
	bool duplicate;
	unsigned int gup_flags;
	enum dma_data_direction dir;

	struct tenstorrent_pin_pages_in in;
	struct tenstorrent_pin_pages_out_extended out;
	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	if (clear_user(&arg->out, in.output_size_bytes) != 0)
		return -EFAULT;

	if (in.flags & ~valid_flags)
		return -EINVAL;

	if (!PAGE_ALIGNED(in.virtual_address) || !PAGE_ALIGNED(in.size) || in.size == 0)
		return -EINVAL;

	if (!is_pin_pages_size_safe(in.size))
		return -EINVAL;

	noc_dma = in.flags & (TENSTORRENT_PIN_PAGES_NOC_DMA | TENSTORRENT_PIN_PAGES_NOC_TOP_DOWN);
	top_down = in.flags & TENSTORRENT_PIN_PAGES_NOC_TOP_DOWN;
	read_only = in.flags & TENSTORRENT_PIN_PAGES_READ_ONLY;
	no_private_file = in.flags & TENSTORRENT_PIN_PAGES_NO_PRIVATE_FILE;

	if (read_only && !is_iommu_translated(&priv->device->pdev->dev))
		return -EOPNOTSUPP;

	gup_flags = read_only ? 0 : FOLL_WRITE;
	dir = read_only ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL;

	pinning = kmalloc(sizeof(*pinning), GFP_KERNEL);
	if (!pinning)
		return -ENOMEM;

	nr_pages = PAGE_ALIGN(in.size) >> PAGE_SHIFT;
	pages = vzalloc(nr_pages * sizeof(struct page *));
	if (!pages) {
		dev_err(&priv->device->pdev->dev, "vzalloc failed for %lu page pointers\n", nr_pages);
		ret = -ENOMEM;
		goto err_free_pinning;
	}

	// Pinning can take unbounded time and needs nothing from the device.
	// Holding reset_rwsem across it would block RESET_DEVICE and PCI remove
	// and, because the rwsem is writer-fair, every ioctl, open() and close()
	// queued behind them.  Drop it for the pin and reacquire before touching
	// the device, so the caller's matching up_read in tt_cdev_ioctl stays
	// balanced.  The VMA check is here too: mmap_lock can wait behind a
	// writer.  The range can change between the check and the pin, but only
	// by the caller's own threads.
	up_read(&priv->device->reset_rwsem);
	ret = 0;
	if (no_private_file)
		ret = check_no_private_file_mapping(current->mm, in.virtual_address, in.virtual_address + in.size);
	if (ret == 0)
		pages_pinned = pin_user_pages_fast_longterm(in.virtual_address, nr_pages, gup_flags, pages);
	down_read(&priv->device->reset_rwsem);

	if (ret)
		goto err_vfree_pages;

	if (pages_pinned < 0) {
		dev_warn(&priv->device->pdev->dev, "pin_user_pages_longterm failed: %d\n", pages_pinned);
		ret = pages_pinned;
		goto err_vfree_pages;
	}

	if (pages_pinned != nr_pages) {
		dev_err(&priv->device->pdev->dev, "could only pin %d of %lu pages\n", pages_pinned, nr_pages);
		ret = -EINVAL;
		goto err_unpin_pages;
	}

	// A reset or remove may have happened while reset_rwsem was dropped.
	ret = tt_cdev_ioctl_check(priv, TENSTORRENT_IOCTL_PIN_PAGES);
	if (ret)
		goto err_unpin_pages;

	if (is_iommu_translated(&priv->device->pdev->dev)) {
		struct scatterlist *sg;
		unsigned int i;
		dma_addr_t expected_next_address;
		unsigned long total_dma_len = 0;

		if (!alloc_chained_sgt_for_pages(&dma_mapping, pages, nr_pages)) {
			dev_warn(&priv->device->pdev->dev,
				 "alloc_chained_sgt_for_pages failed for %lu pages, probably out of memory\n", nr_pages);
			ret = -ENOMEM;
			goto err_unpin_pages;
		}

		ret = dma_map_sgtable(&priv->device->pdev->dev, &dma_mapping, dir, 0);

		if (ret != 0) {
			dev_err(&priv->device->pdev->dev, "dma_map_sg failed\n");
			goto err_free_sgt;
		}

		// This can only happen due to a misconfiguration or a bug.
		for_each_sgtable_dma_sg((&dma_mapping), sg, i) {
			if (i > 0 && sg_dma_address(sg) != expected_next_address) {
				dev_err(&priv->device->pdev->dev, "discontiguous mapping\n");
				ret = -EINVAL;
			}

			expected_next_address = sg_dma_address(sg) + sg_dma_len(sg);
			total_dma_len += sg_dma_len(sg);
		}

		if (total_dma_len != nr_pages * PAGE_SIZE) {
			dev_err(&priv->device->pdev->dev, "dma-mapped (%lX) != original length (%lX)\n",
				total_dma_len, nr_pages * PAGE_SIZE);
			ret = -EINVAL;
		}

		if (ret != 0) {
			debug_print_sgtable(&priv->device->pdev->dev, &dma_mapping);
			goto err_dma_unmap;
		}

		out.physical_address = sg_dma_address(dma_mapping.sgl);

		if (noc_dma) {
			ret = setup_noc_dma(priv, top_down, in.size, out.physical_address, &noc_address);

			if (ret < 0)
				goto err_dma_unmap;
			iatu_region = ret;
		}
	} else {
		int i;

		for (i = 1; i < pages_pinned; i++) {
			if (page_to_pfn(pages[i]) != page_to_pfn(pages[i-1]) + 1) {
				dev_err(&priv->device->pdev->dev, "pages discontiguous at %d\n", i);
				ret = -EINVAL;
				goto err_unpin_pages;
			}
		}

		out.physical_address = page_to_phys(pages[0]);

		if (noc_dma) {
			ret = setup_noc_dma(priv, top_down, in.size, out.physical_address, &noc_address);

			if (ret < 0)
				goto err_unpin_pages;
			iatu_region = ret;
		}
	}

	out.noc_address = noc_address;
	bytes_to_copy = min(in.output_size_bytes, (u32)sizeof(out));

	if (copy_to_user(&arg->out, &out, bytes_to_copy) != 0) {
		ret = -EFAULT;
		goto err_teardown_iatu;
	}

	pinning->page_count = nr_pages;
	pinning->pages = pages;
	pinning->dma_mapping = dma_mapping;
	pinning->virtual_address = in.virtual_address;
	pinning->outbound_iatu_region = iatu_region;
	pinning->read_only = read_only;

	// Block duplicate (VA/size) pinnings. Prevents ambiguity in UNPIN_PAGES
	// regarding iATU teardown if the same range were pinned multiple times with
	// different NOC_DMA flags.  priv->mutex is not held across the pin, which
	// can take unbounded time, so the check must be made here, at insertion.
	mutex_lock(&priv->mutex);
	duplicate = pinning_exists(priv, in.virtual_address, nr_pages);
	if (!duplicate)
		list_add(&pinning->list, &priv->pinnings);
	mutex_unlock(&priv->mutex);

	if (duplicate) {
		ret = -EEXIST;
		goto err_teardown_iatu;
	}

	return 0;

err_teardown_iatu:
	// teardown_outbound_iatu is a no-op when iatu_region == -1.
	// dma_unmap_sgtable and free_chained_sgt are no-ops on the
	// zero-initialized dma_mapping from the non-IOMMU path.
	teardown_outbound_iatu(priv, iatu_region);
err_dma_unmap:
	dma_unmap_sgtable(&priv->device->pdev->dev, &dma_mapping, dir, 0);
err_free_sgt:
	free_chained_sgt(&dma_mapping);
err_unpin_pages:
	unpin_user_pages_dirty_lock(pages, pages_pinned, false);
err_vfree_pages:
	vfree(pages);
err_free_pinning:
	kfree(pinning);
	return ret;
}

long ioctl_unpin_pages(struct chardev_private *priv,
		       struct tenstorrent_unpin_pages __user *arg)
{
	struct tenstorrent_unpin_pages_in in = {0};
	struct pinned_page_range *pinning, *tmp_pinning;
	unsigned long nr_pages;
	long ret = -EINVAL;

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	nr_pages = in.size >> PAGE_SHIFT;

	if (in.reserved != 0 || in.size == 0 || nr_pages == 0)
		return -EINVAL;

	mutex_lock(&priv->mutex);

	list_for_each_entry_safe(pinning, tmp_pinning, &priv->pinnings, list) {
		if (pinning->virtual_address != in.virtual_address)
			continue;

		if (pinning->page_count != nr_pages) {
			ret = -EINVAL;
			break;
		}

		unpin_pinned_page_range(priv, pinning);
		ret = 0;
		break;
	}

	mutex_unlock(&priv->mutex);
	return ret;
}

long ioctl_map_peer_bar(struct chardev_private *priv,
			struct tenstorrent_map_peer_bar __user *arg) {

	struct file *peer_file;
	struct chardev_private *peer_priv;
	struct peer_resource_mapping *peer_mapping;
	resource_size_t resource_len;
	phys_addr_t phys_addr;
	dma_addr_t mapping;
	int ret;

	struct tenstorrent_map_peer_bar_in in;
	struct tenstorrent_map_peer_bar_out out;

	memset(&in, 0, sizeof(in));
	memset(&out, 0, sizeof(out));

	if (copy_from_user(&in, &arg->in, sizeof(in)) != 0)
		return -EFAULT;

	if (in.flags != 0)
		return -EINVAL;

	if (in.peer_bar_index >= PCI_NUM_RESOURCES)
		return -EINVAL;

	if (in.peer_bar_length == 0)
		return -EINVAL;

	peer_file = fget(in.peer_fd);
	if (!peer_file)
		return -EBADF;

	peer_priv = get_tenstorrent_priv(peer_file);
	if (!peer_priv) {
		ret = -EINVAL;
		goto err_fput;
	}

	if (peer_priv->device == priv->device) {
		ret = -EINVAL;
		goto err_fput;
	}

	if (peer_priv->device->dev_class != priv->device->dev_class) {
		ret = -EINVAL;
		goto err_fput;
	}

	peer_mapping = kmalloc(sizeof(*peer_mapping), GFP_KERNEL);
	if (!peer_mapping) {
		ret = -ENOMEM;
		goto err_fput;
	}

	// Avoid deadlocks on concurrent calls to IOCTL_MAP_PEER_BAR
	// by locking in a globally-consistent order.
	if (priv->device < peer_priv->device) {
		mutex_lock(&priv->mutex);
		mutex_lock(&peer_priv->mutex);
	} else {
		mutex_lock(&peer_priv->mutex);
		mutex_lock(&priv->mutex);
	}

	resource_len = pci_resource_len(peer_priv->device->pdev, in.peer_bar_index);
	if (in.peer_bar_offset >= resource_len || in.peer_bar_length > resource_len - in.peer_bar_offset) {
		ret = -EINVAL;
		goto err_unlock;
	}

	phys_addr = pci_resource_start(peer_priv->device->pdev, in.peer_bar_index) + in.peer_bar_offset;

	mapping = dma_map_resource(&priv->device->pdev->dev, phys_addr, in.peer_bar_length, DMA_BIDIRECTIONAL, 0);
	ret = dma_mapping_error(&priv->device->pdev->dev, mapping);
	if (ret != 0)
		goto err_unlock;

	peer_mapping->mapped_address = mapping;
	peer_mapping->size = in.peer_bar_length;

	out.dma_address = mapping;

	if (copy_to_user(&arg->out, &out, sizeof(out)) != 0) {
		ret = -EFAULT;
		goto err_dma_unmap;
	}

	list_add(&peer_mapping->list, &priv->peer_mappings);

	mutex_unlock(&priv->mutex);
	mutex_unlock(&peer_priv->mutex);

	fput(peer_file);

	return 0;

err_dma_unmap:
	dma_unmap_resource(&priv->device->pdev->dev, mapping, in.peer_bar_length, DMA_BIDIRECTIONAL, 0);
err_unlock:
	mutex_unlock(&priv->mutex);
	mutex_unlock(&peer_priv->mutex);

	kfree(peer_mapping);

err_fput:
	fput(peer_file);

	return ret;
}

long ioctl_allocate_tlb(struct chardev_private *priv,
			struct tenstorrent_allocate_tlb __user *arg) {
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_allocate_tlb_in in = {0};
	struct tenstorrent_allocate_tlb_out out = {0};
	struct tlb_descriptor tlb_desc = { 0 };
	int id;
	u64 encoded_id;

	if (!tt_dev->dev_class->describe_tlb)
		return -EINVAL;

	if (copy_from_user(&in, &arg->in, sizeof(in)))
		return -EFAULT;

	id = tenstorrent_device_allocate_tlb(tt_dev, in.size);

	if (id < 0)
		return id;

	if (tt_dev->dev_class->describe_tlb(tt_dev, id, &tlb_desc)) {
		tenstorrent_device_free_tlb(tt_dev, id);
		return -EINVAL;
	}

	// TLB windows only exist in BAR0 (GS/WH/BH) and BAR4 (BH).
	if (tlb_desc.bar != 0 && tlb_desc.bar != 4) {
		tenstorrent_device_free_tlb(tt_dev, id);
		return -EINVAL;
	}

	out.id = id;

	// mmap offsets match the offsets of the TLB windows in BAR0, with one
	// exception: the mmap offsets for the 4G windows in Blackhole BAR4 begin
	// at 512M, i.e. the size of BAR0.
	encoded_id = tlb_desc.bar_offset;
	if (tlb_desc.bar == 4)
		encoded_id += BAR0_SIZE;

	out.mmap_offset_uc = MMAP_OFFSET_TLB_UC + encoded_id;
	out.mmap_offset_wc = MMAP_OFFSET_TLB_WC + encoded_id;

	if (copy_to_user(&arg->out, &out, sizeof(out))) {
		tenstorrent_device_free_tlb(tt_dev, id);
		return -EFAULT;
	}

	mutex_lock(&priv->tlb_mutex);
	set_bit(id, priv->tlbs);
	mutex_unlock(&priv->tlb_mutex);

	return 0;
}

long ioctl_free_tlb(struct chardev_private *priv, struct tenstorrent_free_tlb __user *arg) {
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_free_tlb_in in = {0};
	struct tenstorrent_mmap_vma *mmap_vma;
	int ret;

	if (copy_from_user(&in, &arg->in, sizeof(in)))
		return -EFAULT;

	if (in.id >= TENSTORRENT_MAX_INBOUND_TLBS)
		return -EINVAL;

	mutex_lock(&priv->tlb_mutex);

	if (!test_bit(in.id, priv->tlbs)) {
		ret = -EPERM;
		goto unlock;
	}

	mutex_lock(&priv->vma_lock);
	list_for_each_entry(mmap_vma, &priv->vma_list, list) {
		if (mmap_vma->type == TT_VMA_TLB && mmap_vma->tlb.id == in.id) {
			// Found a VMA using this TLB.
			mutex_unlock(&priv->vma_lock);
			ret = -EBUSY;
			goto unlock;
		}
	}
	mutex_unlock(&priv->vma_lock);

	clear_bit(in.id, priv->tlbs);
	ret = tenstorrent_device_free_tlb(tt_dev, in.id);

unlock:
	mutex_unlock(&priv->tlb_mutex);
	return ret;
}

long ioctl_configure_tlb(struct chardev_private *priv,
			 struct tenstorrent_configure_tlb __user *arg) {
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_configure_tlb_in in = {0};
	long ret;

	if (copy_from_user(&in, &arg->in, sizeof(in)))
		return -EFAULT;

	if (in.id >= TENSTORRENT_MAX_INBOUND_TLBS)
		return -EINVAL;

	// Hold tlb_mutex across the check and the configure so the window
	// cannot be freed (and reallocated to another fd) in between.
	mutex_lock(&priv->tlb_mutex);

	if (test_bit(in.id, priv->tlbs))
		ret = tenstorrent_device_configure_tlb(tt_dev, in.id, &in.config);
	else
		ret = -EPERM;

	mutex_unlock(&priv->tlb_mutex);
	return ret;
}

// On kernels older than 5.8.0, EXPORT_TLB_DMABUF is unsupported.
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)

// dma_buf_export() and friends live in the DMA_BUF symbol namespace.
// Linux 6.13 changed MODULE_IMPORT_NS to take a string literal instead of a bare token.
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("DMA_BUF");
#else
MODULE_IMPORT_NS(DMA_BUF);
#endif

// Only an IOMMU that translates a device's DMA can take a mapping away from it:
// the device addresses the bus directly, so without one an unmap stops nothing.
static bool tt_dma_is_translated(struct device *dev)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);

	return domain && (domain->type & __IOMMU_DOMAIN_PAGING);
}

// Private data for a dma-buf that exports a TLB window's BAR aperture.
struct tt_tlb_dmabuf {
	struct tenstorrent_device *tt_dev;
	struct dma_buf *dmabuf;		// back-pointer for the revoke walk
	struct list_head list;		// node in tt_dev->dmabuf_exports
	u32 tlb_id;		// window this export holds a refcount on
	phys_addr_t phys;	// BAR physical address of the exported region
	size_t size;
	bool revoked;		// guarded by dmabuf->resv
};

static int tt_tlb_dmabuf_attach(struct dma_buf *dmabuf, struct dma_buf_attachment *attach)
{
	// We hand out a PCI BAR region with no backing struct page, so the
	// importer must be able to consume peer resources (peer-to-peer DMA).
	if (!attach->peer2peer)
		return -EOPNOTSUPP;

	// Unlocked read: a revoke racing with this is caught by pin and map.
	if (READ_ONCE(((struct tt_tlb_dmabuf *)dmabuf->priv)->revoked))
		return -ENODEV;

	return 0;
}

// A scatterlist entry's length (sg_dma_len) is a 32-bit unsigned int, so a
// single entry cannot describe a >=4 GiB segment (4 GiB truncates to 0).
// Split the contiguous BAR mapping across entries kept well under 4 GiB.
#define TT_TLB_DMABUF_SG_CHUNK SZ_1G

static struct sg_table *tt_tlb_dmabuf_map(struct dma_buf_attachment *attach, enum dma_data_direction dir)
{
	struct tt_tlb_dmabuf *priv = attach->dmabuf->priv;
	struct scatterlist *sg;
	struct sg_table *sgt;
	unsigned int nents;
	dma_addr_t addr;
	size_t off;
	int ret;
	int i;

	dma_resv_assert_held(attach->dmabuf->resv);

	if (priv->revoked)
		return ERR_PTR(-ENODEV);

	nents = DIV_ROUND_UP(priv->size, TT_TLB_DMABUF_SG_CHUNK);

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	ret = sg_alloc_table(sgt, nents, GFP_KERNEL);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}

	// Map the whole BAR region into the *importer's* DMA domain as one
	// contiguous IOVA. attach->dev is the importing device (e.g. the NIC),
	// supplied by the dma-buf core.
	addr = dma_map_resource(attach->dev, priv->phys, priv->size, dir, 0);
	if (dma_mapping_error(attach->dev, addr)) {
		sg_free_table(sgt);
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}

	// Describe the single contiguous IOVA with page-less entries, each
	// below the 32-bit sg length limit. Only the DMA address and length are
	// meaningful (there are no backing struct pages). Entry 0 holds the base
	// address, which tt_tlb_dmabuf_unmap() uses to release the whole range.
	off = 0;
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		size_t len = min_t(size_t, TT_TLB_DMABUF_SG_CHUNK, priv->size - off);

		sg_dma_address(sg) = addr + off;
		sg_dma_len(sg) = len;
		off += len;
	}

	atomic_inc(&priv->tt_dev->dmabuf_mappings);
	return sgt;
}

static void tt_tlb_dmabuf_unmap(struct dma_buf_attachment *attach, struct sg_table *sgt, enum dma_data_direction dir)
{
	struct tt_tlb_dmabuf *priv = attach->dmabuf->priv;

	dma_unmap_resource(attach->dev, sg_dma_address(sgt->sgl), priv->size, dir, 0);
	sg_free_table(sgt);
	kfree(sgt);

	// The DMA API may batch IOTLB invalidations, leaving the importer able to
	// reach the window for milliseconds. A reset waits on dmabuf_mappings to
	// know no importer can, so flush before counting this mapping as gone.
	if (tt_dma_is_translated(attach->dev))
		iommu_flush_iotlb_all(iommu_get_domain_for_dev(attach->dev));

	if (atomic_dec_and_test(&priv->tt_dev->dmabuf_mappings))
		wake_up_all(&priv->tt_dev->dmabuf_unmap_waitqueue);
}

static int tt_tlb_dmabuf_pin(struct dma_buf_attachment *attach)
{
	struct tt_tlb_dmabuf *priv = attach->dmabuf->priv;

	dma_resv_assert_held(attach->dmabuf->resv);

	// Refuse only an already-revoked export.
	if (priv->revoked)
		return -ENODEV;

	return 0;
}

static void tt_tlb_dmabuf_unpin(struct dma_buf_attachment *attach)
{
}

static void tt_tlb_dmabuf_release(struct dma_buf *dmabuf)
{
	struct tt_tlb_dmabuf *priv = dmabuf->priv;
	struct tenstorrent_device *tt_dev = priv->tt_dev;

	mutex_lock(&tt_dev->dmabuf_export_lock);
	list_del(&priv->list);
	mutex_unlock(&tt_dev->dmabuf_export_lock);

	// Drop this export's hold on the TLB window. If the owning fd is already
	// gone (FREE_TLB or close()), this returns the window to the pool. The
	// device reference taken at export time is what makes touching tt_dev
	// safe here even if the device was removed while the dma-buf was open.
	tenstorrent_tlb_export_put(priv->tt_dev, priv->tlb_id);
	put_device(&priv->tt_dev->dev);

	kfree(priv);
}

static const struct dma_buf_ops tt_tlb_dmabuf_ops = {
	.attach = tt_tlb_dmabuf_attach,
	.map_dma_buf = tt_tlb_dmabuf_map,
	.unmap_dma_buf = tt_tlb_dmabuf_unmap,
	.pin = tt_tlb_dmabuf_pin,
	.unpin = tt_tlb_dmabuf_unpin,
	.release = tt_tlb_dmabuf_release,
};

long ioctl_export_tlb_dmabuf(struct chardev_private *priv, struct tenstorrent_export_tlb_dmabuf __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_export_tlb_dmabuf in = {0};
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct tlb_descriptor tlb_desc = {0};
	struct tt_tlb_dmabuf *dmabuf_priv;
	struct dma_buf *dmabuf;
	resource_size_t bar_len;
	u64 region_size;
	u64 region_end;
	phys_addr_t phys;
	long ret;
	int fd;

	if (copy_from_user(&in, arg, sizeof(in)))
		return -EFAULT;

	if (in.argsz != sizeof(in))
		return -EINVAL;

	if (in.flags != 0)
		return -EINVAL;

	if (in.tlb_id >= TENSTORRENT_MAX_INBOUND_TLBS)
		return -EINVAL;

	if (!PAGE_ALIGNED(in.offset) || !PAGE_ALIGNED(in.size))
		return -EINVAL;

	if (!tt_dev->dev_class->describe_tlb)
		return -EINVAL;

	// The caller must own the TLB window it wants to export.
	mutex_lock(&priv->tlb_mutex);
	if (!test_bit(in.tlb_id, priv->tlbs)) {
		ret = -EPERM;
		goto unlock;
	}

	if (tt_dev->dev_class->describe_tlb(tt_dev, in.tlb_id, &tlb_desc)) {
		ret = -EINVAL;
		goto unlock;
	}

	// Resolve the exported sub-range [offset, offset + size) within the
	// window. size == 0 means "to the end of the window".
	if (in.offset >= tlb_desc.size || in.size > tlb_desc.size) {
		ret = -EINVAL;
		goto unlock;
	}

	region_size = in.size ? in.size : tlb_desc.size - in.offset;
	region_end = in.offset + region_size;	// no overflow: both <= tlb_desc.size

	if (region_end > tlb_desc.size) {
		ret = -EINVAL;
		goto unlock;
	}

	// The exported region must lie within the BAR (matches map_tlb_window()).
	bar_len = pci_resource_len(tt_dev->pdev, tlb_desc.bar);
	if (tlb_desc.bar_offset + region_end > bar_len) {
		ret = -EINVAL;
		goto unlock;
	}

	phys = pci_resource_start(tt_dev->pdev, tlb_desc.bar) + tlb_desc.bar_offset + in.offset;

	dmabuf_priv = kzalloc(sizeof(*dmabuf_priv), GFP_KERNEL);
	if (!dmabuf_priv) {
		ret = -ENOMEM;
		goto unlock;
	}

	dmabuf_priv->tt_dev = tt_dev;
	dmabuf_priv->tlb_id = in.tlb_id;
	dmabuf_priv->phys = phys;
	dmabuf_priv->size = region_size;
	// dmabuf back-pointer can only be set after the export succeeds (below).

	// Pin the device and the window for the lifetime of the dma-buf, so the
	// export survives FREE_TLB and close() of this fd. Both references are
	// dropped in tt_tlb_dmabuf_release(). Taken before dma_buf_export() so
	// the release callback -- reachable via dma_buf_put() on the error paths
	// below -- balances them. The window is still owned here (tlb_mutex is
	// held and ownership was verified above), so its refcount is >= 1.
	get_device(&tt_dev->dev);
	tenstorrent_tlb_export_get(tt_dev, in.tlb_id);

	exp_info.ops = &tt_tlb_dmabuf_ops;
	exp_info.size = region_size;
	exp_info.flags = O_RDWR | O_CLOEXEC;
	exp_info.priv = dmabuf_priv;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		tenstorrent_tlb_export_put(tt_dev, in.tlb_id);
		put_device(&tt_dev->dev);
		kfree(dmabuf_priv);
		ret = PTR_ERR(dmabuf);
		goto unlock;
	}

	dmabuf_priv->dmabuf = dmabuf;	// back-pointer for the revoke walk

	mutex_lock(&tt_dev->dmabuf_export_lock);
	list_add(&dmabuf_priv->list, &tt_dev->dmabuf_exports);
	mutex_unlock(&tt_dev->dmabuf_export_lock);

	mutex_unlock(&priv->tlb_mutex);

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}

	in.fd = fd;
	if (copy_to_user(arg, &in, sizeof(in))) {
		put_unused_fd(fd);
		dma_buf_put(dmabuf);
		return -EFAULT;
	}

	// Transfer the dma_buf's file reference to the new fd.
	fd_install(fd, dmabuf->file);

	return 0;

unlock:
	mutex_unlock(&priv->tlb_mutex);
	return ret;
}

void tenstorrent_revoke_tlb_dmabufs(struct tenstorrent_device *tt_dev)
{
	struct tt_tlb_dmabuf *exp;

	mutex_lock(&tt_dev->dmabuf_export_lock);
	list_for_each_entry(exp, &tt_dev->dmabuf_exports, list) {
		dma_resv_lock(exp->dmabuf->resv, NULL);

		if (!exp->revoked) {
			exp->revoked = true;
			dma_buf_invalidate_mappings(exp->dmabuf);
		}

		dma_resv_unlock(exp->dmabuf->resv);
	}
	mutex_unlock(&tt_dev->dmabuf_export_lock);
}

// How many imports one fd may hold. Each pins kernel memory that is charged to
// no process, and takes a range of the device's bus address space.
#define TT_MAX_DMABUF_IMPORTS 1024

// A dma-buf this fd has imported for its device's DMA.
struct tt_dmabuf_import {
	struct list_head list;		// node in chardev_private.dmabuf_imports
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;		// NULL once revoked; guarded by dmabuf->resv
	struct tenstorrent_device *tt_dev;	// the importing device
	dma_addr_t dma_address;		// what IMPORT_DMABUF returned
	u64 size;
	u32 id;
	bool pinned;
};

// Unmaps and returns only once the device can no longer reach the buffer. The
// DMA API may batch IOTLB invalidations, which would leave the translation
// usable for milliseconds after the unmap.
static void tt_dmabuf_import_unmap(struct tt_dmabuf_import *imp)
{
	struct dma_buf_attachment *attach = imp->attach;

	dma_resv_assert_held(attach->dmabuf->resv);

	dma_buf_unmap_attachment(attach, imp->sgt, DMA_BIDIRECTIONAL);
	imp->sgt = NULL;
	iommu_flush_iotlb_all(iommu_get_domain_for_dev(attach->dev));
}

// The exporter is moving or revoking the buffer. A device's DMA cannot be
// paused to wait for a new mapping, so the mapping is dropped for good, within
// the call as dma_buf_invalidate_mappings() requires, and userspace is told.
// Imports are per fd but events are per device, so the record names the import
// by its bus address.
static void tt_dmabuf_import_invalidate(struct dma_buf_attachment *attach)
{
	struct tt_dmabuf_import *imp = attach->importer_priv;
	struct tenstorrent_event event = {
		.type = TENSTORRENT_EVENT_TYPE_IMPORT_REVOKED,
		.data = { lower_32_bits(imp->dma_address), upper_32_bits(imp->dma_address),
			  lower_32_bits(imp->size), upper_32_bits(imp->size) },
	};

	dma_resv_assert_held(attach->dmabuf->resv);

	if (!imp->sgt)
		return;

	tt_dmabuf_import_unmap(imp);
	tenstorrent_push_event(imp->tt_dev, &event);
}

static const struct dma_buf_attach_ops tt_dmabuf_import_ops = {
	.allow_peer2peer = true,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	.invalidate_mappings = tt_dmabuf_import_invalidate,
#else
	.move_notify = tt_dmabuf_import_invalidate,
#endif
};

// For an exporter that cannot move the buffer (no .pin op), the dma-buf core
// keeps the mapping cached and only unmaps it here, so flush again.
static void tt_dmabuf_import_detach(struct dma_buf_attachment *attach)
{
	struct device *dev = attach->dev;

	dma_buf_detach(attach->dmabuf, attach);
	iommu_flush_iotlb_all(iommu_get_domain_for_dev(dev));
}

// Undoes ioctl_import_dmabuf() for an import that is not on any list.
static void tt_dmabuf_import_free(struct tt_dmabuf_import *imp)
{
	struct dma_buf_attachment *attach = imp->attach;
	struct dma_buf *dmabuf = attach->dmabuf;

	dma_resv_lock(dmabuf->resv, NULL);
	if (imp->sgt)
		tt_dmabuf_import_unmap(imp);
	if (imp->pinned)
		dma_buf_unpin(attach);
	dma_resv_unlock(dmabuf->resv);

	tt_dmabuf_import_detach(attach);
	dma_buf_put(dmabuf);
	kfree(imp);
}

// The device is given one address, so the mapping must be one bus range that
// covers the whole buffer.
static bool tt_sgt_is_one_range(struct sg_table *sgt, size_t size)
{
	dma_addr_t next = sg_dma_address(sgt->sgl);
	struct scatterlist *sg;
	int i;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		if (sg_dma_address(sg) != next)
			return false;
		next += sg_dma_len(sg);
	}
	return next - sg_dma_address(sgt->sgl) >= size;
}

// Waits for the exporter to finish moving or clearing the buffer. Caller holds
// dmabuf->resv.
static long tt_dmabuf_wait_kernel_fences(struct dma_buf *dmabuf)
{
	unsigned long timeout = msecs_to_jiffies(5000);
	long ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
	ret = dma_resv_wait_timeout(dmabuf->resv, DMA_RESV_USAGE_KERNEL, true, timeout);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
	ret = dma_resv_wait_timeout(dmabuf->resv, false, true, timeout);
#else
	ret = dma_resv_wait_timeout_rcu(dmabuf->resv, false, true, timeout);
#endif
	if (ret == 0)
		return -ETIMEDOUT;
	return ret < 0 ? ret : 0;
}

long ioctl_import_dmabuf(struct chardev_private *priv, struct tenstorrent_import_dmabuf __user *arg)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tenstorrent_import_dmabuf in = {0};
	struct dma_buf_attachment *attach;
	struct tt_dmabuf_import *imp;
	struct dma_buf *dmabuf;
	struct sg_table *sgt;
	long ret;
	int id;

	if (copy_from_user(&in, arg, sizeof(in)))
		return -EFAULT;

	if (in.argsz != sizeof(in) || in.flags != 0)
		return -EINVAL;

	if (!tt_dma_is_translated(&tt_dev->pdev->dev))
		return -EOPNOTSUPP;

	// Fails with -ENOSPC once the fd holds TT_MAX_DMABUF_IMPORTS imports.
	id = ida_alloc_range(&priv->import_ids, 1, TT_MAX_DMABUF_IMPORTS, GFP_KERNEL);
	if (id < 0)
		return id;

	dmabuf = dma_buf_get(in.dmabuf_fd);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto err_id;
	}

	// A device reaching its own BAR through its PCIe core is not
	// peer-to-peer.
	if (dmabuf->ops == &tt_tlb_dmabuf_ops && ((struct tt_tlb_dmabuf *)dmabuf->priv)->tt_dev == tt_dev) {
		ret = -EINVAL;
		goto err_put;
	}

	imp = kzalloc(sizeof(*imp), GFP_KERNEL);
	if (!imp) {
		ret = -ENOMEM;
		goto err_put;
	}

	attach = dma_buf_dynamic_attach(dmabuf, &tt_dev->pdev->dev, &tt_dmabuf_import_ops, imp);
	if (IS_ERR(attach)) {
		ret = PTR_ERR(attach);
		goto err_free;
	}
	imp->attach = attach;

	// Pinned where the exporter allows it, so the buffer does not move while
	// the device DMAs into it. An exporter that cannot pin (vfio-pci) still
	// works: if it moves or revokes the buffer, tt_dmabuf_import_invalidate()
	// drops the mapping for good.
	dma_resv_lock(dmabuf->resv, NULL);
	ret = dma_buf_pin(attach);
	if (ret && ret != -EOPNOTSUPP)
		goto err_unlock;
	imp->pinned = !ret;

	sgt = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto err_unpin;
	}
	imp->sgt = sgt;

	if (!tt_sgt_is_one_range(sgt, dmabuf->size)) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = tt_dmabuf_wait_kernel_fences(dmabuf);
	if (ret)
		goto err_unmap;

	imp->tt_dev = tt_dev;
	imp->dma_address = sg_dma_address(sgt->sgl);
	imp->size = dmabuf->size;
	in.dma_address = imp->dma_address;
	in.size = imp->size;
	dma_resv_unlock(dmabuf->resv);

	imp->id = id;
	in.id = id;
	mutex_lock(&priv->mutex);
	if (copy_to_user(arg, &in, sizeof(in))) {
		mutex_unlock(&priv->mutex);
		tt_dmabuf_import_free(imp);
		ida_free(&priv->import_ids, id);
		return -EFAULT;
	}
	list_add(&imp->list, &priv->dmabuf_imports);
	mutex_unlock(&priv->mutex);

	return 0;

err_unmap:
	tt_dmabuf_import_unmap(imp);
err_unpin:
	if (imp->pinned)
		dma_buf_unpin(attach);
err_unlock:
	dma_resv_unlock(dmabuf->resv);
	tt_dmabuf_import_detach(attach);
err_free:
	kfree(imp);
err_put:
	dma_buf_put(dmabuf);
err_id:
	ida_free(&priv->import_ids, id);
	return ret;
}

long ioctl_unimport_dmabuf(struct chardev_private *priv, struct tenstorrent_unimport_dmabuf __user *arg)
{
	struct tenstorrent_unimport_dmabuf in = {0};
	struct tt_dmabuf_import *imp;
	long ret = -ENOENT;

	if (copy_from_user(&in, arg, sizeof(in)))
		return -EFAULT;

	if (in.argsz != sizeof(in) || in.flags != 0 || in.reserved != 0)
		return -EINVAL;

	mutex_lock(&priv->mutex);
	list_for_each_entry(imp, &priv->dmabuf_imports, list) {
		if (imp->id == in.id) {
			list_del(&imp->list);
			tt_dmabuf_import_free(imp);
			ida_free(&priv->import_ids, in.id);
			ret = 0;
			break;
		}
	}
	mutex_unlock(&priv->mutex);

	return ret;
}

void tenstorrent_release_dmabuf_imports(struct chardev_private *priv)
{
	struct tt_dmabuf_import *imp, *tmp;

	list_for_each_entry_safe(imp, tmp, &priv->dmabuf_imports, list) {
		list_del(&imp->list);
		ida_free(&priv->import_ids, imp->id);
		tt_dmabuf_import_free(imp);
	}
}

// Whether the importer is known to stop reaching the buffer within bounded time
// of dma_buf_invalidate_mappings(). Before Linux 7.1 a move_notify op promised
// nothing: pinned RDMA importers only log a warning and keep their mapping, so
// only this driver's own imports are trusted there.
static bool tt_dmabuf_attach_revocable(struct dma_buf_attachment *attach)
{
	if (!tt_dma_is_translated(attach->dev))
		return false;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	return dma_buf_attach_revocable(attach);
#else
	return attach->importer_ops == &tt_dmabuf_import_ops;
#endif
}

static bool tt_tlb_dmabufs_revocable(struct tenstorrent_device *tt_dev)
{
	struct dma_buf_attachment *attach;
	struct tt_tlb_dmabuf *exp;
	bool revocable = true;

	lockdep_assert_held(&tt_dev->dmabuf_export_lock);

	list_for_each_entry(exp, &tt_dev->dmabuf_exports, list) {
		dma_resv_lock(exp->dmabuf->resv, NULL);
		list_for_each_entry(attach, &exp->dmabuf->attachments, node)
			revocable &= tt_dmabuf_attach_revocable(attach);
		dma_resv_unlock(exp->dmabuf->resv);
	}

	return revocable;
}

// How long a reset waits for importers to unmap revoked exports.
#define TT_REVOKE_UNMAP_TIMEOUT (5 * HZ)

int tenstorrent_revoke_tlb_dmabufs_for_reset(struct tenstorrent_device *tt_dev)
{
	bool revocable;

	mutex_lock(&tt_dev->dmabuf_export_lock);
	revocable = tt_tlb_dmabufs_revocable(tt_dev);
	mutex_unlock(&tt_dev->dmabuf_export_lock);

	if (!revocable)
		return -EBUSY;

	// An importer that cannot be revoked may map after the check. It keeps
	// its mapping, so the wait below times out and the reset is refused.
	tenstorrent_revoke_tlb_dmabufs(tt_dev);

	// Waiting for unmaps covers the importers' fences too: every importer here
	// is IOMMU-translated, and an unmapped, flushed mapping reaches nothing.
	if (!wait_event_timeout(tt_dev->dmabuf_unmap_waitqueue,
				atomic_read(&tt_dev->dmabuf_mappings) == 0,
				TT_REVOKE_UNMAP_TIMEOUT))
		return -ETIMEDOUT;

	return 0;
}

#else /* LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0) */

long ioctl_export_tlb_dmabuf(struct chardev_private *priv, struct tenstorrent_export_tlb_dmabuf __user *arg)
{
	return -EOPNOTSUPP;
}

void tenstorrent_revoke_tlb_dmabufs(struct tenstorrent_device *tt_dev)
{
}

int tenstorrent_revoke_tlb_dmabufs_for_reset(struct tenstorrent_device *tt_dev)
{
	return 0;
}

long ioctl_import_dmabuf(struct chardev_private *priv, struct tenstorrent_import_dmabuf __user *arg)
{
	return -EOPNOTSUPP;
}

long ioctl_unimport_dmabuf(struct chardev_private *priv, struct tenstorrent_unimport_dmabuf __user *arg)
{
	return -EOPNOTSUPP;
}

void tenstorrent_release_dmabuf_imports(struct chardev_private *priv)
{
}

#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0) */

// Is the mapping target range contained entirely with start - start+len?
// start and len must be page-aligned.
static bool vma_target_range(struct vm_area_struct *vma, u64 start, resource_size_t len)
{
	unsigned long mapping_len_pg = (vma->vm_end - vma->vm_start) >> PAGE_SHIFT;
	unsigned long mapping_end_pg = vma->vm_pgoff + mapping_len_pg;

	if (vma->vm_pgoff >= start >> PAGE_SHIFT
	    && mapping_end_pg <= (start + len) >> PAGE_SHIFT) {
		vma->vm_pgoff -= start >> PAGE_SHIFT;
		return true;
	} else {
		return false;
	}
}

static struct dmabuf *vma_dmabuf_target(struct chardev_private *priv,
					struct vm_area_struct *vma) {
	unsigned long dmabuf_index;
	struct dmabuf *dmabuf;

	if (vma->vm_pgoff < MMAP_OFFSET_DMA_BUF >> PAGE_SHIFT)
		// Not in DMA buffer offset range (too low).
		return NULL;

	dmabuf_index = (vma->vm_pgoff - (MMAP_OFFSET_DMA_BUF >> PAGE_SHIFT)) / (MMAP_SIZE_DMA_BUF >> PAGE_SHIFT);
	if (dmabuf_index >= TENSTORRENT_MAX_DMA_BUFS)
		// Not in DMA buffer offset range (too high).
		return NULL;

	dmabuf = lookup_dmabuf_by_index(priv, dmabuf_index);
	if (!dmabuf)
		// No allocated DMA buffer for that index.
		return NULL;

	if (vma_target_range(vma, dmabuf_mapping_start(dmabuf_index), dmabuf->size))
		return dmabuf;
	else
		// Allocated DMA buffer does not cover requested size.
		return NULL;
}

static void tenstorrent_vma_open(struct vm_area_struct *vma)
{
	struct chardev_private *priv;
	struct tenstorrent_mmap_vma *old_mmap_vma;
	struct tenstorrent_mmap_vma *new_mmap_vma;

	old_mmap_vma = vma->vm_private_data;
	if (!old_mmap_vma)
		return;

	if (!vma->vm_file)
		return;

	priv = vma->vm_file->private_data;
	if (!priv)
		return;

	new_mmap_vma = kzalloc(sizeof(*new_mmap_vma), GFP_KERNEL);
	if (!new_mmap_vma) {
		dev_err_ratelimited(&priv->device->pdev->dev, "Failed to allocate mmap_vma on fork()\n");
		zap_special_vma_range(vma, vma->vm_start, vma->vm_end - vma->vm_start);
		vma->vm_private_data = NULL;
		return;
	}

	new_mmap_vma->vma = vma;
	new_mmap_vma->type = old_mmap_vma->type;
	new_mmap_vma->cache_mode = old_mmap_vma->cache_mode;

	if (old_mmap_vma->type == TT_VMA_BAR) {
		new_mmap_vma->bar = old_mmap_vma->bar;
	} else { // TT_VMA_TLB
		new_mmap_vma->tlb = old_mmap_vma->tlb;
	}

	mutex_lock(&priv->vma_lock);
	list_add(&new_mmap_vma->list, &priv->vma_list);
	mutex_unlock(&priv->vma_lock);

	vma->vm_private_data = new_mmap_vma;
}

static void tenstorrent_vma_close(struct vm_area_struct *vma)
{
	struct chardev_private *priv;
	struct tenstorrent_mmap_vma *mmap_vma;

	if (!vma->vm_file)
		return;

	priv = vma->vm_file->private_data;
	if (!priv)
		return;

	mmap_vma = vma->vm_private_data;
	if (!mmap_vma)
		return;

	// Safe even if tenstorrent_vma_zap() already called list_del_init().
	mutex_lock(&priv->vma_lock);
	list_del(&mmap_vma->list);
	mutex_unlock(&priv->vma_lock);

	kfree(mmap_vma);
}

static const struct vm_operations_struct bar_vma_ops = {
	.open = tenstorrent_vma_open,
	.close = tenstorrent_vma_close,
};

static int map_pci_bar(struct chardev_private *priv, struct vm_area_struct *vma,
		       unsigned int bar, enum bar_mapping_type cache_mode)
{
	struct pci_dev *pdev = priv->device->pdev;
	resource_size_t bar_start = pci_resource_start(pdev, bar);
	resource_size_t bar_len = pci_resource_len(pdev, bar);
	struct tenstorrent_mmap_vma *mmap_vma;
	int ret;

	mmap_vma = kzalloc(sizeof(*mmap_vma), GFP_KERNEL);
	if (!mmap_vma)
		return -ENOMEM;

	ret = vm_iomap_memory(vma, bar_start, bar_len);
	if (ret) {
		kfree(mmap_vma);
		return ret;
	}

	mmap_vma->vma = vma;
	mmap_vma->type = TT_VMA_BAR;
	mmap_vma->cache_mode = cache_mode;
	mmap_vma->bar.bar_index = bar;
	mmap_vma->bar.offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	mmap_vma->bar.size = vma->vm_end - vma->vm_start;

	mutex_lock(&priv->vma_lock);
	list_add(&mmap_vma->list, &priv->vma_list);
	mutex_unlock(&priv->vma_lock);

	vma->vm_ops = &bar_vma_ops;
	vma->vm_private_data = mmap_vma;

	return 0;
}


static int tlb_vma_may_split(struct vm_area_struct *vma, unsigned long address)
{
	// Forbid splitting TLB windows.
	return -EINVAL;
}

static const struct vm_operations_struct tlb_vm_ops = {
	.open = tenstorrent_vma_open,
	.close = tenstorrent_vma_close,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	.may_split = tlb_vma_may_split,
#else
	.split = tlb_vma_may_split,
#endif
};

static int map_tlb_window(struct chardev_private *priv, struct vm_area_struct *vma,
			  enum bar_mapping_type cache_mode)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct tlb_descriptor tlb_desc = {0};
	struct tenstorrent_mmap_vma *mmap_vma;
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long pfn;
	bool bar4 = offset >= BAR0_SIZE;
	phys_addr_t bar_start;
	int i;
	int id = -1;
	int ret = 0;
	u64 total_tlbs = 0;

	if (!tt_dev->dev_class->describe_tlb)
		return -EINVAL;

	if (tt_dev->dev_class->tlb_kinds == 0)
		return -EINVAL;

	for (i = 0; i < tt_dev->dev_class->tlb_kinds; ++i)
		total_tlbs += tt_dev->tlb_counts[i];

	if (bar4)
		offset -= BAR0_SIZE;

	// Find the window matching the requested offset.
	for (i = 0; i < total_tlbs; ++i) {
		if (tt_dev->dev_class->describe_tlb(tt_dev, i, &tlb_desc))
			return -EINVAL;

		if (tlb_desc.bar_offset == offset && (tlb_desc.bar == 4) == bar4) {
			id = i;
			break;
		}
	}

	if (id < 0)
		return -EINVAL;

	if (size > tlb_desc.size)
		return -EINVAL;

	// tlb_mutex (not priv->mutex) so the mmap path never nests the general
	// per-fd mutex inside mmap_lock; priv->mutex is held across uaccess
	// elsewhere (e.g. ALLOCATE_DMA_BUF), which nests it outside mmap_lock.
	mutex_lock(&priv->tlb_mutex);

	if (!test_bit(id, priv->tlbs)) {
		ret = -EPERM;
		goto unlock;
	}


	if (tlb_desc.bar_offset + size > pci_resource_len(tt_dev->pdev, tlb_desc.bar)) {
		ret = -ENXIO;
		goto unlock;
	}

	mmap_vma = kzalloc(sizeof(*mmap_vma), GFP_KERNEL);
	if (!mmap_vma) {
		ret = -ENOMEM;
		goto unlock;
	}

	bar_start = pci_resource_start(tt_dev->pdev, tlb_desc.bar);
	pfn = (bar_start + tlb_desc.bar_offset) >> PAGE_SHIFT;

	if (io_remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot)) {
		kfree(mmap_vma);
		ret = -EAGAIN;
		goto unlock;
	}

	vma->vm_ops = &tlb_vm_ops;
	vma->vm_private_data = mmap_vma;

	// Track the mapping.
	mmap_vma->vma = vma;
	mmap_vma->type = TT_VMA_TLB;
	mmap_vma->cache_mode = cache_mode;
	mmap_vma->tlb.id = id;

	mutex_lock(&priv->vma_lock);
	list_add(&mmap_vma->list, &priv->vma_list);
	mutex_unlock(&priv->vma_lock);

unlock:
	mutex_unlock(&priv->tlb_mutex);
	return ret;
}

int tenstorrent_mmap(struct chardev_private *priv, struct vm_area_struct *vma)
{
	struct pci_dev *pdev = priv->device->pdev;

	// The mmap path must never take priv->mutex: we are called with
	// mmap_lock held, and priv->mutex is held across uaccess elsewhere
	// (e.g. ALLOCATE_DMA_BUF), which nests it outside mmap_lock.
	// Taking it here would complete an ABBA deadlock cycle.
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
	lockdep_assert_not_held(&priv->mutex);
#endif

	// We multiplex various mappable entities into a single character
	// device using the mapping offset to determine which entity you get.
	// Each mapping must be contained within a single entity.
	// - PCI BAR 0/2/4 uncacheable mapping
	// - PCI BAR 0/2/4 write-combining mapping
	// - DMA buffer mapping

	if (vma_target_range(vma, MMAP_OFFSET_RESOURCE0_UC, pci_resource_len(pdev, 0))) {
		vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 0, BAR_MAPPING_UC);

	} else if (vma_target_range(vma, MMAP_OFFSET_RESOURCE0_WC, pci_resource_len(pdev, 0))) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 0, BAR_MAPPING_WC);

	} else if (vma_target_range(vma, MMAP_OFFSET_RESOURCE1_UC, pci_resource_len(pdev, 2))) {
		vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 2, BAR_MAPPING_UC);

	} else if (vma_target_range(vma, MMAP_OFFSET_RESOURCE1_WC, pci_resource_len(pdev, 2))) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 2, BAR_MAPPING_WC);

	} else if (vma_target_range(vma, MMAP_OFFSET_RESOURCE2_UC, pci_resource_len(pdev, 4))) {
		vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 4, BAR_MAPPING_UC);

	} else if (vma_target_range(vma, MMAP_OFFSET_RESOURCE2_WC, pci_resource_len(pdev, 4))) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		return map_pci_bar(priv, vma, 4, BAR_MAPPING_WC);

	} else if (vma_target_range(vma, MMAP_OFFSET_TLB_UC, MMAP_RESOURCE_SIZE)) {
		vma->vm_page_prot = pgprot_device(vma->vm_page_prot);
		return map_tlb_window(priv, vma, BAR_MAPPING_UC);

	} else if (vma_target_range(vma, MMAP_OFFSET_TLB_WC, MMAP_RESOURCE_SIZE)) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		return map_tlb_window(priv, vma, BAR_MAPPING_WC);

	} else {
		struct dmabuf *dmabuf = vma_dmabuf_target(priv, vma);
		if (dmabuf != NULL)
			return dma_mmap_coherent(&pdev->dev, vma, dmabuf->ptr,
						 dmabuf->phys, dmabuf->size);
		else
			return -EINVAL;
	}
}

void tenstorrent_memory_cleanup(struct chardev_private *priv)
{
	struct tenstorrent_device *tt_dev = priv->device;
	struct pinned_page_range *pinning, *tmp_pinning;
	struct hlist_node *tmp_dmabuf;
	struct dmabuf *dmabuf;
	unsigned int i;
	struct peer_resource_mapping *peer_mapping, *tmp_peer_mapping;

	mutex_lock(&priv->mutex);

	hash_for_each_safe(priv->dmabufs, i, tmp_dmabuf, dmabuf, hash_chain) {
		dma_free_coherent(&tt_dev->pdev->dev, dmabuf->size, dmabuf->ptr, dmabuf->phys);
		teardown_outbound_iatu(priv, dmabuf->outbound_iatu_region);
		hash_del(&dmabuf->hash_chain);
		kfree(dmabuf);
	}

	list_for_each_entry_safe(pinning, tmp_pinning, &priv->pinnings, list) {
		unpin_pinned_page_range(priv, pinning);
	}

	list_for_each_entry_safe(peer_mapping, tmp_peer_mapping, &priv->peer_mappings, list) {
		dma_unmap_resource(&priv->device->pdev->dev, peer_mapping->mapped_address, peer_mapping->size, DMA_BIDIRECTIONAL, 0);

		list_del(&peer_mapping->list);
		kfree(peer_mapping);
	}

	tenstorrent_release_dmabuf_imports(priv);

	mutex_unlock(&priv->mutex);
}

// Zap all TLB and BAR mappings for this device, to prevent userspace from
// accessing device memory after the device has been reset.
void tenstorrent_vma_zap(struct tenstorrent_device *tt_dev)
{
	struct chardev_private *priv;

	mutex_lock(&tt_dev->chardev_mutex);
	list_for_each_entry(priv, &tt_dev->open_fds_list, open_fd) {
		// Lock ordering: mmap_lock must be acquired before vma_lock. This is
		// established by the kernel calling our vma_open, vma_close callbacks
		// with mmap_lock held (fork and munmap, respectively). If we violate
		// this (lock vma_lock, then mmap_lock), we risk deadlock: A (munmap)
		// holds mmap_lock, wants vma_lock; B (reset) holds vma_lock, wants
		// mmap_lock. Pattern from VFIO's vfio_pci_zap_and_vma_lock() prior to
		// aac6db75a9fc2c7a6f73e152df8f15101dda38e6.
		while (1) {
			struct tenstorrent_mmap_vma *mmap_vma, *tmp;
			struct mm_struct *mm = NULL;

			mutex_lock(&priv->vma_lock);

			// Find a valid mm_struct. Skip VMAs whose mm is being destroyed.
			while (!list_empty(&priv->vma_list)) {
				mmap_vma = list_first_entry(&priv->vma_list, struct tenstorrent_mmap_vma, list);
				mm = mmap_vma->vma->vm_mm;

				if (mmget_not_zero(mm))
					break;	// We have a valid mm_struct.

				// Process exiting - kernel will call the VMA close callback.
				// Detach from list; vma_close will free the structure.
				list_del_init(&mmap_vma->list);
				mm = NULL;
			}

			if (!mm) {
				// No more VMAs to zap for this fd.
				mutex_unlock(&priv->vma_lock);
				break;
			}

			// We have a valid mm with a reference. Drop vma_lock before
			// acquiring mmap_lock to maintain lock ordering.
			mutex_unlock(&priv->vma_lock);
			mmap_read_lock(mm);
			mutex_lock(&priv->vma_lock);

			// Zap all VMAs belonging to this mm_struct.
			list_for_each_entry_safe(mmap_vma, tmp, &priv->vma_list, list) {
				struct vm_area_struct *vma = mmap_vma->vma;

				if (vma->vm_mm != mm)
					continue;	// Skip VMAs from other processes.

				// Detach from list but keep structure alive for vma_close.
				list_del_init(&mmap_vma->list);

				zap_special_vma_range(vma, vma->vm_start,
						      vma->vm_end - vma->vm_start);
			}

			mutex_unlock(&priv->vma_lock);
			mmap_read_unlock(mm);
			mmput(mm);
		}
	}
	mutex_unlock(&tt_dev->chardev_mutex);
}
