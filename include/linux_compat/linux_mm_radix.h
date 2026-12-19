#ifndef _LINUX_COMPAT_LINUX_MM_RADIX_H_
#define _LINUX_COMPAT_LINUX_MM_RADIX_H_

#include <common/mm.h>
#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/vmm.h>

/**
 * @file linux_mm_radix.h
 * @brief Linux compat wrappers over radix + mm_user_utils for user VA
 *        map/unmap/query/mprotect/COW.
 */

/**
 * @brief Per-process user address space (own page tables + radix metadata).
 *
 * True for a registered user table @c VSpace (not the kernel per-CPU heap
 * mapping path; heap @c vs is not exposed to linux_layer).
 */
static inline bool linux_vspace_is_user_table(const VSpace* vs)
{
        return vs && vs != &root_vspace && vs->pmm && vs->vspace_root_addr
               && vs->root_radix;
}

/**
 * @brief Gate a raw user pointer: reject kernel VAs and wrap-around.
 *
 * Necessary but NOT sufficient — it only proves the value lies in the user
 * half of the address space, not that any page is mapped. Never dereference
 * @p user_va on the strength of this check alone: an unmapped user VA faults,
 * and a fault taken in kernel mode panics the machine. Use the accessors
 * below, which validate per page and return an error instead.
 */
bool linux_mm_user_range_ok(u64 user_va, size_t len);

/** True when no radix/PTE entry covers any page in [@p hint, hint + @p
 * page_num). */
bool linux_mm_range_is_free(VSpace* vs, vaddr hint, size_t page_num);

/**
 * Copy @p len bytes from kernel @p src to user VA @p user_va.
 *
 * @param vs Owner of @p user_va. Must be a user table, not `root_vspace` —
 *        passing the wrong address space is how a cross-thread user pointer
 *        silently reads another process's memory.
 *
 * Page-by-page (each page validated in @p vs, 4 KiB leaves only), so an
 * unmapped or huge-page span returns an error instead of faulting. A failure
 * partway does NOT roll back the pages already copied: on a short result,
 * report the bytes actually transferred, not an error with zero progress.
 */
error_t linux_mm_store_to_user(VSpace* vs, u64 user_va, const void* src,
                               size_t len);

/**
 * Copy @p len bytes from user VA @p user_va to kernel @p dst.
 *
 * Same contract as `linux_mm_store_to_user` (@p vs ownership, per-page
 * validation, no rollback). Kernel code must never touch a user buffer
 * directly — not in `linux_layer`, not in a server data thread.
 */
error_t linux_mm_load_from_user(VSpace* vs, u64 user_va, void* dst, size_t len);

/**
 * Copy a NUL-terminated string from user VA (byte-at-a-time; safe near stack
 * top where a bulk @p cap read could cross an unmapped guard page).
 */
error_t linux_mm_load_cstring_from_user(VSpace* vs, u64 user_va, char* dst,
                                        size_t cap);

/** Copy between two user VAs (mapped leaf pages only). */
error_t linux_mm_copy_user_range(VSpace* vs, u64 dst_user_va, u64 src_user_va,
                                 size_t len);

/**
 * Map @p page_num user pages at @p hint (page-aligned; 0 = failure).
 * VA-contiguous only. Physically: try greedy <= 2^BUDDY_MAXORDER pow2 chunks;
 * on buddy failure (fragmentation) shrink chunk to 1 page and continue.
 */
void* linux_mm_map_user_range(VSpace* vs, vaddr hint, size_t page_num,
                              ENTRY_FLAGS_t flags);

/**
 * @brief Best-effort map at/above @p search_start (page-aligned); probes
 * forward.
 */
void* linux_mm_map_user_range_search(VSpace* vs, vaddr search_start,
                                     size_t page_num, ENTRY_FLAGS_t flags,
                                     int max_probes);

/** Unmap + drop radix + pmm_free; coalesces contiguous PPN runs (chunked maps).
 */
error_t linux_mm_unmap_user_range(VSpace* vs, vaddr start, size_t page_num);

/** Query one page: radix shadow flags; @p out_start is the page base. */
error_t linux_mm_query_vaddr(VSpace* vs, vaddr va, vaddr* out_start,
                             ENTRY_FLAGS_t* out_flags);

/** COW / single-page remap (radix + PTE + rmap); expects old PTE mapped. */
error_t linux_mm_remap_user_leaf(VSpace* vs, vaddr page_va, ppn_t new_ppn,
                                 ENTRY_FLAGS_t new_flags, ppn_t expect_old_ppn);

/**
 * Eager COW split for one user page (radix writable + PTE read-only).
 * No-op success if already private-writable or unmapped.
 * New leaf flags are taken from **radix** (truth), not raw PTE bits.
 */
error_t linux_mm_cow_split_page(VSpace* vs, vaddr page_va);

/**
 * After core clone_vspace COW prep: reinstall PTEs for every COW leaf so the
 * PTE is RO while radix keeps write intent. Defends against PTE/radix drift
 * (core clears child WRITE; compat fault/reinstall must keep that contract).
 */
error_t linux_mm_sync_cow_ptes(VSpace* vs);

/**
 * After fork/clone(!CLONE_VM): break COW on the parent stack page(s) so the
 * child's later writes / teardown cannot smash the parent's return path.
 */
void linux_mm_cow_break_user_stack(VSpace* vs, vaddr user_sp);

/** mprotect-style: update each uniform occupied sub-interval in [@p start,
 * end). */
error_t linux_mm_update_range_flags(VSpace* vs, vaddr start, u64 length_bytes,
                                    ENTRY_FLAGS_t new_flags);

/**
 * Install a leaf PTE when radix already has VALID (+ rmap) but the page table
 * entry is missing (fork/COW paths; mm_user_utils_fill_page no-ops on VALID).
 */
error_t linux_mm_reinstall_user_pte(VSpace* vs, vaddr page_va);

#endif /* _LINUX_COMPAT_LINUX_MM_RADIX_H_ */
