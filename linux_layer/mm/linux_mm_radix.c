/*
 * Linux compat: user VA operations via radix tree + mm_user_utils.
 */
#include <common/align.h>
#include <common/dsa/list.h>
#include <common/mm.h>
#include <linux_compat/linux_mm_radix.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/buddy_pmm.h>
#include <rendezvos/mm/map_handler.h>
#include <rendezvos/mm/mm_user_utils.h>
#include <rendezvos/mm/pmm.h>
#include <rendezvos/mm/vmm.h>
#include <rendezvos/mm/vmm_radix_tree.h>
#include <rendezvos/smp/percpu.h>
#if defined(_X86_64_)
#include <arch/x86_64/boot/arch_setup.h>
#include <arch/x86_64/thread_arch.h>
#elif defined(_AARCH64_)
#include <arch/aarch64/boot/arch_setup.h>
#include <arch/aarch64/thread_arch.h>
#endif

static bool linux_mm_user_vspace_ok(const VSpace* vs)
{
        return linux_vspace_is_user_table(vs);
}

static vaddr linux_mm_l0_lock_lo(vaddr range_start)
{
        return ROUND_DOWN(range_start, (vaddr)HUGE_PAGE_SIZE);
}

/*
 * Buddy pmm_alloc needs one contiguous pow2 block, size <= 2^BUDDY_MAXORDER.
 * User maps only need VA contiguity — prefer large chunks; fall back smaller.
 */
static size_t linux_mm_buddy_chunk_pages(size_t remaining)
{
        size_t chunk = (size_t)1 << BUDDY_MAXORDER;

        while (chunk > remaining)
                chunk >>= 1;
        return chunk;
}

/* Try greedy chunk then shrink on buddy failure (fragmentation). */
static size_t linux_mm_fill_one_span(VSpace *vs, vaddr chunk_va,
                                     size_t remaining, ENTRY_FLAGS_t flags)
{
        size_t chunk = linux_mm_buddy_chunk_pages(remaining);

        while (chunk >= 1) {
                if (mm_user_utils_set_range_and_fill(
                            vs, chunk_va, chunk, flags))
                        return chunk;
                if (chunk == 1)
                        break;
                chunk >>= 1;
        }
        return 0;
}

static void linux_mm_unmap_prefix_pages(VSpace *vs, vaddr hint,
                                        size_t mapped_pages)
{
        struct map_handler *handler = &percpu(Map_Handler);
        size_t done;

        for (done = 0; done < mapped_pages; done++) {
                vaddr page_va = hint + done * PAGE_SIZE;
                ENTRY_FLAGS_t pte_flags = 0;
                int pte_level = 3;
                ppn_t ppn = have_mapped(vs,
                                        VPN(page_va),
                                        &pte_flags,
                                        &pte_level,
                                        false,
                                        handler);

                if (!invalid_ppn(ppn)) {
                        (void)mm_user_utils_clean_range_and_unfill(
                                vs, page_va, 1, ppn);
                }
        }
}

static bool linux_mm_page_is_reserved(VSpace* vs, vaddr va)
{
        struct map_handler* handler = &percpu(Map_Handler);
        ENTRY_FLAGS_t pte_flags = 0;
        int level = 0;
        ppn_t ppn = have_mapped(
                vs, VPN(va), &pte_flags, &level, false, handler);

        if (!invalid_ppn(ppn) && (pte_flags & PAGE_ENTRY_VALID))
                return true;

        vaddr page_end;
        ENTRY_FLAGS_t radix_flags = 0;

        if (!vmm_radix_tree_calculate_end_check(va, 1, &page_end))
                return true;
        if (vmm_radix_tree_query_range(vs, va, page_end, &radix_flags, NULL)
            != REND_SUCCESS) {
                return false;
        }
        return (radix_flags & (PAGE_ENTRY_VALID | PAGE_ENTRY_LAZY)) != 0;
}

