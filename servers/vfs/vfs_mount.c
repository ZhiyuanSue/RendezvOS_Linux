#include "vfs_mount.h"

#include "fat32_rofs.h"
#include "vfs_backend.h"
#include "vfs_handle.h"
#include "vfs_namespace.h"
#include "vfs_slice_table.h"
#include <linux_compat/fs/vfs_path.h>

#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/linux_mount.h>

typedef struct vfs_mount_rec {
        char source[VFS_PATH_MAX];
        char target[VFS_PATH_MAX];
        char fstype[16];
        char backend_port[VFS_MOUNT_PORT_NAME_MAX];
        u64 flags;
        bool overlay;
        bool active;
} vfs_mount_rec_t;

static vfs_slice_table_t vfs_mount_tab;

static vfs_mount_rec_t *vfs_mount_at(u32 i)
{
        return (vfs_mount_rec_t *)vfs_slice_table_ptr(&vfs_mount_tab, i);
}

static bool vfs_mount_path_under_or_equal(const char *path, const char *mount)
{
        char norm_path[VFS_PATH_MAX];
        char norm_mount[VFS_PATH_MAX];
        u64 mlen;

        if (!path || !mount) {
                return false;
        }

        vfs_path_normalize(path, norm_path, sizeof(norm_path));
        vfs_path_normalize(mount, norm_mount, sizeof(norm_mount));

        if (vfs_path_equal(norm_path, norm_mount)) {
                return true;
        }

        mlen = strlen(norm_mount);
        if (mlen <= 1) {
                return norm_path[0] == '/' && norm_path[1] != '\0';
        }

        /*
         * Prefix match: do not use strcmp_s(path, mount, mlen) — that helper
         * returns *s1-*s2 after n bytes, so "/disk/x" vs "/disk" looks unequal.
         */
        {
                u64 i;

                for (i = 0; i < mlen; i++) {
                        if (norm_path[i] != norm_mount[i]) {
                                return false;
                        }
                }
        }

        return norm_path[mlen] == '/';
}

void vfs_mount_reset(void)
{
        vfs_slice_table_destroy(&vfs_mount_tab);
        if (vfs_slice_table_init(&vfs_mount_tab, sizeof(vfs_mount_rec_t), 8)
            == REND_SUCCESS) {
                vfs_mount_tab.soft_max = VFS_MOUNT_SOFT_MAX;
        }
}

const char *vfs_mount_backend_port_for_path(const char *path)
{
        vfs_mount_view_t view;

        if (!vfs_mount_view_for_path(path, &view)) {
                return NULL;
        }

        return view.backend_port;
}

bool vfs_mount_relpath(const char *abs, const char *target, char *out,
                       u64 out_cap)
{
        char norm_abs[VFS_PATH_MAX];
        char norm_tgt[VFS_PATH_MAX];
        u64 tlen;

        if (!abs || !target || !out || out_cap == 0)
                return false;

        vfs_path_normalize(abs, norm_abs, sizeof(norm_abs));
        vfs_path_normalize(target, norm_tgt, sizeof(norm_tgt));

        if (!vfs_mount_path_under_or_equal(norm_abs, norm_tgt))
                return false;

        if (vfs_path_equal(norm_abs, norm_tgt)) {
                if (out_cap < 2)
                        return false;
                out[0] = '/';
                out[1] = '\0';
                return true;
        }

        /* Root mount: relative path is the absolute path itself. */
        if (vfs_path_is_root(norm_tgt)) {
                if (strlen(norm_abs) + 1 > out_cap)
                        return false;
                strncpy(out, norm_abs, out_cap - 1);
                out[out_cap - 1] = '\0';
                return true;
        }

        tlen = strlen(norm_tgt);
        /* norm_abs is "/target/rest" — skip target, keep leading '/' of rest. */
        if (strlen(norm_abs + tlen) + 1 > out_cap)
                return false;
        strncpy(out, norm_abs + tlen, out_cap - 1);
        out[out_cap - 1] = '\0';
        return true;
}

