// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2025-2026, Advanced Micro Devices, Inc.
 */

#include "drm/amdxdna_accel.h"
#include <drm/drm_device.h>
#include <drm/drm_print.h>
#include <linux/iosys-map.h>
#include <linux/overflow.h>
#include <linux/pagemap.h>
#include <linux/scatterlist.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/vmalloc.h>
#include <xen/xen.h>

#include "amdxdna_gem.h"
#include "amdxdna_drv.h"
#include "amdxdna_ubuf.h"

/*
 * Check that the VMAs of @mm cover the range of @va_ent with no hole and map
 * the same memory, see amdxdna_ubuf_hmm_register(). Set @writable if all of
 * them are writable, and @pfnmap if one is VM_PFNMAP or VM_IO. The caller
 * holds the mmap lock.
 */
static int amdxdna_ubuf_check_vmas(struct mm_struct *mm,
				   struct amdxdna_drm_va_entry *va_ent,
				   bool *writable, bool *pfnmap)
{
	unsigned long addr, end = va_ent->vaddr + va_ent->len;
	struct vm_area_struct *vma;
	struct file *file = NULL;

	*writable = true;
	*pfnmap = false;
	for (addr = va_ent->vaddr; addr < end; addr = vma->vm_end) {
		vma = vma_lookup(mm, addr);
		if (!vma || (addr != va_ent->vaddr && vma->vm_file != file))
			return -EINVAL;
		file = vma->vm_file;
		if (!(vma->vm_flags & VM_WRITE))
			*writable = false;
		if (vma->vm_flags & (VM_PFNMAP | VM_IO))
			*pfnmap = true;
	}

	return 0;
}

/*
 * Register the range of @va_ent for HMM tracking. Set @populate if the range
 * has to be faulted in and flushed before the device uses it: the NPU cannot
 * fault pages in itself, a page the application never wrote is either not
 * mapped or mapped to the read-only zero page, which a device write cannot
 * use, and an aie2 NPU does not snoop the CPU caches.
 *
 * A read-only range is populated too, for read access: the device cannot read
 * a page that is not mapped either, and on aie2 the CPU caches of the pages it
 * reads have to be written back. Only a VM_PFNMAP/VM_IO mapping is not, which
 * hmm_range_fault() cannot handle. That is how exporters map a dma-buf
 * (dma-heap system and cma, udmabuf from Linux 6.11, DRM GEM shmem): its
 * memory has to be imported as a BO from the dma-buf fd, not passed as a user
 * pointer to its mmap(). Pages such an exporter maps lazily stay missing until
 * the CPU touches them, and once the exporter moves or evicts the buffer, the
 * driver cannot fault it in again.
 *
 * The range may span several VMAs, as long as they cover it with no hole and
 * map the same memory: one file, or anonymous memory. A VMM builds a guest
 * buffer that way, by mremap()ing the guest memory slices that back it next
 * to each other. It is writable only if all of them are, and populated only if
 * none is VM_PFNMAP/VM_IO. The same memory keeps one answer, for the whole
 * range, to whether its pages are in the kernel's direct map, see
 * amdxdna_hmm_flush_range().
 */
static int amdxdna_ubuf_hmm_register(struct amdxdna_client *client,
				     struct amdxdna_gem_obj *abo,
				     struct amdxdna_drm_va_entry *va_ent,
				     bool *populate)
{
	bool writable, pfnmap;
	int ret;

	mmap_write_lock(client->mm);
	ret = amdxdna_ubuf_check_vmas(client->mm, va_ent, &writable, &pfnmap);
	if (!ret)
		ret = amdxdna_hmm_register(abo, client->mm, va_ent->vaddr,
					   va_ent->len, writable);
	mmap_write_unlock(client->mm);
	*populate = !pfnmap;

	return ret;
}

/*
 * Fail if the range was unmapped while the BO was created: an unmapped range
 * is never faulted in again, so the BO could not be used. Any other
 * invalidation meanwhile only marked the range invalid, as the BO has no
 * hmm_ctx before it is opened: opening it queues it for the next submit.
 */