bool linux_mm_range_is_free(VSpace* vs, vaddr hint, size_t page_num)
{
        vaddr range_end;

        if (!linux_mm_user_vspace_ok(vs) || page_num == 0
            || ROUND_DOWN(hint, PAGE_SIZE) != hint) {
                return false;
        }
        if (!vmm_radix_tree_calculate_end_check(hint, page_num, &range_end))
                return false;

        for (vaddr va = hint; va < range_end; va += PAGE_SIZE) {
                if (linux_mm_page_is_reserved(vs, va))
                        return false;
        }
        return true;
}

static ENTRY_FLAGS_t linux_mm_leaf_pte_flags(ENTRY_FLAGS_t leaf_flags)
{
        ENTRY_FLAGS_t pte = entry_flags_rm_sw_flags(leaf_flags);

        pte &= ~((ENTRY_FLAGS_t)PAGE_ENTRY_COW | PAGE_ENTRY_LAZY
                 | PAGE_ENTRY_REMAP);
        if (!(pte & (ENTRY_FLAGS_t)PAGE_ENTRY_VALID)) {
                pte |= (ENTRY_FLAGS_t)PAGE_ENTRY_VALID;
        }
        if (leaf_flags & (ENTRY_FLAGS_t)PAGE_ENTRY_COW) {
                pte = clear_mask_u64(pte, PAGE_ENTRY_WRITE);
        }
        return pte;
}

/*
 * Resolve Page* from a radix leaf's rmap node. leaf->rmap_list is a *list node*
 * on Page::rmap_list (see radix_leaf_link_rmap); after COW there may be several
 * leaves, so leaf->rmap_list.next is not always the Page head.
 *
 * phy_Page_first_addr() returns a physical address (misnamed); callers must PPN().
 */
static Page* linux_mm_page_from_leaf_rmap(Radix_node_t* leaf)
{
        struct list_entry* pos;

        if (!leaf || list_node_is_detached(&leaf->rmap_list))
                return NULL;

        pos = leaf->rmap_list.next;
        while (pos != &leaf->rmap_list) {
                Page* cand = list_entry(pos, Page, rmap_list);
                MemSection* sec = cand->sec;

                if (sec && sec->page_count > 0) {
                        Page* base = &sec->pages[0];
                        if (cand >= base && cand < base + sec->page_count)
                                return cand;
                }
                pos = pos->next;
        }
        return NULL;
}

/*
 * Reinstall one user PTE from radix leaf. Caller already holds L0 big lock
 * covering [linux_mm_l0_lock_lo(page_va), page_end). Not re-entrant with a
 * second L0 acquire (radix_entry_lock is not nested).
 */
static error_t linux_mm_reinstall_user_pte_l0_held(VSpace* vs, vaddr page_va)
{
        struct map_handler* handler = &percpu(Map_Handler);
        vaddr page_end;
        vaddr leaf_va = 0;
        Radix_node_t* leaf = NULL;
        Page* page = NULL;
        ppn_t ppn;
        ENTRY_FLAGS_t pt_flags = 0;
        ENTRY_FLAGS_t leaf_flags = 0;
        ENTRY_FLAGS_t pte_flags;

        page_va = ROUND_DOWN(page_va, PAGE_SIZE);
        if (!vmm_radix_tree_calculate_end_check(page_va, 1, &page_end)) {
                return -E_IN_PARAM;
        }

        /* direction 1 = ascending (same as core RADIX_TREE_DIRECTION_INC). */
        leaf = vmm_radix_tree_find_first_occupied_leaf(
                vs, page_va, page_end, 1, &leaf_va, &leaf_flags);
        if (!leaf || leaf_va != page_va
            || !(leaf_flags & (ENTRY_FLAGS_t)PAGE_ENTRY_VALID)) {
                return -E_REND_NOFOUND;
        }
        if (list_node_is_detached(&leaf->rmap_list)) {
                return -E_REND_NOFOUND;
        }

        /*
         * Prefer PTE PPN (sync-after-clone: PTE already present). Do not use
         * list_entry(leaf->rmap_list.next, Page, ...) — after COW that next
         * is often another leaf; bogus ppn then fails map as
         * old=0x7db5000 new=0x7db5000000 (PADDR applied to a paddr).
         */
        ppn = have_mapped(vs, VPN(page_va), &pt_flags, NULL, false, handler);
        if (invalid_ppn(ppn) || !(pt_flags & PAGE_ENTRY_VALID)) {
                page = linux_mm_page_from_leaf_rmap(leaf);
                if (!page)
                        return -E_REND_NOFOUND;
                ppn = (ppn_t)PPN(phy_Page_first_addr(page));
                if (invalid_ppn(ppn))
                        return -E_REND_NOFOUND;
        }

        pte_flags = linux_mm_leaf_pte_flags(leaf_flags);
        /* Same PPN, flags-only update (no PAGE_ENTRY_REMAP). */
        return map(vs, ppn, VPN(page_va), 3, pte_flags, handler);
}

