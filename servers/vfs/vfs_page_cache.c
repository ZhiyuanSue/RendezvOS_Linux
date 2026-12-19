#include "vfs_page_cache.h"

#include "cpio_rofs.h"
#include "ramfs_layer.h"
#include "vfs_backend.h"
#include "vfs_backend_ipc.h"
#include "vfs_slice_table.h"

#include <common/dsa/list.h>
#include <common/mm.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_path.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/mm/page_slice.h>
#include <rendezvos/mm/page_slice_copy.h>
#include <rendezvos/smp/percpu.h>

#define VFS_PCACHE_SOFT_MAX   64u
#define VFS_PCACHE_MAX_CACHED (256u * 1024u)

/* Upper-layer page_slice entry flag (not in core PAGE_SLICE_FLAG_*). */
#define VFS_PCACHE_PAGE_DIRTY (1ULL << 2)

typedef struct vfs_pcache_entry {
        char path[VFS_PATH_MAX];
        struct page_slice *slice;
        u64 size;
        u32 backend_caps;
        void *storage;
        bool dirty;
        bool valid;
        struct list_entry lru_node;
        struct list_entry pages_active;
        struct list_entry pages_inactive;
} vfs_pcache_entry_t;

static vfs_slice_table_t vfs_pcache_tab;
static LIST_HEAD(vfs_pcache_active);
static LIST_HEAD(vfs_pcache_inactive);
static bool vfs_pcache_ready;

static vfs_pcache_entry_t *vfs_pcache_at(u32 i)
{
        return (vfs_pcache_entry_t *)vfs_slice_table_ptr(&vfs_pcache_tab, i);
}

static void vfs_pcache_tab_ensure(void)
{
        if (vfs_pcache_ready) {
                return;
        }
        if (vfs_slice_table_init(&vfs_pcache_tab, sizeof(vfs_pcache_entry_t), 8)
            == REND_SUCCESS) {
                vfs_pcache_tab.soft_max = VFS_PCACHE_SOFT_MAX;
                vfs_pcache_ready = true;
        }
}

static struct allocator *vfs_pcache_alloc(void)
{
        return percpu(kallocator);
}

static vaddr vfs_inode_source_kva(const vfs_inode_t *ino)
{
        ramfs_entry_t *ram;
        vaddr v;

        if (!ino || !ino->storage) {
                return 0;
        }

        /* ramfs maps WRITE_SOURCE+WRITE_CACHE; FAT WRITE_SOURCE is a cluster id. */
        if ((ino->backend_caps & VFS_BACKEND_CAP_WRITE_SOURCE)
            && (ino->backend_caps & VFS_BACKEND_CAP_WRITE_CACHE)) {
                ram = (ramfs_entry_t *)ino->storage;
                return ram->data ? (vaddr)ram->data : 0;
        }

        /*
         * Cpio embeds a kernel blob pointer. FAT stores a cluster id in
         * @storage — reject non-canonical addresses so callers use backend I/O.
         */
        v = (vaddr)ino->storage;
        if (v < (vaddr)0xffff000000000000ULL) {
                return 0;
        }
        return v;
}

static ramfs_entry_t *vfs_inode_ramfs_storage(const vfs_inode_t *ino)
{
        if (!ino || !ino->storage
            || !(ino->backend_caps & VFS_BACKEND_CAP_WRITE_SOURCE)
            || !(ino->backend_caps & VFS_BACKEND_CAP_WRITE_CACHE)) {
                return NULL;
        }

        return (ramfs_entry_t *)ino->storage;
}

static vfs_pcache_entry_t *vfs_pcache_find(const char *path)
{
        u32 i;
        u32 n;

        if (!path) {
                return NULL;
        }

        vfs_pcache_tab_ensure();
        n = vfs_slice_table_count(&vfs_pcache_tab);
        for (i = 0; i < n; i++) {
                vfs_pcache_entry_t *e = vfs_pcache_at(i);

                if (!e || !e->valid) {
                        continue;
                }
                if (strcmp_s(e->path, path, VFS_PATH_MAX) == 0) {
                        return e;
                }
        }

        return NULL;
}