bool vfs_mount_view_for_path(const char *path, vfs_mount_view_t *out)
{
        u32 i;
        u32 n;
        char norm[VFS_PATH_MAX];
        u64 best_len = 0;
        vfs_mount_rec_t *best = NULL;

        if (!path) {
                return false;
        }

        vfs_path_normalize(path, norm, sizeof(norm));
        n = vfs_slice_table_count(&vfs_mount_tab);

        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);
                u64 mlen;

                if (!m || !m->active || m->overlay || !m->backend_port[0]) {
                        continue;
                }
                if (!vfs_mount_path_under_or_equal(norm, m->target)) {
                        continue;
                }

                mlen = strlen(m->target);
                if (mlen > best_len) {
                        best_len = mlen;
                        best = m;
                }
        }

        if (!best) {
                return false;
        }

        if (out) {
                out->target = best->target;
                out->backend_port = best->backend_port;
                out->fstype = best->fstype;
                out->flags = best->flags;
        }
        return true;
}

const char *vfs_mount_overlay_port(void)
{
        u32 i;
        u32 n;

        n = vfs_slice_table_count(&vfs_mount_tab);
        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (m && m->active && m->overlay && m->backend_port[0]) {
                        return m->backend_port;
                }
        }
        return NULL;
}

bool vfs_mount_backend_path(const char *abs, const char *port, char *out,
                            u64 out_cap)
{
        vfs_mount_view_t view;
        const char *overlay;
        char norm[VFS_PATH_MAX];

        if (!abs || !port || !out || out_cap == 0) {
                return false;
        }

        vfs_path_normalize(abs, norm, sizeof(norm));
        overlay = vfs_mount_overlay_port();
        if (overlay && strcmp_s(port, overlay, VFS_MOUNT_PORT_NAME_MAX) == 0) {
                if (strlen(norm) + 1 > out_cap) {
                        return false;
                }
                strncpy(out, norm, out_cap - 1);
                out[out_cap - 1] = '\0';
                return true;
        }

        if (!vfs_mount_view_for_path(norm, &view) || !view.backend_port
            || strcmp_s(port, view.backend_port, VFS_MOUNT_PORT_NAME_MAX)
                       != 0) {
                return false;
        }
        return vfs_mount_relpath(norm, view.target, out, out_cap);
}

i64 vfs_mount_register_prepare(const char *source, const char *target,
                               const char *fstype, u64 flags,
                               const char **port_out, char *norm_out,
                               u64 norm_cap, bool *need_mkdir)
{
        u32 i;
        u32 n;
        u32 idx;
        char norm[VFS_PATH_MAX];
        const char *backend_port;
        vfs_mount_rec_t *slot;
        error_t err;

        if (!target || !fstype || !port_out || !norm_out || norm_cap == 0
            || !need_mkdir) {
                return -LINUX_EINVAL;
        }

        *port_out = NULL;
        *need_mkdir = false;

        backend_port = vfs_backend_port_for_mount(source, fstype);
        if (!backend_port) {
                return -LINUX_ENODEV;
        }

        vfs_path_normalize(target, norm, sizeof(norm));
        if (!vfs_path_is_root(norm) && norm[0] == '\0') {
                return -LINUX_EINVAL;
        }
        if (strlen(norm) + 1 > norm_cap) {
                return -LINUX_ENAMETOOLONG;
        }
        strncpy(norm_out, norm, norm_cap - 1);
        norm_out[norm_cap - 1] = '\0';

        n = vfs_slice_table_count(&vfs_mount_tab);
        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (!m || !m->active) {
                        continue;
                }
                if ((flags & VFS_MOUNT_OVERLAY) != 0) {
                        if (m->overlay) {
                                return 0;
                        }
                        continue;
                }
                if (!m->overlay && vfs_path_equal(m->target, norm)) {
                        return 0;
                }
        }

        slot = NULL;
        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (m && !m->active) {
                        slot = m;
                        break;
                }
        }
        if (!slot) {
                err = vfs_slice_table_push_zero(&vfs_mount_tab, &idx);
                if (err != REND_SUCCESS) {
                        return -LINUX_ENOMEM;
                }
                slot = vfs_mount_at(idx);
                if (!slot) {
                        vfs_slice_table_pop_last(&vfs_mount_tab);
                        return -LINUX_ENOMEM;
                }
        }

        memset(slot, 0, sizeof(*slot));
        if (source) {
                strncpy(slot->source, source, sizeof(slot->source) - 1);
        }
        strncpy(slot->target, norm, sizeof(slot->target) - 1);
        strncpy(slot->fstype, fstype, sizeof(slot->fstype) - 1);
        strncpy(slot->backend_port,
                backend_port,
                sizeof(slot->backend_port) - 1);
        slot->flags = flags;
        slot->overlay = (flags & VFS_MOUNT_OVERLAY) != 0;
        slot->active = true;

        if (!slot->overlay
            && strcmp_s(fstype, VFS_BACKEND_FSTYPE_RAMFS,
                        VFS_BACKEND_FSTYPE_MAX)
                       == 0) {
                *port_out = backend_port;
                *need_mkdir = true;
        }
        return 1;
}

