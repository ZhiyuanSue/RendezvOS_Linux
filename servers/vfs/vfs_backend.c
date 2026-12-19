#include "vfs_backend.h"

#include "vfs_backend_ipc.h"
#include "vfs_mount.h"
#include "vfs_slice_table.h"

#include <common/refcount.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/task/thread.h>

typedef struct vfs_backend_entry {
        char port_name[VFS_MOUNT_PORT_NAME_MAX];
        char fstype[VFS_BACKEND_FSTYPE_MAX];
        u32 caps;
        u32 reg_flags;
        u32 service_id;
        Thread_Base *data_thr;
        bool active;
} vfs_backend_entry_t;

static vfs_slice_table_t vfs_backend_tab;
static bool vfs_backend_tab_ready;

static void vfs_backend_tab_ensure(void)
{
        if (vfs_backend_tab_ready) {
                return;
        }
        if (vfs_slice_table_init(
                    &vfs_backend_tab, sizeof(vfs_backend_entry_t), 8)
            == REND_SUCCESS) {
                vfs_backend_tab.soft_max = VFS_BACKEND_REGISTRY_SOFT_MAX;
                vfs_backend_tab_ready = true;
        }
}

static vfs_backend_entry_t *vfs_backend_at(u32 i)
{
        return (vfs_backend_entry_t *)vfs_slice_table_ptr(&vfs_backend_tab, i);
}

static vfs_backend_entry_t *vfs_backend_find_port(const char *port_name)
{
        u32 i;
        u32 n;

        if (!port_name) {
                return NULL;
        }

        vfs_backend_tab_ensure();
        n = vfs_slice_table_count(&vfs_backend_tab);
        for (i = 0; i < n; i++) {
                vfs_backend_entry_t *e = vfs_backend_at(i);

                if (e && e->active
                    && strcmp_s(e->port_name, port_name, VFS_MOUNT_PORT_NAME_MAX)
                               == 0) {
                        return e;
                }
        }

        return NULL;
}

static vfs_backend_entry_t *vfs_backend_alloc_slot(void)
{
        u32 i;
        u32 n;
        u32 idx;
        error_t err;
        vfs_backend_entry_t *e;

        vfs_backend_tab_ensure();
        if (!vfs_backend_tab_ready) {
                return NULL;
        }

        n = vfs_slice_table_count(&vfs_backend_tab);
        for (i = 0; i < n; i++) {
                e = vfs_backend_at(i);

                if (e && !e->active) {
                        memset(e, 0, sizeof(*e));
                        return e;
                }
        }

        err = vfs_slice_table_push_zero(&vfs_backend_tab, &idx);
        if (err != REND_SUCCESS) {
                return NULL;
        }

        e = vfs_backend_at(idx);
        if (!e) {
                vfs_slice_table_pop_last(&vfs_backend_tab);
                return NULL;
        }
        return e;
}

i64 vfs_backend_register(const char *port_name, const char *fstype, u32 caps,
                         u32 reg_flags, Thread_Base *data_thr)
{
        vfs_backend_entry_t *entry;
        Thread_Base *thr = data_thr;
        Thread_Base *old_thr;
        Named_Message_Port_t *listen;

        if (!port_name || !port_name[0]) {
                return -LINUX_EINVAL;
        }

        if ((reg_flags & VFS_BACKEND_REG_UNREGISTER) != 0) {
                return vfs_backend_unregister(port_name);
        }

        entry = vfs_backend_find_port(port_name);
        if (!entry) {
                entry = vfs_backend_alloc_slot();
                if (!entry) {
                        return -LINUX_ENOMEM;
                }
                strncpy(entry->port_name,
                        port_name,
                        sizeof(entry->port_name) - 1);
                entry->port_name[sizeof(entry->port_name) - 1] = '\0';
                entry->active = true;
        }

        listen = thread_lookup_port(port_name);
        if (listen) {
                entry->service_id = listen->service_id;
                ref_put(&listen->refcount, free_named_message_port_ref);
        }

        if (thr && entry->data_thr != thr) {
                if (!ref_get_not_zero(&thr->refcount))
                        return -LINUX_EINVAL;
                old_thr = entry->data_thr;
                entry->data_thr = thr;
                if (old_thr)
                        ref_put(&old_thr->refcount, free_thread_ref);
        } else if (!thr && entry->data_thr) {
                ref_put(&entry->data_thr->refcount, free_thread_ref);
                entry->data_thr = NULL;
        }

        if (fstype) {
                strncpy(entry->fstype, fstype, sizeof(entry->fstype) - 1);
                entry->fstype[sizeof(entry->fstype) - 1] = '\0';
        } else {
                entry->fstype[0] = '\0';
        }

        entry->caps = caps;
        entry->reg_flags = reg_flags;
        return 0;
}

i64 vfs_backend_unregister(const char *port_name)
{
        vfs_backend_entry_t *entry;

        entry = vfs_backend_find_port(port_name);
        if (!entry) {
                return 0;
        }
        if (entry->data_thr) {
                ref_put(&entry->data_thr->refcount, free_thread_ref);
                entry->data_thr = NULL;
        }
        memset(entry, 0, sizeof(*entry));
        return 0;
}

u32 vfs_backend_caps_for_port(const char *port_name)
{
        vfs_backend_entry_t *entry = vfs_backend_find_port(port_name);

        return entry ? entry->caps : 0;
}

Thread_Base *vfs_backend_data_thr(const char *port_name)
{
        vfs_backend_entry_t *entry = vfs_backend_find_port(port_name);

        return entry ? entry->data_thr : NULL;
}