static void vfs_pcache_clear_page_lru(vfs_pcache_entry_t *ent)
{
        struct list_entry *pos;
        struct list_entry *n;

        if (!ent) {
                return;
        }

        if (list_node_is_valid(&ent->pages_active)
            && !list_empty(&ent->pages_active)) {
                list_for_each_safe(pos, n, &ent->pages_active)
                {
                        struct page_slice_entry *pe;

                        pe = list_entry(
                                pos, struct page_slice_entry, page_list_node);
                        list_del_init(&pe->page_list_node);
                }
        }
        if (list_node_is_valid(&ent->pages_inactive)
            && !list_empty(&ent->pages_inactive)) {
                list_for_each_safe(pos, n, &ent->pages_inactive)
                {
                        struct page_slice_entry *pe;

                        pe = list_entry(
                                pos, struct page_slice_entry, page_list_node);
                        list_del_init(&pe->page_list_node);
                }
        }
        INIT_LIST_HEAD(&ent->pages_active);
        INIT_LIST_HEAD(&ent->pages_inactive);
}

static void vfs_pcache_touch_file(vfs_pcache_entry_t *ent)
{
        if (!ent || !ent->valid) {
                return;
        }
        if (!list_node_is_detached(&ent->lru_node)) {
                list_del_init(&ent->lru_node);
        }
        list_add_tail(&ent->lru_node, &vfs_pcache_active);
}

static void vfs_pcache_page_link_inactive(vfs_pcache_entry_t *ent,
                                          struct page_slice_entry *pe)
{
        if (!ent || !pe) {
                return;
        }
        if (!list_node_is_detached(&pe->page_list_node)) {
                return;
        }
        list_add_tail(&pe->page_list_node, &ent->pages_inactive);
}

static void vfs_pcache_touch_page(vfs_pcache_entry_t *ent,
                                  struct page_slice_entry *pe)
{
        if (!ent || !pe) {
                return;
        }
        if (list_node_is_detached(&pe->page_list_node)) {
                list_add_tail(&pe->page_list_node, &ent->pages_inactive);
        }
        list_del_init(&pe->page_list_node);
        list_add_tail(&pe->page_list_node, &ent->pages_active);
}

static void vfs_pcache_touch_pages(vfs_pcache_entry_t *ent, u64 offset, u64 len)
{
        u64 done = 0;

        if (!ent || !ent->slice || len == 0) {
                return;
        }

        while (done < len) {
                u64 off = offset + done;
                u64 pgoff = PAGE_SLICE_BYTE_TO_PGOFF(off);
                u64 in_page = PAGE_SLICE_IN_PAGE_OFF(off);
                struct page_slice_entry *pe;
                u64 chunk;

                pe = page_slice_lookup(ent->slice, pgoff);
                if (!pe) {
                        break;
                }

                chunk = PAGE_SIZE - in_page;
                if (chunk > len - done) {
                        chunk = len - done;
                }

                vfs_pcache_touch_page(ent, pe);
                done += chunk;
        }
}

static bool vfs_pcache_flush_entry(vfs_pcache_entry_t *ent)
{
        u8 *dst;

        if (!ent || !ent->valid || !ent->dirty || !ent->slice) {
                return true;
        }

        if (ent->backend_caps & VFS_BACKEND_CAP_FLUSH_DROP) {
                ent->dirty = false;
                return true;
        }

        if (!(ent->backend_caps & VFS_BACKEND_CAP_WRITE_SOURCE)
            || !(ent->backend_caps & VFS_BACKEND_CAP_WRITE_CACHE)
            || !ent->storage) {
                ent->dirty = false;
                return true;
        }

        dst = ((ramfs_entry_t *)ent->storage)->data;
        if (!dst) {
                ent->dirty = false;
                return true;
        }

        if (page_slice_copy_to_buffer(ent->slice, 0, dst, (size_t)ent->size)
            != REND_SUCCESS) {
                return false;
        }

        ((ramfs_entry_t *)ent->storage)->size = ent->size;
        ent->dirty = false;
        return true;
}

