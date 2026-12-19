#ifndef _VFS_PAGE_CACHE_H_
#define _VFS_PAGE_CACHE_H_

#include <common/types.h>

#include "vfs_backend_ops.h"

struct page_slice;

void vfs_page_cache_reset(void);
void vfs_page_cache_drop(const char *path);

i64 vfs_page_cache_read_inode(const vfs_inode_t *ino, u64 offset, void *buf,
                              u64 len);

/*
 * Hit only: never populate on miss (no sync backend fill).
 * Returns -LINUX_EAGAIN if the file is not already cached.
 * Safe to call from VFS data/coop (unlike read_inode → ensure → fill).
 */
i64 vfs_page_cache_try_read_inode(const vfs_inode_t *ino, u64 offset, void *buf,
                                  u64 len);

i64 vfs_page_cache_write_inode(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len);

/*
 * S2 fill-on-reply (IO_PERF_PLAN): insert bytes that a backend READ already
 * delivered into the cache. Only pages fully covered by [offset, offset+len)
 * are stored (the page spanning EOF may be zero-padded to the file size —
 * those bytes are never served). A partially fetched page is skipped: it
 * would cache zeros for bytes we never read.
 * Pure CPU + kalloc, best-effort (silently no-ops on cap overflow, mapped
 * backend which self-fills, stale entry size, or OOM). Safe from the VFS
 * data dispatch — no waits (unlike read_inode → ensure → fill).
 */
void vfs_page_cache_fill_inode(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len);

i64 vfs_page_cache_clone_inode(const vfs_inode_t *ino,
                               struct page_slice **out_slice);

/* Write-through mirror after ramfs backend persisted bytes. */
void vfs_page_cache_sync_write(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len);

/* ramfs: copy dirty cache to kmalloc; cpio: drop overlay (no writeback). */
i64 vfs_page_cache_flush_backing(const vfs_inode_t *ino);
void vfs_page_cache_drop_backing(const vfs_inode_t *ino);

#endif /* _VFS_PAGE_CACHE_H_ */