static int amdxdna_ubuf_check_mapped(struct amdxdna_gem_obj *abo)
{
	struct amdxdna_dev *xdna = to_xdna_dev(to_gobj(abo)->dev);
	struct amdxdna_umap *mapp;
	int ret = 0;

	down_write(&xdna->notifier_lock);
	if (list_empty(&abo->mem.umap_list))
		ret = -EFAULT;
	list_for_each_entry(mapp, &abo->mem.umap_list, node) {
		if (mapp->unmapped) {
			ret = -EFAULT;
			break;
		}
	}
	up_write(&xdna->notifier_lock);

	return ret;
}

static void amdxdna_gem_ubuf_obj_free(struct drm_gem_object *gobj)
{
	struct amdxdna_dev *xdna = to_xdna_dev(gobj->dev);
	struct amdxdna_gem_obj *abo = to_xdna_obj(gobj);

	/* No notifier survives this, so no new work can be queued. */
	amdxdna_hmm_unreg_umaps(abo, true);
	cancel_work_sync(&abo->hmm_unreg_work);

	down_write(&xdna->notifier_lock);
	list_del_init(&abo->node);
	up_write(&xdna->notifier_lock);

	/* Without PASID, see amdxdna_ubuf_pin_iova(). */
	amdxdna_dma_unmap_bo(xdna, abo);
	if (abo->mem.sgt) {
		sg_free_table(abo->mem.sgt);
		kfree(abo->mem.sgt);
	}

	/* Pinned pages, see amdxdna_ubuf_pin(). */
	if (abo->mem.kva)
		vunmap(abo->mem.kva);
	/*
	 * Written through the kernel mapping or by the device, not through
	 * any PTE: mark the pages dirty, unless the BO is read-only.
	 */
	if (abo->mem.nr_pages && !abo->mem.foreign)
		unpin_user_pages_dirty_lock(abo->mem.pages, abo->mem.nr_pages,
					    !abo->readonly);
	kvfree(abo->mem.pages);
	if (abo->mem.mm) {
		atomic64_sub(abo->mem.charged_pages, &abo->mem.mm->pinned_vm);
		mmdrop(abo->mem.mm);
	}

	drm_gem_object_release(gobj);
	amdxdna_gem_destroy_obj(abo);
}

/*
 * Only a DEV_HEAP or CMD user pointer BO has a kernel mapping, made when it is
 * created, see amdxdna_ubuf_pin(), and kept until it is freed.
 */
static int amdxdna_gem_ubuf_obj_vmap(struct drm_gem_object *gobj, struct iosys_map *map)
{
	struct amdxdna_gem_obj *abo = to_xdna_obj(gobj);

	if (!abo->mem.kva)
		return -EOPNOTSUPP;

	iosys_map_set_vaddr(map, abo->mem.kva);
	return 0;
}

static void amdxdna_gem_ubuf_obj_vunmap(struct drm_gem_object *gobj, struct iosys_map *map)
{
	/* The mapping lasts until amdxdna_gem_ubuf_obj_free(). */
}

static struct dma_buf *amdxdna_gem_ubuf_obj_export(struct drm_gem_object *gobj, int flags)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static const struct drm_gem_object_funcs amdxdna_gem_ubuf_obj_funcs = {
	.free = amdxdna_gem_ubuf_obj_free,
	.open = amdxdna_gem_obj_open,
	.close = amdxdna_gem_obj_close,
	.export = amdxdna_gem_ubuf_obj_export,
	.vmap = amdxdna_gem_ubuf_obj_vmap,
	.vunmap = amdxdna_gem_ubuf_obj_vunmap,
};

/*
 * Map the pages of @abo in the kernel, at its creation, with no lock held.
 * Mapped on first use, from amdxdna_gem_vmap() with abo->lock held, vmap()
 * could allocate into reclaim, which can unmap these pages (a pin does not
 * keep shmem pages mapped) and so run the MMU notifier of this BO, which waits
 * for every running job of the client, with the lock held all along.
 */