static void vfs_pcache_destroy_entry(vfs_pcache_entry_t *ent)
{
        if (!ent) {
                return;
        }

        vfs_pcache_clear_page_lru(ent);
        if (list_node_is_valid(&ent->lru_node)
            && !list_node_is_detached(&ent->lru_node)) {
                list_del_init(&ent->lru_node);
        }
        if (ent->slice) {
                page_slice_destroy(&ent->slice);
        }

        ent->slice = NULL;
        ent->size = 0;
        ent->storage = NULL;
        ent->backend_caps = 0;
        ent->dirty = false;
        ent->valid = false;
        ent->path[0] = '\0';
        INIT_LIST_HEAD(&ent->lru_node);
}

/* Best-effort flush then free (used by drop/reset). Eviction uses careful path.
 */
static void vfs_pcache_free_entry(vfs_pcache_entry_t *ent)
{
        if (!ent) {
                return;
        }

        (void)vfs_pcache_flush_entry(ent);
        vfs_pcache_destroy_entry(ent);
}

static void vfs_pcache_evict_one(void)
{
        struct list_entry *node;
        vfs_pcache_entry_t *ent;

        if (!list_empty(&vfs_pcache_inactive)) {
                node = vfs_pcache_inactive.prev;
        } else if (!list_empty(&vfs_pcache_active)) {
                ent = list_entry(
                        vfs_pcache_active.prev, vfs_pcache_entry_t, lru_node);
                list_del_init(&ent->lru_node);
                list_add_head(&ent->lru_node, &vfs_pcache_inactive);
                node = vfs_pcache_inactive.prev;
        } else {
                return;
        }

        ent = list_entry(node, vfs_pcache_entry_t, lru_node);
        if (ent->dirty && !vfs_pcache_flush_entry(ent)) {
                /* Keep dirty; rotate toward MRU so we try another victim next.
                 */
                list_del_init(&ent->lru_node);
                list_add_head(&ent->lru_node, &vfs_pcache_active);
                return;
        }
        vfs_pcache_destroy_entry(ent);
}

void vfs_page_cache_reset(void)
{
        u32 i;
        u32 n;

        vfs_pcache_tab_ensure();
        n = vfs_slice_table_count(&vfs_pcache_tab);
        for (i = 0; i < n; i++) {
                vfs_pcache_entry_t *e = vfs_pcache_at(i);

                if (!e) {
                        continue;
                }
                if (e->valid) {
                        vfs_pcache_free_entry(e);
                } else {
                        INIT_LIST_HEAD(&e->lru_node);
                        INIT_LIST_HEAD(&e->pages_active);
                        INIT_LIST_HEAD(&e->pages_inactive);
                }
        }
        vfs_slice_table_destroy(&vfs_pcache_tab);
        vfs_pcache_ready = false;
        INIT_LIST_HEAD(&vfs_pcache_active);
        INIT_LIST_HEAD(&vfs_pcache_inactive);
        vfs_pcache_tab_ensure();
}

void vfs_page_cache_drop(const char *path)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;

        if (!path) {
                return;
        }

        vfs_path_normalize(path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (ent) {
                vfs_pcache_free_entry(ent);
        }
}

static void vfs_pcache_link_new_pages(vfs_pcache_entry_t *ent,
                                      struct page_slice *slice, u64 pg_count)
{
        u64 pgoff;

        if (!ent || !slice) {
                return;
        }
        for (pgoff = 0; pgoff < pg_count; pgoff++) {
                struct page_slice_entry *pe = page_slice_lookup(slice, pgoff);

                if (pe) {
                        INIT_LIST_HEAD(&pe->page_list_node);
                        vfs_pcache_page_link_inactive(ent, pe);
                }
        }
}

