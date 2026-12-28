// SPDX-License-Identifier: GPL-2.0
/*
 * UFFDIO_MOVE for private anonymous base pages.
 *
 * Follow the Linux 6.13 userfaultfd ABI using the 4.14 page and rmap
 * interfaces. This tree has neither PageAnonExclusive nor FOLL_PIN.
 */
#include <linux/mm.h>
#include <linux/hugetlb.h>
#include <linux/mmu_notifier.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/sched/signal.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/userfaultfd_k.h>

#include <asm/cacheflush.h>
#include <asm/tlbflush.h>

#include "internal.h"

static bool move_compatible(struct vm_area_struct *src_vma,
			    struct vm_area_struct *dst_vma,
			    struct userfaultfd_ctx *ctx)
{
	const vm_flags_t same = VM_READ | VM_WRITE | VM_EXEC | VM_LOCKED |
				VM_LOCKONFAULT;
	const vm_flags_t disallowed = VM_SHARED | VM_SPECIAL | VM_HUGETLB;

	if (!vma_is_anonymous(src_vma) || !vma_is_anonymous(dst_vma) ||
	    src_vma->vm_file || dst_vma->vm_file)
		return false;
	if ((src_vma->vm_flags | dst_vma->vm_flags) & disallowed)
		return false;
	if (!(src_vma->vm_flags & VM_WRITE) ||
	    ((src_vma->vm_flags ^ dst_vma->vm_flags) & same) ||
	    pgprot_val(src_vma->vm_page_prot) != pgprot_val(dst_vma->vm_page_prot))
		return false;

	return dst_vma->vm_userfaultfd_ctx.ctx == ctx &&
	       userfaultfd_missing(dst_vma);
}

/* Both PTE locks are held, with the source anon_vma tree locked for write. */
static int move_anon_pte(struct vm_area_struct *src_vma, unsigned long src,
			 pte_t *src_pte, struct vm_area_struct *dst_vma,
			 unsigned long dst, pte_t *dst_pte)
{
	struct mm_struct *mm = src_vma->vm_mm;
	struct page *page;
	pte_t entry;
	int err = -EBUSY;

	if (is_zero_pfn(pte_pfn(*src_pte))) {
		entry = pte_mkspecial(pfn_pte(my_zero_pfn(dst),
					      dst_vma->vm_page_prot));
		ptep_clear_flush(src_vma, src, src_pte);
		set_pte_at(mm, dst, dst_pte, pte_mksoft_dirty(entry));
		update_mmu_cache(dst_vma, dst, dst_pte);
		return 0;
	}

	page = vm_normal_page(src_vma, src, *src_pte);
	if (!src_vma->anon_vma || !page || PageCompound(page) ||
	    !PageAnon(page) || PageKsm(page))
		return -EBUSY;
	/* Never wait on a page while holding the rmap or PTE locks. */
	if (!trylock_page(page))
		return -EAGAIN;
	if (PageHWPoison(page) || PageWriteback(page) ||
	    page_mapcount(page) != 1 ||
	    page->index != linear_page_index(src_vma, src))
		goto unlock;
	if (PageSwapCache(page) && !try_to_free_swap(page))
		goto unlock;

	/*
	 * Remove the old translation first. Require the PTE's reference to
	 * be the only one left, including speculative GUP and reclaim pins.
	 * Publish the new rmap and index together before allowing new pins.
	 * With no outstanding references a walker cannot carry a stale
	 * anon_vma pointer across this change of root.
	 */
	entry = ptep_clear_flush(src_vma, src, src_pte);
	if (!page_ref_freeze(page, 1)) {
		set_pte_at(mm, src, src_pte, entry);
		update_mmu_cache(src_vma, src, src_pte);
		goto unlock;
	}
	page_move_anon_rmap(page, dst_vma);
	page->index = linear_page_index(dst_vma, dst);
	page_ref_unfreeze(page, 1);

	/* The mapping count, RSS and memory charge stay in the same mm. */
	entry = pte_mkwrite(pte_mkdirty(mk_pte(page, dst_vma->vm_page_prot)));
	set_pte_at(mm, dst, dst_pte, pte_mksoft_dirty(entry));
	update_mmu_cache(dst_vma, dst, dst_pte);
	err = 0;
unlock:
	unlock_page(page);
	return err;
}

static int move_swap_pte(struct mm_struct *mm, unsigned long src, pte_t *src_pte,
			 unsigned long dst, pte_t *dst_pte)
{
#ifdef CONFIG_SWAP
	swp_entry_t entry = pte_to_swp_entry(*src_pte);
	struct swap_info_struct *si;
	pte_t pte;

	if (non_swap_entry(entry))
		return is_migration_entry(entry) ? -EAGAIN : -EFAULT;

	/*
	 * This PTE pins the swap slot. The older swap format has no exclusive
	 * PTE bit, so require a single reference and no swap cache. A cached
	 * page could still carry the old anon_vma or be mapped in another mm.
	 * Testing the entire byte also rejects continued counts.
	 */
	si = swp_swap_info(entry);
	if (READ_ONCE(si->swap_map[swp_offset(entry)]) != 1)
		return -EBUSY;
	pte = ptep_get_and_clear(mm, src, src_pte);
	set_pte_at(mm, dst, dst_pte, pte_swp_mksoft_dirty(pte));
	return 0;
#else
	return -EFAULT;
#endif
}