u32 vfs_backend_service_id(const char *port_name)
{
        vfs_backend_entry_t *entry = vfs_backend_find_port(port_name);

        return entry ? entry->service_id : 0;
}

static const char *const vfs_disk_blk_names[VFS_DISK_MAX] = {
        "blk_vd0_listen",
        "blk_vd1_listen",
};
static const char *const vfs_disk_fat_names[VFS_DISK_MAX] = {
        "fat_vd0_listen",
        "fat_vd1_listen",
};

int vfs_disk_index_from_source(const char *source)
{
        if (!source || !source[0]) {
                return -1;
        }
        if (strcmp_s(source, "vd0", 8) == 0
            || strcmp_s(source, "/dev/vd0", 16) == 0
            || strcmp_s(source, "/dev/vda", 16) == 0
            || strcmp_s(source, "/dev/vda2", 16) == 0) {
                return 0;
        }
        if (strcmp_s(source, "vd1", 8) == 0
            || strcmp_s(source, "/dev/vd1", 16) == 0
            || strcmp_s(source, "/dev/vdb", 16) == 0) {
                return 1;
        }
        return -1;
}

const char *vfs_disk_blk_listen(u32 idx)
{
        if (idx >= VFS_DISK_MAX) {
                return NULL;
        }
        return vfs_disk_blk_names[idx];
}

const char *vfs_disk_fat_listen(u32 idx)
{
        if (idx >= VFS_DISK_MAX) {
                return NULL;
        }
        return vfs_disk_fat_names[idx];
}

const char *vfs_backend_port_for_mount(const char *source, const char *fstype)
{
        int idx;
        const char *want;

        if (!fstype || !fstype[0]) {
                return NULL;
        }
        if (strcmp_s(fstype, VFS_BACKEND_FSTYPE_VFAT, VFS_BACKEND_FSTYPE_MAX)
            == 0) {
                idx = vfs_disk_index_from_source(source);
                if (idx < 0) {
                        return NULL;
                }
                want = vfs_disk_fat_listen((u32)idx);
                if (!want || !vfs_backend_port_known(want)) {
                        return NULL;
                }
                return want;
        }
        return vfs_backend_port_for_fstype(fstype);
}

const char *vfs_backend_port_for_fstype(const char *fstype)
{
        u32 i;
        u32 n;

        if (!fstype || !fstype[0]) {
                return NULL;
        }

        vfs_backend_tab_ensure();
        n = vfs_slice_table_count(&vfs_backend_tab);
        for (i = 0; i < n; i++) {
                vfs_backend_entry_t *e = vfs_backend_at(i);

                if (e && e->active && e->fstype[0]
                    && strcmp_s(e->fstype, fstype, VFS_BACKEND_FSTYPE_MAX)
                               == 0) {
                        return e->port_name;
                }
        }

        return NULL;
}

const char *vfs_backend_overlay_port(void)
{
        return vfs_mount_overlay_port();
}

const char *vfs_backend_port_for_path(const char *path)
{
        vfs_mount_view_t view;
        u32 caps;

        if (vfs_mount_view_for_path(path, &view)) {
                caps = vfs_backend_caps_for_port(view.backend_port);
                /* Writable covering mounts create on that backend. */
                if (caps & VFS_BACKEND_CAP_WRITE_SOURCE) {
                        return view.backend_port;
                }
        }

        return vfs_mount_overlay_port();
}

bool vfs_backend_port_known(const char *port_name)
{
        return vfs_backend_find_port(port_name) != NULL;
}

void vfs_backend_mark_online(u32 reg_flags)
{
        (void)reg_flags;
}

bool vfs_backend_boot_io_ready(void)
{
        return vfs_backend_port_known(VFS_BACKEND_PORT_CPIO)
               && vfs_backend_port_known(VFS_BACKEND_PORT_RAMFS);
}

i64 vfs_backend_dispatch(vfs_backend_req_t *req)
{
        if (!req || !req->port) {
                return -LINUX_EINVAL;
        }
        if (!vfs_backend_port_known(req->port)) {
                return -LINUX_ENXIO;
        }

        return vfs_backend_ipc_call(req);
}

static void vfs_backend_req_init(vfs_backend_req_t *req, const char *port,
                                 vfs_backend_op_t op)
{
        memset(req, 0, sizeof(*req));
        req->port = port;
        req->op = op;
        req->result = -LINUX_EINVAL;
}

bool vfs_backend_lookup(const char *port, const char *path, vfs_inode_t *out)
{
        vfs_backend_req_t req;

        if (!port || !path || !out) {
                return false;
        }

        vfs_backend_req_init(&req, port, VFS_BACKEND_OP_LOOKUP);
        req.path = path;
        req.ino_out = out;
        if (vfs_backend_dispatch(&req) != 0) {
                return false;
        }
        return req.result == 0;
}

static i64 vfs_backend_path_op(const char *port, vfs_backend_op_t op,
                               const char *path, const char *path2, u32 mode)
{
        vfs_backend_req_t req;

        if (!port || !path) {
                return -LINUX_EINVAL;
        }

        vfs_backend_req_init(&req, port, op);
        req.path = path;
        req.path2 = path2;
        req.mode_arg = mode;
        (void)vfs_backend_dispatch(&req);
        return req.result;
}

i64 vfs_backend_mkdir(const char *port, const char *path, u32 mode)
{
        return vfs_backend_path_op(
                port, VFS_BACKEND_OP_MKDIR, path, NULL, mode);
}

i64 vfs_backend_unlink(const char *port, const char *path)
{
        return vfs_backend_path_op(port, VFS_BACKEND_OP_UNLINK, path, NULL, 0);
}