static error_t vfs_pcache_fill_slice_from_kva(struct page_slice **slice_out,
                                              vaddr src, u64 size,
                                              vfs_pcache_entry_t *ent)
{
        struct allocator *alloc = vfs_pcache_alloc();
        struct page_slice *slice;
        u64 pg_count;
        u64 pgoff;
        error_t err;

        if (!slice_out || src == 0 || size == 0 || !alloc) {
                return -E_IN_PARAM;
        }

        *slice_out = NULL;
        slice = page_slice_create(0, size);
        if (!slice) {
                return -E_REND_NO_MEM;
        }

        pg_count = PAGE_SLICE_SIZE_TO_PAGE_COUNT(size);
        for (pgoff = 0; pgoff < pg_count; pgoff++) {
                vaddr page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);
                u64 off = pgoff * PAGE_SIZE;
                size_t copy_len = PAGE_SIZE;

                if (!page) {
                        err = -E_REND_NO_MEM;
                        goto fail;
                }
                if (off + copy_len > size) {
                        copy_len = (size_t)(size - off);
                }

                memcpy((void *)page, (void *)(src + off), copy_len);
                if (copy_len < PAGE_SIZE) {
                        memset((void *)(page + copy_len),
                               0,
                               PAGE_SIZE - copy_len);
                }

                err = page_slice_insert_page(slice, pgoff, page, 0);
                if (err != REND_SUCCESS) {
                        alloc->m_free(alloc, (void*)page);
                        goto fail;
                }
        }

        vfs_pcache_link_new_pages(ent, slice, pg_count);
        *slice_out = slice;
        return REND_SUCCESS;
fail:
        page_slice_destroy(&slice);
        return err;
}

/*
 * Non-mapped backends (vfat): pull via leaf READ into a private slice.
 * Call only from syscall / kern_load / clone — never from VFS data coop
 * (that would block the data loop inside FAT→blk nest).
 */
static error_t vfs_pcache_fill_slice_from_backend(struct page_slice **slice_out,
                                                  const vfs_inode_t *ino,
                                                  vfs_pcache_entry_t *ent)
{
        struct allocator *alloc = vfs_pcache_alloc();
        struct page_slice *slice;
        u64 size;
        u64 pg_count;
        u64 pgoff;
        error_t err;

        if (!slice_out || !ino || !ino->backend_port || ino->size == 0
            || !alloc || !alloc->m_alloc || !alloc->m_free) {
                return -E_IN_PARAM;
        }
        if (!(ino->backend_caps & VFS_BACKEND_CAP_READ_SOURCE)) {
                return -E_IN_PARAM;
        }

        *slice_out = NULL;
        size = ino->size;
        slice = page_slice_create(0, size);
        if (!slice) {
                return -E_REND_NO_MEM;
        }

        pg_count = PAGE_SLICE_SIZE_TO_PAGE_COUNT(size);
        for (pgoff = 0; pgoff < pg_count; pgoff++) {
                vaddr page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);
                u64 off = pgoff * PAGE_SIZE;
                u64 chunk = PAGE_SIZE;
                vfs_backend_req_t req;
                i64 nread;

                if (!page) {
                        err = -E_REND_NO_MEM;
                        goto fail;
                }
                if (chunk > size - off) {
                        chunk = size - off;
                }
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
                        err = -E_RENDEZVOS;
                        goto fail;
                }

                err = page_slice_insert_page(slice, pgoff, page, 0);
                if (err != REND_SUCCESS) {
                        alloc->m_free(alloc, (void*)page);
                        goto fail;
                }
        }

        vfs_pcache_link_new_pages(ent, slice, pg_count);
        *slice_out = slice;
        return REND_SUCCESS;
fail:
        page_slice_destroy(&slice);
        return err;
}

static error_t vfs_pcache_fill_slice_for_inode(struct page_slice **slice_out,
                                               const vfs_inode_t *ino,
                                               vfs_pcache_entry_t *ent)
{
        vaddr kva;

        if (!ino || ino->is_dir || ino->size == 0) {
                return -E_IN_PARAM;
        }

        kva = vfs_inode_source_kva(ino);
        if (kva != 0) {
                return vfs_pcache_fill_slice_from_kva(slice_out, kva, ino->size,
                                                      ent);
        }
        return vfs_pcache_fill_slice_from_backend(slice_out, ino, ent);
}

