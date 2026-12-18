/*
 * Kernel-side VFS file read (middle layer direct; no fd table).
 * Prefers page-cache clone of a direct KVA blob (cpio); otherwise streams
 * through the file's backend port (FAT → blkdev).
 */

#include <linux_compat/fs/vfs_kern_load.h>

#include <common/mm.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/mm/page_slice.h>
#include <rendezvos/smp/percpu.h>

#include "vfs_backend.h"
#include "vfs_backend_ipc.h"
#include "vfs_backend_ops.h"
#include "vfs_open.h"
#include "vfs_page_cache.h"
#include "vfs_root.h"

#define VFS_KERN_MAX_FILE (8u * 1024u * 1024u)

static i64 vfs_kern_fill_via_backend(const vfs_inode_t *ino,
                                     struct page_slice **out_slice)
{
        struct allocator *alloc = percpu(kallocator);
        struct page_slice *slice;
        u64 size;
        u64 pages;
        u64 pgoff;
        error_t err;

        if (!ino || !out_slice || !ino->backend_port || ino->size == 0)
                return -LINUX_EINVAL;
        if (!alloc || !alloc->m_alloc || !alloc->m_free)
                return -LINUX_ENOMEM;

        size = ino->size;
        slice = page_slice_create(0, size);
        if (!slice)
                return -LINUX_ENOMEM;

        pages = PAGE_SLICE_SIZE_TO_PAGE_COUNT(size);
        for (pgoff = 0; pgoff < pages; pgoff++) {
                vaddr page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);
                u64 off = pgoff * PAGE_SIZE;
                u64 chunk = PAGE_SIZE;
                vfs_backend_req_t req;
                i64 nread;

                if (!page) {
                        page_slice_destroy(&slice);
                        return -LINUX_ENOMEM;
                }
                if (chunk > size - off)
                        chunk = size - off;
                memset((void *)page, 0, PAGE_SIZE);

                memset(&req, 0, sizeof(req));
                req.port = ino->backend_port;
                req.op = VFS_BACKEND_OP_READ;
                req.ino = (vfs_inode_t *)ino;
                req.offset = off;
                req.len = chunk;
                req.buf = (void *)page;
                nread = vfs_backend_ipc_call(&req);
                if (nread < 0 || (u64)nread != chunk) {
                        alloc->m_free(alloc, (void*)page);
                        page_slice_destroy(&slice);
                        return nread < 0 ? nread : -LINUX_EIO;
                }

                err = page_slice_insert_page(slice, pgoff, page, 0);
                if (err != REND_SUCCESS) {
                        alloc->m_free(alloc, (void*)page);
                        page_slice_destroy(&slice);
                        return -LINUX_ENOMEM;
                }
        }

        *out_slice = slice;
        return 0;
}

i64 vfs_kern_read_file_slice(const char *path, struct allocator *alloc,
                             struct page_slice **out_slice)
{
        vfs_inode_t ino;
        i64 lookup_ret;
        i64 ret;

        (void)alloc;

        if (!path || !out_slice) {
                return -LINUX_EINVAL;
        }

        *out_slice = NULL;

        /*
         * Must follow symlinks like open(2). execve("/bin/ls") otherwise reads
         * the 7-byte link target ("busybox") as file contents — not an ELF.
         */
        lookup_ret = vfs_lookup_path(path, &ino, true);
        if (lookup_ret < 0) {
                return lookup_ret;
        }
        if (ino.is_dir) {
                return -LINUX_EISDIR;
        }
        if (ino.is_symlink) {
                /* Dangling or unfollowed link — not a regular executable. */
                return -LINUX_ENOENT;
        }
        if (ino.size <= 0 || ino.size > VFS_KERN_MAX_FILE) {
                return -LINUX_EFBIG;
        }

        ret = vfs_page_cache_clone_inode(&ino, out_slice);
        if (ret == 0) {
                return 0;
        }

        /* Non-mapped backends (vfat): stream through leaf READ. */
        return vfs_kern_fill_via_backend(&ino, out_slice);
}