i64 vfs_mount_unregister(const char *target, u64 flags)
{
        u32 i;
        u32 n;
        char norm[VFS_PATH_MAX];

        if (!target) {
                return -LINUX_EINVAL;
        }

        vfs_path_normalize(target, norm, sizeof(norm));
        n = vfs_slice_table_count(&vfs_mount_tab);

        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (m && m->active && vfs_path_equal(m->target, norm)) {
                        char backend[VFS_MOUNT_PORT_NAME_MAX];
                        char fstype[16];
                        bool busy;

                        busy = vfs_handle_busy_under_path(norm);
                        if ((flags & LINUX_MNT_DETACH) == 0 && busy) {
                                return -LINUX_EBUSY;
                        }

                        strncpy(backend, m->backend_port, sizeof(backend) - 1);
                        backend[sizeof(backend) - 1] = '\0';
                        strncpy(fstype, m->fstype, sizeof(fstype) - 1);
                        fstype[sizeof(fstype) - 1] = '\0';

                        if (busy
                            && strcmp_s(fstype, VFS_BACKEND_FSTYPE_VFAT,
                                        VFS_BACKEND_FSTYPE_MAX)
                                   == 0) {
                                /*
                                 * MNT_DETACH here would clear the mount
                                 * record while the FAT instance must stay
                                 * alive for open handles — nothing would
                                 * ever reap it (instance leak). Lazy
                                 * teardown (stop when the last handle under
                                 * the path closes) is unimplemented; refuse
                                 * instead of leaking.
                                 */
                                return -LINUX_EBUSY;
                        }

                        (void)vfs_namespace_set_mount_cover(norm, false);
                        memset(m, 0, sizeof(*m));
                        if (strcmp_s(fstype,
                                     VFS_BACKEND_FSTYPE_VFAT,
                                     VFS_BACKEND_FSTYPE_MAX)
                                    == 0
                            && vfs_mount_count_backend(backend) == 0) {
                                /*
                                 * Async: stop drains FLUSH and joins two
                                 * threads (bounded, but waits all the same).
                                 * This is the VFS data thread — FSM rule
                                 * forbids blocking here; the fat32 reaper
                                 * kthread does the teardown.
                                 */
                                vfs_fat32_stop_listen_async(backend);
                        }
                        return 0;
                }
        }

        return -LINUX_EINVAL;
}

u32 vfs_mount_count_backend(const char *backend_port)
{
        u32 i;
        u32 n;
        u32 cnt = 0;

        if (!backend_port || !backend_port[0]) {
                return 0;
        }
        n = vfs_slice_table_count(&vfs_mount_tab);
        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (m && m->active
                    && strcmp_s(m->backend_port,
                                backend_port,
                                VFS_MOUNT_PORT_NAME_MAX)
                               == 0) {
                        cnt++;
                }
        }
        return cnt;
}

bool vfs_mount_is_mountpoint(const char *path)
{
        u32 i;
        u32 n;

        if (!path) {
                return false;
        }

        n = vfs_slice_table_count(&vfs_mount_tab);
        for (i = 0; i < n; i++) {
                vfs_mount_rec_t *m = vfs_mount_at(i);

                if (m && m->active && !m->overlay
                    && vfs_path_equal(m->target, path)) {
                        return true;
                }
        }

        return false;
}

i64 vfs_mount_apply_cover(const char *target, bool covered)
{
        return vfs_namespace_set_mount_cover(target, covered);
}