static vfs_pcache_entry_t *vfs_pcache_alloc_slot(const char *path)
{
        u32 i;
        u32 n;
        u32 idx;
        vfs_pcache_entry_t *ent;
        error_t err;

        vfs_pcache_tab_ensure();
        if (!vfs_pcache_ready) {
                return NULL;
        }

        n = vfs_slice_table_count(&vfs_pcache_tab);
        for (i = 0; i < n; i++) {
                ent = vfs_pcache_at(i);
                if (ent && !ent->valid) {
                        goto init_slot;
                }
        }

        /* Grow until soft max, then evict. */
        if (n < vfs_pcache_tab.soft_max) {
                err = vfs_slice_table_push_zero(&vfs_pcache_tab, &idx);
                if (err == REND_SUCCESS) {
                        ent = vfs_pcache_at(idx);
                        if (ent) {
                                goto init_slot;
                        }
                        vfs_slice_table_pop_last(&vfs_pcache_tab);
                }
        }

        vfs_pcache_evict_one();

        n = vfs_slice_table_count(&vfs_pcache_tab);
        for (i = 0; i < n; i++) {
                ent = vfs_pcache_at(i);
                if (ent && !ent->valid) {
                        goto init_slot;
                }
        }

        return NULL;

init_slot:
        ent->slice = NULL;
        ent->size = 0;
        ent->storage = NULL;
        ent->backend_caps = 0;
        ent->dirty = false;
        INIT_LIST_HEAD(&ent->pages_active);
        INIT_LIST_HEAD(&ent->pages_inactive);
        INIT_LIST_HEAD(&ent->lru_node);
        strncpy(ent->path, path, sizeof(ent->path) - 1);
        ent->path[sizeof(ent->path) - 1] = '\0';
        ent->valid = true;
        list_add_tail(&ent->lru_node, &vfs_pcache_inactive);
        return ent;
}

/*
 * Install a complete slice into the shared cache if the path has no entry.
 * Clones @src so the caller's owned slice stays independent.
 * Never publishes while another incomplete slot exists for the path.
 */
static void vfs_pcache_try_publish(const vfs_inode_t *ino,
                                   struct page_slice *src)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;
        struct page_slice *clone = NULL;
        error_t err;
        u64 pg_count;

        if (!ino || !src || ino->is_dir || ino->size == 0
            || ino->size > VFS_PCACHE_MAX_CACHED) {
                return;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (ent) {
                return;
        }

        err = page_slice_clone(&clone, src);
        if (err != REND_SUCCESS || !clone) {
                return;
        }

        ent = vfs_pcache_find(norm);
        if (ent) {
                page_slice_destroy(&clone);
                return;
        }

        ent = vfs_pcache_alloc_slot(norm);
        if (!ent || ent->slice) {
                page_slice_destroy(&clone);
                return;
        }

        ent->size = ino->size;
        ent->backend_caps = ino->backend_caps;
        ent->storage = ino->storage;
        ent->dirty = false;
        pg_count = PAGE_SLICE_SIZE_TO_PAGE_COUNT(ino->size);
        vfs_pcache_link_new_pages(ent, clone, pg_count);
        ent->slice = clone;
}

static vfs_pcache_entry_t *vfs_pcache_ensure(const vfs_inode_t *ino)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;
        struct page_slice *slice = NULL;
        error_t err;
        u64 pg_count;
        vaddr kva;

        if (!ino || ino->is_dir || ino->size == 0
            || ino->size > VFS_PCACHE_MAX_CACHED) {
                return NULL;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (ent && ent->slice) {
                return ent;
        }
        /* Incomplete slot: wait out via private fill paths, do not attach. */
        if (ent && !ent->slice) {
                return NULL;
        }

        /*
         * Shared ensure only populates mapped backends (cpio/ramfs KVA).
         * FAT/backend sync fill stays on private clone/kern_load paths —
         * D3 gate was clean that way; ensure+sync overlapped VFS→FAT→blk
         * nest (2026-08-01 class) and showed intermittent aarch64 stalls.
         */
        kva = vfs_inode_source_kva(ino);
        if (kva == 0) {
                return NULL;
        }

        err = vfs_pcache_fill_slice_from_kva(&slice, kva, ino->size, NULL);
        if (err != REND_SUCCESS || !slice) {
                return NULL;
        }

        ent = vfs_pcache_find(norm);
        if (ent && ent->slice) {
                page_slice_destroy(&slice);
                return ent;
        }
        if (ent && !ent->slice) {
                page_slice_destroy(&slice);
                return NULL;
        }

        ent = vfs_pcache_alloc_slot(norm);
        if (!ent) {
                page_slice_destroy(&slice);
                return NULL;
        }
        if (ent->slice) {
                page_slice_destroy(&slice);
                return ent;
        }

        ent->size = ino->size;
        ent->backend_caps = ino->backend_caps;
        ent->storage = ino->storage;
        ent->dirty = false;
        pg_count = PAGE_SLICE_SIZE_TO_PAGE_COUNT(ino->size);
        vfs_pcache_link_new_pages(ent, slice, pg_count);
        ent->slice = slice;
        return ent;
}