error_t linux_mm_reinstall_user_pte(VSpace* vs, vaddr page_va)
{
        vaddr page_end;
        vaddr l0_lo;
        error_t err;

        if (!linux_mm_user_vspace_ok(vs)) {
                return -E_IN_PARAM;
        }

        page_va = ROUND_DOWN(page_va, PAGE_SIZE);
        if (!vmm_radix_tree_calculate_end_check(page_va, 1, &page_end)) {
                return -E_IN_PARAM;
        }

        l0_lo = linux_mm_l0_lock_lo(page_va);
        if (vmm_radix_tree_lock_range_big(vs, l0_lo, page_end)
            != REND_SUCCESS) {
                return -E_RENDEZVOS;
        }

        err = linux_mm_reinstall_user_pte_l0_held(vs, page_va);
        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, page_end);
        return err;
}

bool linux_mm_user_range_ok(u64 user_va, size_t len)
{
        if (user_va >= KERNEL_VIRT_OFFSET) {
                return false;
        }
        if (len == 0) {
                return true;
        }
        if (user_va + len < user_va || user_va + len > KERNEL_VIRT_OFFSET) {
                return false;
        }
        return true;
}

error_t linux_mm_store_to_user(VSpace* vs, u64 user_va, const void* src,
                               size_t len)
{
        if (!src) {
                return -E_IN_PARAM;
        }
        return map_handler_user_kernel_copy(
                vs, user_va, (void*)(uintptr_t)src, len, true);
}

error_t linux_mm_load_from_user(VSpace* vs, u64 user_va, void* dst, size_t len)
{
        return map_handler_user_kernel_copy(vs, user_va, dst, len, false);
}

error_t linux_mm_load_cstring_from_user(VSpace* vs, u64 user_va, char* dst,
                                        size_t cap)
{
        size_t filled = 0;

        if (!dst || cap < 2) {
                return -E_IN_PARAM;
        }
        if (!linux_mm_user_vspace_ok(vs)) {
                return -E_IN_PARAM;
        }

        /*
         * Page-chunked strnlen-style copy: never bulk-read past a page
         * boundary (avoids guard-page EFAULT on short stack paths), and
         * avoids the old per-byte syscall copy tax.
         */
        while (filled < cap - 1) {
                u64 cur = user_va + (u64)filled;
                size_t page_room =
                        (size_t)PAGE_SIZE - (size_t)(cur & (PAGE_SIZE - 1));
                size_t chunk = page_room;
                size_t j;
                error_t e;

                if (chunk > cap - 1 - filled) {
                        chunk = cap - 1 - filled;
                }

                e = linux_mm_load_from_user(vs, cur, dst + filled, chunk);
                if (e != REND_SUCCESS) {
                        return e;
                }

                for (j = 0; j < chunk; j++) {
                        if (dst[filled + j] == '\0') {
                                return REND_SUCCESS;
                        }
                }
                filled += chunk;
        }

        dst[cap - 1] = '\0';
        return -E_IN_PARAM;
}