static int amdxdna_ubuf_vmap(struct amdxdna_gem_obj *abo)
{
	abo->mem.kva = vmap(abo->mem.pages, abo->mem.nr_pages, VM_MAP, PAGE_KERNEL);
	return abo->mem.kva ? 0 : -ENOMEM;
}

/*
 * Pin the pages of a user pointer BO, for @write access, and map them in the
 * kernel if @kmap: the driver reads and writes a DEV_HEAP or CMD BO through a
 * kernel virtual address (commands, and the DEV BOs carved out of a heap), as
 * for the shmem BOs of these types. A guest's virtio-gpu driver passes guest
 * memory this way. Without PASID every user pointer BO is pinned, see
 * amdxdna_ubuf_pin_iova().
 *
 * The pin is long-term and lasts until the BO is freed: amdxdna_gem_vmap()
 * keeps the mapping that long too. Pinning in .vmap instead would not pin for
 * any less, and would fault the range in with abo->lock held: faulting can
 * enter reclaim, whose MMU notifiers wait for every running job of the
 * client, all with the lock held. The range's notifier is registered before
 * and, with PASID, the range is faulted in after, over the pinned pages: they
 * are the ones the device reaches through PASID. A long-term pin keeps them
 * from being migrated, freed, merged by KSM or shared with a fork() child.
 * Reclaim may still unmap a shmem page, which invalidates the range; the next
 * submit faults the same page back in. Only the application itself can make
 * its range map other pages, by unmapping or discarding it (munmap(),
 * MADV_DONTNEED, a hole punched in a memfd), which leaves the kernel mapping,
 * and without PASID the device's, on the old pages. Charged to RLIMIT_MEMLOCK.
 */
static int amdxdna_ubuf_pin(struct amdxdna_gem_obj *abo,
			    struct amdxdna_drm_va_entry *va_ent, u32 num_entries,
			    bool write, bool kmap)
{
	struct amdxdna_dev *xdna = to_xdna_dev(to_gobj(abo)->dev);
	unsigned long npages = abo->mem.size >> PAGE_SHIFT;
	unsigned long lock_limit, new_pinned, done = 0;
	struct page **pages;
	long pinned;
	u32 i;

	if (!can_do_mlock())
		return -EPERM;
	if (npages > INT_MAX)
		return -EINVAL;

	abo->mem.mm = current->mm;
	mmgrab(abo->mem.mm);
	lock_limit = rlimit(RLIMIT_MEMLOCK) >> PAGE_SHIFT;
	new_pinned = atomic64_add_return(npages, &abo->mem.mm->pinned_vm);
	if (new_pinned > lock_limit && !capable(CAP_IPC_LOCK)) {
		/* At once, not at free: other pinners of the mm see the count. */
		atomic64_sub(npages, &abo->mem.mm->pinned_vm);
		XDNA_DBG(xdna, "New pin %lu, limit %lu", new_pinned, lock_limit);
		return -ENOMEM;
	}
	abo->mem.charged_pages = npages;

	pages = kvcalloc(npages, sizeof(*pages), GFP_KERNEL | __GFP_NOWARN);
	if (!pages)
		return -ENOMEM;

	for (i = 0; i < num_entries; i++) {
		unsigned long n = va_ent[i].len >> PAGE_SHIFT;

		pinned = pin_user_pages_fast(va_ent[i].vaddr, n,
					     (write ? FOLL_WRITE : 0) | FOLL_LONGTERM,
					     &pages[done]);
		if (pinned > 0)
			done += pinned;
		if (pinned != n) {
			if (done)
				unpin_user_pages(pages, done);
			kvfree(pages);
			return pinned < 0 ? pinned : -EFAULT;
		}
	}
	abo->mem.pages = pages;
	abo->mem.nr_pages = npages;

	return kmap ? amdxdna_ubuf_vmap(abo) : 0;
}