static i64 vfs_pcache_read_direct(const vfs_inode_t *ino, u64 offset, void *buf,
                                  u64 len)
{
        cpio_rofs_stat_t st;
        i64 ret;

        if (!ino || !buf) {
                return -LINUX_EINVAL;
        }
        if (offset >= ino->size) {
                return 0;
        }

        if (len > ino->size - offset) {
                len = ino->size - offset;
        }

        if ((ino->backend_caps & VFS_BACKEND_CAP_WRITE_SOURCE)
            && (ino->backend_caps & VFS_BACKEND_CAP_WRITE_CACHE)) {
                ramfs_entry_t *ram = vfs_inode_ramfs_storage(ino);

                if (!ram) {
                        return -LINUX_EINVAL;
                }
                ret = ramfs_read(ram, offset, buf, len);
        } else if (vfs_inode_source_kva(ino) != 0) {
                st.mode = ino->mode;
                st.size = ino->size;
                st.is_dir = ino->is_dir;
                st.data = (const u8 *)ino->storage;
                ret = cpio_rofs_read(&st, offset, buf, len);
        } else {
                /* FAT / non-mapped: no direct blob; caller must nest or fill. */
                return -LINUX_EIO;
        }

        if (ret < 0) {
                return -LINUX_EINVAL;
        }
        return ret;
}

static i64 vfs_pcache_copy_from_entry(vfs_pcache_entry_t *ent, u64 offset,
                                      void *buf, u64 len)
{
        u64 avail;
        error_t err;

        if (!ent || !ent->slice || !buf) {
                return -LINUX_EINVAL;
        }
        if (offset >= ent->size) {
                return 0;
        }

        avail = ent->size - offset;
        if (len > avail) {
                len = avail;
        }

        vfs_pcache_touch_file(ent);
        vfs_pcache_touch_pages(ent, offset, len);

        err = page_slice_copy_to_buffer(ent->slice, offset, buf, (size_t)len);
        if (err != REND_SUCCESS) {
                return -LINUX_EIO;
        }
        return (i64)len;
}

/*
 * Insert one fully fetched page (copy_len ≤ PAGE_SIZE; the tail shorter
 * than a page is EOF padding and legal to zero). Existing page: touch only.
 */
static void vfs_pcache_fill_page(vfs_pcache_entry_t *ent, u64 pgoff,
                                 const u8 *src, u64 copy_len)
{
        struct allocator *alloc = vfs_pcache_alloc();
        struct page_slice_entry *pe;
        vaddr page;
        error_t err;

        if (!ent || !ent->slice || !alloc || !alloc->m_alloc
            || !alloc->m_free) {
                return;
        }

        pe = page_slice_lookup(ent->slice, pgoff);
        if (pe) {
                vfs_pcache_touch_page(ent, pe);
                return;
        }

        page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);
        if (!page) {
                return;
        }
        memcpy((void *)page, src, (size_t)copy_len);
        if (copy_len < PAGE_SIZE) {
                memset((void *)(page + copy_len), 0, PAGE_SIZE - copy_len);
        }

        err = page_slice_insert_page(ent->slice, pgoff, page, 0);
        if (err != REND_SUCCESS) {
                alloc->m_free(alloc, (void *)page);
                return;
        }
        pe = page_slice_lookup(ent->slice, pgoff);
        if (pe) {
                INIT_LIST_HEAD(&pe->page_list_node);
                vfs_pcache_page_link_inactive(ent, pe);
        }
}