error_t linux_mm_copy_user_range(VSpace* vs, u64 dst_user_va, u64 src_user_va,
                                 size_t len)
{
        struct map_handler* handler = &percpu(Map_Handler);
        u64 done = 0;

        if (len == 0) {
                return REND_SUCCESS;
        }
        if (!linux_mm_user_vspace_ok(vs)) {
                return -E_IN_PARAM;
        }

        while (done < len) {
                vaddr sva = (vaddr)src_user_va + (vaddr)done;
                vaddr dva = (vaddr)dst_user_va + (vaddr)done;
                vaddr sp = ROUND_DOWN(sva, PAGE_SIZE);
                vaddr dp = ROUND_DOWN(dva, PAGE_SIZE);
                u64 so = (u64)(sva - sp);
                u64 doff = (u64)(dva - dp);
                u64 chunk = PAGE_SIZE - (so > doff ? so : doff);
                ENTRY_FLAGS_t sf = 0;
                ENTRY_FLAGS_t df = 0;
                int sl = 0;
                int dl = 0;
                ppn_t sppn;
                ppn_t dppn;
                error_t e;

                if (chunk > len - done) {
                        chunk = len - done;
                }

                sppn = have_mapped(vs, VPN(sp), &sf, &sl, true, handler);
                if (invalid_ppn(sppn) || sl != 3) {
                        return -E_RENDEZVOS;
                }
                dppn = have_mapped(vs, VPN(dp), &df, &dl, true, handler);
                if (invalid_ppn(dppn) || dl != 3) {
                        (void)vs->pmm->pmm_free(vs->pmm, sppn, 1);
                        return -E_RENDEZVOS;
                }

                e = map_handler_copy_data_range(
                        handler, PADDR(dppn) + doff, PADDR(sppn) + so, chunk);
                /* Unpin even on copy failure (ownership shares from pin). */
                (void)vs->pmm->pmm_free(vs->pmm, dppn, 1);
                (void)vs->pmm->pmm_free(vs->pmm, sppn, 1);
                if (e != REND_SUCCESS) {
                        return e;
                }
                done += chunk;
        }
        return REND_SUCCESS;
}

void* linux_mm_map_user_range(VSpace* vs, vaddr hint, size_t page_num,
                              ENTRY_FLAGS_t flags)
{
        size_t mapped_pages = 0;

        if (!linux_mm_user_vspace_ok(vs) || page_num == 0 || hint == 0
            || ROUND_DOWN(hint, PAGE_SIZE) != hint) {
                return NULL;
        }

        vaddr range_end;
        if (!vmm_radix_tree_calculate_end_check(hint, page_num, &range_end))
                return NULL;

        vaddr l0_lo = linux_mm_l0_lock_lo(hint);
        if (vmm_radix_tree_lock_range_big(vs, l0_lo, range_end) != REND_SUCCESS)
                return NULL;

        while (mapped_pages < page_num) {
                size_t got = linux_mm_fill_one_span(
                        vs,
                        hint + mapped_pages * PAGE_SIZE,
                        page_num - mapped_pages,
                        flags);

                if (!got)
                        goto out_rollback;
                mapped_pages += got;
        }

        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, range_end);
        return (void*)hint;

out_rollback:
        linux_mm_unmap_prefix_pages(vs, hint, mapped_pages);
        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, range_end);
        return NULL;
}

void* linux_mm_map_user_range_search(VSpace* vs, vaddr search_start,
                                     size_t page_num, ENTRY_FLAGS_t flags,
                                     int max_probes)
{
        vaddr hint = ROUND_DOWN(search_start, PAGE_SIZE);

        for (int i = 0; i < max_probes; i++) {
                if (linux_mm_range_is_free(vs, hint, page_num)) {
                        void* p = linux_mm_map_user_range(
                                vs, hint, page_num, flags);
                        if (p)
                                return p;
                }
                hint += PAGE_SIZE;
        }
        return NULL;
}