/*
 * Xen foreign guest memory, which a device model such as QEMU maps with privcmd
 * (IOCTL_PRIVCMD_MMAPBATCH), is VM_IO | VM_PFNMAP: pin_user_pages() fails on
 * it. In an auto-translated (PVH) dom0, privcmd keeps the local pages the
 * foreign frames are mapped at in vma->vm_private_data, (void *)1 in a PV dom0,
 * which has none. privcmd's vm_ops are not exported to compare with: recognize
 * its VMAs from that state. Return the page array and its length in @count.
 */
static struct page **amdxdna_xen_foreign_pages(struct vm_area_struct *vma,
					       unsigned long *count)
{
	struct page **pages;

	if (!xen_domain())
		return NULL;
	if ((vma->vm_flags & (VM_IO | VM_PFNMAP)) != (VM_IO | VM_PFNMAP))
		return NULL;

	pages = vma->vm_private_data;
	if (!pages || pages == (struct page **)1)
		return NULL;

	*count = vma_pages(vma);
	return pages;
}

/*
 * Take the pages of @va_ent, Xen foreign memory, from privcmd's page arrays
 * instead of pinning them, as the device model's mapping holds them. An entry
 * may span several privcmd VMAs, one after the other. The BO must not outlive
 * that mapping: no MMU notifier tells when the device model unmaps it. Called
 * with the mmap lock held.
 */
static int amdxdna_ubuf_borrow_foreign(struct amdxdna_client *client,
				       struct amdxdna_gem_obj *abo,
				       struct amdxdna_drm_va_entry *va_ent,
				       u32 num_entries, bool *writable)
{
	unsigned long npages = abo->mem.size >> PAGE_SHIFT;
	unsigned long done = 0;
	struct page **pages;
	u32 i;

	if (npages > INT_MAX)
		return -EINVAL;

	pages = kvcalloc(npages, sizeof(*pages), GFP_KERNEL | __GFP_NOWARN);
	if (!pages)
		return -ENOMEM;

	*writable = true;
	for (i = 0; i < num_entries; i++) {
		unsigned long addr = va_ent[i].vaddr, end = addr + va_ent[i].len;

		while (addr < end) {
			struct vm_area_struct *vma = vma_lookup(client->mm, addr);
			unsigned long count, off, n;
			struct page **fpages;

			fpages = vma ? amdxdna_xen_foreign_pages(vma, &count) : NULL;
			if (!fpages) {
				kvfree(pages);
				return -EINVAL;
			}
			if (!(vma->vm_flags & VM_WRITE))
				*writable = false;

			off = (addr - vma->vm_start) >> PAGE_SHIFT;
			n = (min(end, vma->vm_end) - addr) >> PAGE_SHIFT;
			if (off + n > count) {
				kvfree(pages);
				return -EINVAL;
			}
			memcpy(&pages[done], &fpages[off], n * sizeof(*pages));
			done += n;
			addr += n << PAGE_SHIFT;
		}
	}

	abo->mem.pages = pages;
	abo->mem.nr_pages = npages;
	abo->mem.foreign = true;
	return 0;
}

/*
 * Without PASID, the device reaches a user pointer BO through the driver's
 * own IOMMU domain (force_iova), which maps the pages it is given, not the
 * ranges: pin them until the BO is freed, with write access only if every VMA
 * of the ranges is writable (the device mapping is read-only otherwise), and
 * build the table amdxdna_dma_map_bo() maps when the BO is opened. The pages
 * of several ranges go in one table, at one device address. Xen foreign
 * memory is not pinned but borrowed, see amdxdna_ubuf_borrow_foreign(). Flush
 * the pages, as for any new BO: nothing faults them in or flushes them at
 * submit.
 *
 * No MMU notifier follows the ranges: if the application makes them map other
 * pages (munmap(), MADV_DONTNEED), the device keeps using the pinned ones, as
 * with any pinned user pointer.
 */