static int move_one_page(struct vm_area_struct *src_vma, unsigned long src,
			 struct vm_area_struct *dst_vma, unsigned long dst,
			 bool allow_holes)
{
	struct mm_struct *mm = src_vma->vm_mm;
	struct anon_vma *anon_vma;
	pmd_t *src_pmd, *dst_pmd;
	pte_t *src_pte, *dst_pte;
	spinlock_t *src_ptl, *dst_ptl;
	int err;

	src_pmd = mm_alloc_pmd(mm, src);
	if (!src_pmd)
		return -ENOMEM;
	if (pmd_none(*src_pmd) && !allow_holes)
		return -ENOENT;
	if (is_swap_pmd(*src_pmd) || pmd_trans_huge(*src_pmd) ||
	    pmd_devmap(*src_pmd))
		return -EBUSY;
	dst_pmd = mm_alloc_pmd(mm, dst);
	if (!dst_pmd)
		return -ENOMEM;
	if (is_swap_pmd(*dst_pmd) || pmd_trans_huge(*dst_pmd) ||
	    pmd_devmap(*dst_pmd))
		return -EEXIST;
	if (pmd_none(*src_pmd) && pmd_none(*dst_pmd))
		return 0;
	if (pte_alloc(mm, src_pmd, src) || pte_alloc(mm, dst_pmd, dst))
		return -ENOMEM;

	/*
	 * mmap_sem excludes VMA changes, fork and competing moves. The PTE
	 * locks also exclude speculative faults and reclaim. Take the rmap
	 * lock first, in the same order as move_ptes() in mremap.c.
	 */
	anon_vma = src_vma->anon_vma;
	if (anon_vma)
		anon_vma_lock_write(anon_vma);
	src_pte = pte_offset_map_lock(mm, src_pmd, src, &src_ptl);
	dst_pte = pte_offset_map(dst_pmd, dst);
	dst_ptl = pte_lockptr(mm, dst_pmd);
	if (dst_ptl != src_ptl)
		spin_lock_nested(dst_ptl, SINGLE_DEPTH_NESTING);
	flush_tlb_batched_pending(mm);

	if (!pte_none(*dst_pte))
		err = -EEXIST;
	else if (pte_none(*src_pte))
		err = allow_holes ? 0 : -ENOENT;
	else if (!pte_present(*src_pte))
		err = move_swap_pte(mm, src, src_pte, dst, dst_pte);
	else
		err = move_anon_pte(src_vma, src, src_pte, dst_vma, dst, dst_pte);

	if (dst_ptl != src_ptl)
		spin_unlock(dst_ptl);
	pte_unmap(dst_pte);
	pte_unmap_unlock(src_pte, src_ptl);
	if (anon_vma)
		anon_vma_unlock_write(anon_vma);
	return err;
}

ssize_t move_pages_uffd(struct mm_struct *mm, struct userfaultfd_ctx *ctx,
		       unsigned long dst, unsigned long src, unsigned long len,
		       __u64 mode)
{
	struct vm_area_struct *src_vma, *dst_vma;
	ssize_t moved = 0;
	int err;

	/* The ioctl has already checked alignment and overflow for both ranges. */
	if (mm != current->mm || len > LONG_MAX)
		return -EINVAL;
	/* Drop local pagevec references before testing exclusive ownership. */
	lru_add_drain();
	if (down_write_killable(&mm->mmap_sem))
		return -EINTR;
	src_vma = find_vma(mm, src);
	dst_vma = find_vma(mm, dst);
	err = -ENOENT;
	if (!src_vma || src < src_vma->vm_start ||
	    !dst_vma || dst < dst_vma->vm_start)
		goto out;
	err = -EINVAL;
	if (src + len > src_vma->vm_end || dst + len > dst_vma->vm_end ||
	    !move_compatible(src_vma, dst_vma, ctx))
		goto out;
	err = anon_vma_prepare(dst_vma);
	if (err)
		goto out;

	flush_cache_range(src_vma, src, src + len);
	mmu_notifier_invalidate_range_start(mm, src, src + len);
	while (moved < len) {
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		err = move_one_page(src_vma, src + moved, dst_vma, dst + moved,
				    mode & UFFDIO_MOVE_MODE_ALLOW_SRC_HOLES);
		if (err)
			break;
		moved += PAGE_SIZE;
		cond_resched();
	}
	mmu_notifier_invalidate_range_end(mm, src, src + len);
out:
	up_write(&mm->mmap_sem);
	return moved ? moved : err;
}