void vfs_page_cache_fill_inode(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;
        u64 done = 0;

        if (!ino || !buf || len == 0 || ino->is_dir) {
                return;
        }
        if (ino->size == 0 || ino->size > VFS_PCACHE_MAX_CACHED) {
                return;
        }
        if (offset >= ino->size) {
                return;
        }
        /* Mapped backends (cpio/ramfs) populate through their own read path. */
        if (vfs_inode_source_kva(ino) != 0) {
                return;
        }
        if (len > ino->size - offset) {
                len = ino->size - offset;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (ent && ent->size != ino->size) {
                /* Stale size (file truncated/resized elsewhere): recreate. */
                vfs_pcache_free_entry(ent);
                ent = NULL;
        }
        if (!ent) {
                ent = vfs_pcache_alloc_slot(norm);
                if (!ent) {
                        return;
                }
                ent->size = ino->size;
                ent->backend_caps = ino->backend_caps;
                ent->storage = ino->storage;
                ent->dirty = false;
                ent->slice = page_slice_create(0, (size_t)ino->size);
                if (!ent->slice) {
                        vfs_pcache_destroy_entry(ent);
                        return;
                }
        }
        if (!ent->slice) {
                return;
        }

        while (done < len) {
                u64 off = offset + done;
                u64 pgoff = PAGE_SLICE_BYTE_TO_PGOFF(off);
                u64 in_page = PAGE_SLICE_IN_PAGE_OFF(off);
                u64 page_start = pgoff * PAGE_SIZE;
                u64 page_avail = PAGE_SIZE;
                u64 take;

                if (page_start + page_avail > ino->size) {
                        page_avail = ino->size - page_start;
                }

                /*
                 * Cache only pages fully covered by the fetched window:
                 * a partial page would store zeros for bytes we never
                 * read. Read requests are page-snapped (vfs_fsm_io.c),
                 * so a sequential miss hits this fast path every round.
                 */
                if (in_page != 0 || (len - done) < page_avail) {
                        take = PAGE_SIZE - in_page;
                        if (take > (len - done)) {
                                take = len - done;
                        }
                        done += take;
                        continue;
                }

                vfs_pcache_fill_page(ent, pgoff, (const u8 *)buf + done,
                                     page_avail);
                done += page_avail;
        }

        vfs_pcache_touch_file(ent);
}

i64 vfs_page_cache_try_read_inode(const vfs_inode_t *ino, u64 offset, void *buf,
                                  u64 len)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;

        if (!ino || !buf) {
                return -LINUX_EINVAL;
        }
        if (ino->is_dir) {
                return -LINUX_EISDIR;
        }
        if (offset >= ino->size) {
                return 0;
        }
        if (len > ino->size - offset) {
                len = ino->size - offset;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (!ent || !ent->slice) {
                return -LINUX_EAGAIN;
        }
        return vfs_pcache_copy_from_entry(ent, offset, buf, len);
}

i64 vfs_page_cache_read_inode(const vfs_inode_t *ino, u64 offset, void *buf,
                              u64 len)
{
        vfs_pcache_entry_t *ent;
        i64 n;

        if (!ino || !buf) {
                return -LINUX_EINVAL;
        }
        if (ino->is_dir) {
                return -LINUX_EISDIR;
        }
        if (offset >= ino->size) {
                return 0;
        }

        if (len > ino->size - offset) {
                len = ino->size - offset;
        }

        /*
         * May sync-fill (KVA or backend). Callers: ramfs/cpio backends and
         * clone/ensure from syscall — not VFS data coop (use try_read).
         */
        ent = vfs_pcache_ensure(ino);
        if (!ent || !ent->slice) {
                return vfs_pcache_read_direct(ino, offset, buf, len);
        }

        n = vfs_pcache_copy_from_entry(ent, offset, buf, len);
        if (n < 0) {
                return vfs_pcache_read_direct(ino, offset, buf, len);
        }
        return n;
}

static error_t vfs_pcache_fill_owned_slice(const vfs_inode_t *ino,
                                           struct page_slice **out_slice)
{
        if (!ino || !out_slice || ino->is_dir || ino->size == 0) {
                return -E_IN_PARAM;
        }

        *out_slice = NULL;
        return vfs_pcache_fill_slice_for_inode(out_slice, ino, NULL);
}

i64 vfs_page_cache_clone_inode(const vfs_inode_t *ino,
                               struct page_slice **out_slice)
{
        vfs_pcache_entry_t *ent;
        error_t err;

        if (!ino || !out_slice) {
                return -LINUX_EINVAL;
        }
        if (ino->is_dir) {
                return -LINUX_EISDIR;
        }
        if (ino->size == 0) {
                return -LINUX_EINVAL;
        }

        *out_slice = NULL;

        if (ino->size > VFS_PCACHE_MAX_CACHED) {
                err = vfs_pcache_fill_owned_slice(ino, out_slice);
                return (err == REND_SUCCESS) ? 0 : -LINUX_ENOMEM;
        }

        ent = vfs_pcache_ensure(ino);
        if (ent && ent->slice) {
                vfs_pcache_touch_file(ent);
                err = page_slice_clone(out_slice, ent->slice);
                return (err == REND_SUCCESS) ? 0 : -LINUX_ENOMEM;
        }

        /*
         * Miss / non-mapped backend: private sync fill (may nest FAT→blk).
         * Publish is best-effort for later try_read hits; failure to publish
         * must not affect the owned slice returned to exec.
         */
        err = vfs_pcache_fill_owned_slice(ino, out_slice);
        if (err != REND_SUCCESS) {
                return -LINUX_ENOMEM;
        }
        vfs_pcache_try_publish(ino, *out_slice);
        return 0;
}

static i64 vfs_pcache_write_entry(vfs_pcache_entry_t *ent, u64 offset,
                                  const void *buf, u64 len)
{
        u64 pgoff;
        u64 done = 0;

        if (!ent || !ent->slice || !buf || len == 0) {
                return -LINUX_EINVAL;
        }

        vfs_pcache_touch_file(ent);

        if (offset >= ent->size) {
                return 0;
        }

        if (offset + len > ent->size) {
                len = ent->size - offset;
        }

        while (done < len) {
                u64 off = offset + done;
                u64 in_page = PAGE_SLICE_IN_PAGE_OFF(off);
                struct page_slice_entry *entry;
                size_t chunk;

                pgoff = PAGE_SLICE_BYTE_TO_PGOFF(off);
                entry = page_slice_lookup(ent->slice, pgoff);
                if (!entry) {
                        break;
                }

                chunk = PAGE_SIZE - (size_t)in_page;
                if (chunk > len - done) {
                        chunk = (size_t)(len - done);
                }

                memcpy((void *)(entry->kernel_virtual_address + in_page),
                       (const u8 *)buf + done,
                       chunk);
                entry->flags |= VFS_PCACHE_PAGE_DIRTY;
                vfs_pcache_touch_page(ent, entry);
                done += chunk;
        }

        ent->dirty = true;
        return (i64)done;
}

i64 vfs_page_cache_write_inode(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len)
{
        vfs_pcache_entry_t *ent;

        if (!ino || !buf) {
                return -LINUX_EINVAL;
        }
        if (ino->is_dir) {
                return -LINUX_EISDIR;
        }
        if (len == 0) {
                return 0;
        }

        ent = vfs_pcache_ensure(ino);
        if (!ent || !ent->slice) {
                return -LINUX_ENOMEM;
        }

        return vfs_pcache_write_entry(ent, offset, buf, len);
}

void vfs_page_cache_sync_write(const vfs_inode_t *ino, u64 offset,
                               const void *buf, u64 len)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;

        if (!ino || !buf || len == 0) {
                return;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (!ent || !ent->slice) {
                return;
        }

        (void)vfs_pcache_write_entry(ent, offset, buf, len);
}

i64 vfs_page_cache_flush_backing(const vfs_inode_t *ino)
{
        char norm[VFS_PATH_MAX];
        vfs_pcache_entry_t *ent;

        if (!ino) {
                return -LINUX_EINVAL;
        }

        vfs_path_normalize(ino->path, norm, sizeof(norm));
        ent = vfs_pcache_find(norm);
        if (!ent) {
                return 0;
        }

        if (ino->backend_caps & VFS_BACKEND_CAP_FLUSH_DROP) {
                vfs_pcache_free_entry(ent);
                return 0;
        }

        vfs_pcache_flush_entry(ent);
        return 0;
}

void vfs_page_cache_drop_backing(const vfs_inode_t *ino)
{
        if (!ino) {
                return;
        }
        vfs_page_cache_drop(ino->path);
}