static int amdxdna_ubuf_pin_iova(struct amdxdna_client *client,
				 struct amdxdna_gem_obj *abo,
				 struct amdxdna_drm_va_entry *va_ent,
				 u32 num_entries, bool kmap)
{
	struct amdxdna_dev *xdna = client->xdna;
	bool writable = true, w, pfnmap, foreign;
	struct vm_area_struct *vma;
	unsigned long count;
	struct sg_table *sgt;
	int ret = 0;
	u32 i;

	/* All foreign, or all pinned: free tells them apart by mem.foreign. */
	mmap_read_lock(client->mm);
	vma = vma_lookup(client->mm, va_ent[0].vaddr);
	foreign = vma && amdxdna_xen_foreign_pages(vma, &count);
	if (foreign) {
		ret = amdxdna_ubuf_borrow_foreign(client, abo, va_ent, num_entries,
						  &writable);
	} else {
		for (i = 0; i < num_entries && !ret; i++) {
			ret = amdxdna_ubuf_check_vmas(client->mm, &va_ent[i], &w,
						      &pfnmap);
			writable &= w;
		}
	}
	mmap_read_unlock(client->mm);
	if (ret)
		return ret;

	/* The driver writes a DEV_HEAP or CMD BO itself. */
	abo->readonly = !writable;
	if (!foreign)
		ret = amdxdna_ubuf_pin(abo, va_ent, num_entries, writable || kmap, kmap);
	else if (kmap)
		ret = writable ? amdxdna_ubuf_vmap(abo) : -EINVAL;
	if (ret)
		return ret;

	sgt = kzalloc_obj(*sgt);
	if (!sgt)
		return -ENOMEM;

	ret = sg_alloc_table_from_pages(sgt, abo->mem.pages, abo->mem.nr_pages,
					0, abo->mem.size, GFP_KERNEL);
	if (ret) {
		kfree(sgt);
		return ret;
	}
	abo->mem.sgt = sgt;

	amdxdna_flush_new_pages(xdna, abo->mem.pages, abo->mem.nr_pages);
	return 0;
}