error_t linux_mm_unmap_user_range(VSpace* vs, vaddr start, size_t page_num)
{
        struct map_handler* handler = &percpu(Map_Handler);
        size_t done = 0;

        if (!linux_mm_user_vspace_ok(vs) || page_num == 0
            || ROUND_DOWN(start, PAGE_SIZE) != start) {
                return -E_IN_PARAM;
        }

        vaddr range_end;
        if (!vmm_radix_tree_calculate_end_check(start, page_num, &range_end))
                return -E_IN_PARAM;

        vaddr l0_lo = linux_mm_l0_lock_lo(start);
        if (vmm_radix_tree_lock_range_big(vs, l0_lo, range_end) != REND_SUCCESS)
                return -E_RENDEZVOS;

        /*
         * Chunked map → non-contiguous PPNs across chunks. leaf_unbind_range
         * requires a contiguous PPN run — coalesce from PTEs, not one shot.
         */
        while (done < page_num) {
                vaddr page_va = start + done * PAGE_SIZE;
                ENTRY_FLAGS_t pte_flags = 0;
                int pte_level = 3;
                ppn_t run_ppn = have_mapped(vs,
                                            VPN(page_va),
                                            &pte_flags,
                                            &pte_level,
                                            false,
                                            handler);
                size_t run = 1;
                error_t err;

                if (invalid_ppn(run_ppn)) {
                        (void)vmm_radix_tree_unlock_range_big(
                                vs, l0_lo, range_end);
                        return (error_t)run_ppn;
                }

                while (done + run < page_num) {
                        vaddr next_va = start + (done + run) * PAGE_SIZE;
                        ENTRY_FLAGS_t nf = 0;
                        int nl = 3;
                        ppn_t next_ppn = have_mapped(
                                vs, VPN(next_va), &nf, &nl, false, handler);

                        if (invalid_ppn(next_ppn)
                            || next_ppn != run_ppn + (ppn_t)run) {
                                break;
                        }
                        run++;
                }

                err = mm_user_utils_clean_range_and_unfill(
                        vs, page_va, run, run_ppn);
                if (err != REND_SUCCESS) {
                        (void)vmm_radix_tree_unlock_range_big(
                                vs, l0_lo, range_end);
                        return err;
                }
                done += run;
        }

        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, range_end);
        return REND_SUCCESS;
}

error_t linux_mm_query_vaddr(VSpace* vs, vaddr va, vaddr* out_start,
                             ENTRY_FLAGS_t* out_flags)
{
        if (!linux_mm_user_vspace_ok(vs) || !out_start || !out_flags)
                return -E_IN_PARAM;

        vaddr page_va = ROUND_DOWN(va, PAGE_SIZE);
        vaddr page_end;
        if (!vmm_radix_tree_calculate_end_check(page_va, 1, &page_end))
                return -E_IN_PARAM;

        error_t err = vmm_radix_tree_query_range(
                vs, page_va, page_end, out_flags, NULL);
        if (err != REND_SUCCESS)
                return err;

        *out_start = page_va;
        return REND_SUCCESS;
}

error_t linux_mm_remap_user_leaf(VSpace* vs, vaddr page_va, ppn_t new_ppn,
                                 ENTRY_FLAGS_t new_flags, ppn_t expect_old_ppn)
{
        if (!linux_mm_user_vspace_ok(vs))
                return -E_IN_PARAM;

        page_va = ROUND_DOWN(page_va, PAGE_SIZE);
        vaddr page_end;
        if (!vmm_radix_tree_calculate_end_check(page_va, 1, &page_end))
                return -E_IN_PARAM;

        vaddr l0_lo = linux_mm_l0_lock_lo(page_va);
        if (vmm_radix_tree_lock_range_big(vs, l0_lo, page_end) != REND_SUCCESS)
                return -E_RENDEZVOS;

        error_t err = mm_user_utils_remap_page(
                vs, page_va, new_ppn, new_flags, expect_old_ppn);
        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, page_end);
        return err;
}