struct amdxdna_gem_obj *amdxdna_alloc_ubuf_bo(struct amdxdna_client *client,
					      struct amdxdna_drm_create_bo *args,
					      u32 num_entries, void __user *va_entries)
{
	/* The driver maps DEV_HEAP and CMD BOs in the kernel. */
	bool kmap = args->type == AMDXDNA_BO_DEV_HEAP || args->type == AMDXDNA_BO_CMD;
	struct amdxdna_dev *xdna = client->xdna;
	struct amdxdna_drm_va_entry *va_ent;
	struct amdxdna_gem_obj *abo;
	bool populate = false;
	size_t bufsize, end;
	long ret;
	u32 i;

	/*
	 * Without PASID, only an IOMMU domain of the driver's own can map the
	 * pages of a user range for the device; the device would need
	 * physically contiguous memory otherwise.
	 */
	if (!amdxdna_pasid_on(client) && !amdxdna_iova_on(xdna))
		return ERR_PTR(-EOPNOTSUPP);

	/*
	 * With PASID the device reaches the BO at its user address, a single
	 * range. Without, the IOMMU maps the pages of several ranges to one
	 * device address: a Xen device model passes a guest buffer as the
	 * pieces of its mapcache that hold it.
	 */
	if (!num_entries || (num_entries > 1 && amdxdna_pasid_on(client)))
		return ERR_PTR(-EINVAL);

	if (current->mm != client->mm)
		return ERR_PTR(-EINVAL);

	/* The number of entries comes from user space: fail quietly. */
	va_ent = kvcalloc(num_entries, sizeof(*va_ent), GFP_KERNEL | __GFP_NOWARN);
	if (!va_ent)
		return ERR_PTR(-ENOMEM);

	if (copy_from_user(va_ent, va_entries, array_size(num_entries, sizeof(*va_ent)))) {
		XDNA_DBG(xdna, "Access va entries failed");
		ret = -EINVAL;
		goto free_ent;
	}

	for (i = 0, bufsize = 0; i < num_entries; i++) {
		if (!IS_ALIGNED(va_ent[i].vaddr, PAGE_SIZE) ||
		    !IS_ALIGNED(va_ent[i].len, PAGE_SIZE) ||
		    !va_ent[i].len ||
		    check_add_overflow(va_ent[i].vaddr, va_ent[i].len, &end) ||
		    check_add_overflow(bufsize, va_ent[i].len, &bufsize)) {
			XDNA_DBG(xdna, "Invalid address or len %llx, %llx",
				 va_ent[i].vaddr, va_ent[i].len);
			ret = -EINVAL;
			goto free_ent;
		}
	}

	/*
	 * The heap checks, alignment and maximum size, are made on the size
	 * requested: the ranges have to be that size.
	 */
	if (args->type == AMDXDNA_BO_DEV_HEAP && bufsize != args->size) {
		XDNA_DBG(xdna, "Heap len 0x%zx is not its size 0x%llx",
			 bufsize, args->size);
		ret = -EINVAL;
		goto free_ent;
	}
	abo = amdxdna_gem_create_obj(&xdna->ddev, bufsize);
	if (IS_ERR(abo)) {
		ret = PTR_ERR(abo);
		goto free_ent;
	}

	abo->type = AMDXDNA_BO_SHARE;
	abo->mem.uva = va_ent->vaddr;
	to_gobj(abo)->funcs = &amdxdna_gem_ubuf_obj_funcs;
	drm_gem_private_object_init(&xdna->ddev, to_gobj(abo), bufsize);

	if (!amdxdna_pasid_on(client)) {
		ret = amdxdna_ubuf_pin_iova(client, abo, va_ent, num_entries, kmap);
		if (ret) {
			XDNA_DBG(xdna, "Pin user buffer 0x%llx len 0x%llx failed, ret %ld",
				 va_ent->vaddr, va_ent->len, ret);
			goto put_obj;
		}
		kvfree(va_ent);
		return abo;
	}

	ret = amdxdna_ubuf_hmm_register(client, abo, va_ent, &populate);
	if (ret)
		goto put_obj;

	/*
	 * Pin a DEV_HEAP or CMD range before faulting it in: the long-term pin
	 * may migrate its pages (out of CMA or ZONE_MOVABLE), which, after
	 * the fault, would leave the new range invalid, for the first submit
	 * to fault in and flush whole again.
	 */
	if (kmap) {
		ret = amdxdna_ubuf_pin(abo, va_ent, 1, true, true);
		if (ret) {
			XDNA_DBG(xdna, "Pin user buffer 0x%llx len 0x%llx failed, ret %ld",
				 va_ent->vaddr, va_ent->len, ret);
			goto put_obj;
		}
	}

	/*
	 * Fault the range in with hmm_range_fault(), with write access if it is
	 * writable, and flush it, the way a submit faults an invalidated range
	 * in, after its notifier is registered so that any later change is
	 * seen. The range ends up valid, unless it changes after the fault. A
	 * failure (out of memory, the range unmapped or made read-only
	 * meanwhile, SIGBUS, poisoned page, memory that cannot be flushed,
	 * fatal signal) means the device cannot use the buffer as registered,
	 * so fail the BO.
	 */
	if (populate) {
		ret = amdxdna_hmm_populate(abo);
		if (ret) {
			XDNA_DBG(xdna, "Populate user buffer 0x%llx len 0x%llx failed, ret %ld",
				 va_ent->vaddr, va_ent->len, ret);
			goto put_obj;
		}
	}

	ret = amdxdna_ubuf_check_mapped(abo);
	if (ret) {
		XDNA_DBG(xdna, "User buffer 0x%llx unmapped during creation", va_ent->vaddr);
		goto put_obj;
	}

	kvfree(va_ent);

	return abo;

put_obj:
	amdxdna_gem_put_obj(abo);
free_ent:
	kvfree(va_ent);
	return ERR_PTR(ret);
}