error_t linux_mm_cow_split_page(VSpace* vs, vaddr page_va)
{
        struct map_handler* handler = &percpu(Map_Handler);
        struct pmm* pmm;
        ENTRY_FLAGS_t pt_flags = 0;
        ENTRY_FLAGS_t radix_flags = 0;
        ENTRY_FLAGS_t new_flags;
        vaddr nstart = 0;
        ppn_t old_ppn;
        ppn_t new_ppn;
        size_t alloced = 0;
        error_t e;

        if (!linux_mm_user_vspace_ok(vs) || !handler)
                return -E_IN_PARAM;

        pmm = vs->pmm;
        page_va = ROUND_DOWN(page_va, PAGE_SIZE);

        /*
         * Pin while we copy: have_mapped drops vspace_lock before
         * map_handler_copy_page touches the frame.
         */
        old_ppn = have_mapped(
                vs, VPN(page_va), &pt_flags, NULL, true, handler);
        if (invalid_ppn(old_ppn) || !(pt_flags & PAGE_ENTRY_VALID))
                return REND_SUCCESS; /* unmapped: nothing to split */

        if (pt_flags & PAGE_ENTRY_WRITE) {
                (void)pmm->pmm_free(pmm, old_ppn, 1);
                return REND_SUCCESS; /* already private writable */
        }

        e = linux_mm_query_vaddr(vs, page_va, &nstart, &radix_flags);
        if (e != REND_SUCCESS) {
                (void)pmm->pmm_free(pmm, old_ppn, 1);
                return e;
        }
        /*
         * Contract after clone_vspace(COW_PREP): PTE is RO, radix keeps
         * write intent (+ PAGE_ENTRY_COW). Split only when radix says
         * writable — never promote a true RO mapping.
         */
        if (!(radix_flags & PAGE_ENTRY_WRITE)) {
                (void)pmm->pmm_free(pmm, old_ppn, 1);
                return -E_IN_PARAM;
        }

        new_ppn = pmm->pmm_alloc(pmm, 1, &alloced);
        if (invalid_ppn(new_ppn) || alloced != 1) {
                (void)pmm->pmm_free(pmm, old_ppn, 1);
                return -E_RENDEZVOS;
        }

        e = map_handler_copy_page(handler, new_ppn, old_ppn);
        if (e != REND_SUCCESS) {
                pmm->pmm_free(pmm, new_ppn, 1);
                (void)pmm->pmm_free(pmm, old_ppn, 1);
                return e;
        }

        /*
         * Radix is the permission truth (MM_AND_COW). Drop COW/LAZY/REMAP,
         * keep USER/READ/EXEC from radix, restore WRITE for the private copy.
         * Do not rebuild flags from PTE alone — PTE was intentionally RO.
         */
        new_flags = entry_flags_rm_sw_flags(radix_flags) | PAGE_ENTRY_VALID
                    | PAGE_ENTRY_WRITE | PAGE_ENTRY_READ;

        e = linux_mm_remap_user_leaf(vs, page_va, new_ppn, new_flags, old_ppn);
        /* Drop pin share regardless of remap outcome. */
        (void)pmm->pmm_free(pmm, old_ppn, 1);
        if (e != REND_SUCCESS) {
                pmm->pmm_free(pmm, new_ppn, 1);
                return e;
        }
        return REND_SUCCESS;
}

error_t linux_mm_sync_cow_ptes(VSpace* vs)
{
        vaddr iter;
        vaddr end = (vaddr)USER_SPACE_TOP + 1;

        if (!linux_mm_user_vspace_ok(vs))
                return -E_IN_PARAM;

        /*
         * find_first_occupied_interval requires L0 held on the search span.
         * Walk one 512 GiB L0 shard at a time; reinstall under that same L0
         * lease (do not call the public reinstall wrapper — nested L0 would
         * deadlock on non-reentrant radix_entry_lock).
         */
        iter = PAGE_SIZE;
        while (iter < end) {
                vaddr band_lo = linux_mm_l0_lock_lo(iter);
                vaddr band_hi = band_lo + (vaddr)HUGE_PAGE_SIZE;
                vaddr scan;

                if (band_hi <= band_lo || band_hi > end)
                        band_hi = end;

                if (vmm_radix_tree_lock_range_big(vs, band_lo, band_hi)
                    != REND_SUCCESS) {
                        return -E_RENDEZVOS;
                }

                scan = iter;
                while (scan < band_hi) {
                        vaddr range_start = 0;
                        vaddr range_end = 0;
                        ENTRY_FLAGS_t range_flags = 0;
                        vaddr va;

                        if (!vmm_radix_tree_find_first_occupied_interval(
                                    vs,
                                    scan,
                                    band_hi,
                                    &range_start,
                                    &range_end,
                                    &range_flags)) {
                                break;
                        }
                        if (range_end <= range_start || range_start < scan)
                                break;

                        if ((range_flags & PAGE_ENTRY_VALID)
                            && (range_flags & PAGE_ENTRY_COW)) {
                                for (va = range_start; va < range_end;
                                     va += PAGE_SIZE) {
                                        error_t e =
                                                linux_mm_reinstall_user_pte_l0_held(
                                                        vs, va);
                                        if (e != REND_SUCCESS
                                            && e != -E_REND_NOFOUND) {
                                                (void)vmm_radix_tree_unlock_range_big(
                                                        vs, band_lo, band_hi);
                                                return e;
                                        }
                                }
                        }
                        scan = range_end;
                }

                (void)vmm_radix_tree_unlock_range_big(vs, band_lo, band_hi);
                iter = band_hi;
        }
        return REND_SUCCESS;
}

void linux_mm_cow_break_user_stack(VSpace* vs, vaddr user_sp)
{
        vaddr page;
        unsigned i;

        if (!linux_mm_user_vspace_ok(vs) || user_sp < PAGE_SIZE)
                return;

        /*
         * Prefer live syscall scratch SP when available (same source
         * arch_ctx_refresh uses inside copy_thread).
         */
#if defined(_X86_64_)
        if (percpu(user_rsp_scratch) >= PAGE_SIZE)
                user_sp = (vaddr)percpu(user_rsp_scratch);
#elif defined(_AARCH64_)
        /* SP_EL0 is refreshed into ctx by arch_ctx_refresh; caller passes ctx.
         */
#endif

        page = ROUND_DOWN(user_sp, PAGE_SIZE);
        /* A few frames below SP — wait/fork locals often span >1 page. */
        for (i = 0; i < 4; i++) {
                if (page < PAGE_SIZE)
                        break;
                (void)linux_mm_cow_split_page(vs, page);
                page -= PAGE_SIZE;
        }
}

error_t linux_mm_update_range_flags(VSpace* vs, vaddr start, u64 length_bytes,
                                    ENTRY_FLAGS_t new_flags)
{
        if (!linux_mm_user_vspace_ok(vs) || length_bytes == 0)
                return -E_IN_PARAM;

        start = ROUND_DOWN(start, PAGE_SIZE);
        u64 len_aligned = ROUND_UP(length_bytes, PAGE_SIZE);
        vaddr end_va = start + (vaddr)len_aligned;
        if (end_va <= start)
                return -E_IN_PARAM;

        vaddr l0_lo = linux_mm_l0_lock_lo(start);
        if (vmm_radix_tree_lock_range_big(vs, l0_lo, end_va) != REND_SUCCESS)
                return -E_RENDEZVOS;

        error_t err = REND_SUCCESS;
        vaddr iter = start;

        while (iter < end_va) {
                vaddr sub_start = 0;
                vaddr sub_end = 0;
                ENTRY_FLAGS_t sub_flags = 0;

                if (!vmm_radix_tree_find_first_occupied_interval(
                            vs, iter, end_va, &sub_start, &sub_end, &sub_flags)) {
                        err = -E_IN_PARAM;
                        break;
                }
                if (sub_start > iter) {
                        err = -E_IN_PARAM;
                        break;
                }
                if (sub_end > end_va)
                        sub_end = end_va;
                if (sub_end <= sub_start) {
                        err = -E_IN_PARAM;
                        break;
                }

                err = mm_user_utils_set_range_flags(
                        vs,
                        sub_start,
                        (u64)(sub_end - sub_start),
                        MM_USER_RANGE_FLAGS_ABSOLUTE,
                        new_flags,
                        0);
                if (err != REND_SUCCESS)
                        break;
                iter = sub_end;
        }

        if (err == REND_SUCCESS && iter < end_va)
                err = -E_IN_PARAM;

        (void)vmm_radix_tree_unlock_range_big(vs, l0_lo, end_va);
        return err;
}
