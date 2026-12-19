/*
 * VFS FSM path ops — OPEN / LOOKUP-like / MKDIR / UNLINK / RENAME / LINK / GETDENTS.
 */

#include "vfs_fsm_internal.h"

#include "vfs_backend.h"
#include "vfs_handle.h"
#include "vfs_kstat.h"
#include "vfs_namespace.h"
#include "vfs_open.h"
#include "vfs_page_cache.h"
#include "vfs_perm.h"
#include "vfs_rpc.h"
#include "vfs_mount.h"

#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/linux_mm_radix.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/vmm.h>

#define VFS_S_IFREG 0100000u

typedef i64 (*vfs_fsm_twopath_prep_fn)(const char *oldpath, const char *newpath,
                                        const char **port_out, char *old_out,
                                        u64 old_cap, char *new_out, u64 new_cap,
                                        bool *need_commit);

/* prepare() normalizes into locals first — overlapping in/out is safe. */
static vfs_fsm_disp_t
vfs_fsm_start_twopath(vfs_fsm_job_t *j,
                       vfs_fsm_twopath_prep_fn prepare, vfs_backend_op_t op,
                       vfs_fsm_step_t step)
{
        const char *port = NULL;
        bool need_commit = false;
        i64 prep;

        prep = prepare(j->path,
                       j->path2,
                       &port,
                       j->path,
                       sizeof(j->path),
                       j->path2,
                       sizeof(j->path2),
                       &need_commit);
        if (prep < 0) {
                vfs_fsm_finish(j, prep);
                return VFS_FSM_DONE;
        }
        j->need_commit = need_commit;
        vfs_fsm_job_set_port(j, port);
        return vfs_fsm_park_or_eio(j, op, step);
}

static void vfs_fsm_finish_after_be(vfs_fsm_job_t *j, i64 nested_result,
                                     i64 (*commit)(vfs_fsm_job_t *))
{
        if (nested_result < 0) {
                vfs_fsm_finish(j, nested_result);
                return;
        }
        if (j->need_commit) {
                vfs_fsm_finish(j, commit(j));
                return;
        }
        vfs_fsm_finish(j, 0);
}

static i64 vfs_fsm_commit_unlink(vfs_fsm_job_t *j)
{
        return vfs_namespace_unlink_commit(j->path);
}

static i64 vfs_fsm_commit_rename(vfs_fsm_job_t *j)
{
        return vfs_namespace_rename_commit(j->path, j->path2);
}

static i64 vfs_fsm_commit_link(vfs_fsm_job_t *j)
{
        return vfs_namespace_link_commit(j->path, j->path2);
}

/* 0 = followed (path updated); 1 = no follow; <0 errno. */
static i64 vfs_fsm_try_follow_symlink(vfs_fsm_job_t *j)
{
        char target[VFS_PATH_MAX];
        char resolved[VFS_PATH_MAX];
        const char *base;

        if (!j->follow_symlink || !j->ino.is_symlink) {
                return 1;
        }
        if (!vfs_inode_symlink_target(&j->ino, target, sizeof(target))) {
                return -LINUX_EINVAL;
        }
        base = j->path2[0] ? j->path2 : j->path;
        vfs_join_symlink_target(base, target, resolved, sizeof(resolved));
        if (resolved[0] == '\0') {
                return -LINUX_EINVAL;
        }
        strncpy(j->path, resolved, sizeof(j->path) - 1);
        j->path[sizeof(j->path) - 1] = '\0';
        j->path2[0] = '\0';
        j->follow_symlink = false;
        return 0;
}

static i64 vfs_fsm_finish_lookup_op(vfs_fsm_job_t *j)
{
        u32 check = 0;
        linux_proc_resource_t *task;

        switch (j->kind) {
        case VFS_KIND_STAT:
                task = vfs_task_user_for_pid(j->pid);
                if (!task) {
                        return -LINUX_ESRCH;
                }
                return vfs_store_inode_stat(task, j->user_buf, &j->ino);
        case VFS_KIND_CHDIR:
                if (!j->ino.is_dir) {
                        return -LINUX_ENOTDIR;
                }
                return 0;
        case VFS_KIND_FACCESSAT:
                if (j->mode == 0) {
                        return 0;
                }
                if (j->mode & 4u) {
                        check |= VFS_PERM_R;
                }
                if (j->mode & 2u) {
                        check |= VFS_PERM_W;
                }
                if (j->mode & 1u) {
                        check |= VFS_PERM_X;
                }
                return vfs_perm_check_mode_request(j->ino.mode, check);
        default:
                return -LINUX_EINVAL;
        }
}

static i64 vfs_fsm_store_readlink(vfs_fsm_job_t *j, const char *buf,
                                   i64 len)
{
        linux_proc_resource_t *task;
        u64 copy_len;
        error_t e;

        if (len < 0) {
                return len;
        }
        task = vfs_task_user_for_pid(j->pid);
        if (!task) {
                return -LINUX_ESRCH;
        }
        copy_len = (u64)len;
        if (copy_len >= j->count) {
                copy_len = j->count - 1;
        }
        e = linux_mm_store_to_user(
                task->vs, j->user_buf, buf, (size_t)copy_len + 1);
        if (e != REND_SUCCESS) {
                return -LINUX_EFAULT;
        }
        return len;
}

static vfs_fsm_disp_t vfs_fsm_after_readlink_inode(vfs_fsm_job_t *j)
{
        vfs_mount_view_t mount_view;
        const char *port = NULL;
        i64 ret;

        if (!j->ino.is_symlink) {
                vfs_fsm_finish(j, -LINUX_EINVAL);
                return VFS_FSM_DONE;
        }

        if (vfs_inode_symlink_target(&j->ino, j->path2, sizeof(j->path2))) {
                ret = vfs_fsm_store_readlink(j, j->path2, (i64)strlen(j->path2));
                vfs_fsm_finish(j, ret);
                return VFS_FSM_DONE;
        }

        if (vfs_mount_view_for_path(j->path, &mount_view)) {
                port = mount_view.backend_port;
        } else if (j->ino.backend_port) {
                port = j->ino.backend_port;
        }
        if (!port) {
                vfs_fsm_finish(j, -LINUX_EINVAL);
                return VFS_FSM_DONE;
        }

        vfs_fsm_job_set_port(j, port);
        j->path2[0] = '\0';
        return vfs_fsm_park_or_eio(
                j, VFS_BACKEND_OP_READLINK, VFS_STEP_READLINK);
}

static vfs_fsm_disp_t vfs_fsm_after_inode(vfs_fsm_job_t *j)
{
        i32 acc;
        i64 ret;

        if (j->kind == VFS_KIND_READLINK) {
                return vfs_fsm_after_readlink_inode(j);
        }

        if (j->kind != VFS_KIND_OPEN) {
                vfs_fsm_finish(j, vfs_fsm_finish_lookup_op(j));
                return VFS_FSM_DONE;
        }

        if ((j->flags & (VFS_O_CREAT | VFS_O_EXCL))
            == (VFS_O_CREAT | VFS_O_EXCL)) {
                vfs_fsm_finish(j, -LINUX_EEXIST);
                return VFS_FSM_DONE;
        }

        acc = j->flags & VFS_O_ACCMODE;
        if ((j->flags & VFS_O_TRUNC) && !j->ino.is_dir
            && (acc == VFS_O_WRONLY || acc == VFS_O_RDWR)) {
                if (!j->ino.writable) {
                        vfs_fsm_finish(j, -LINUX_EROFS);
                        return VFS_FSM_DONE;
                }
                if (!j->ino.backend_port) {
                        vfs_fsm_finish(j, -LINUX_ENXIO);
                        return VFS_FSM_DONE;
                }
                vfs_fsm_job_set_port(j, j->ino.backend_port);
                return vfs_fsm_park_or_eio(
                        j, VFS_BACKEND_OP_TRUNCATE, VFS_STEP_TRUNC);
        }

        ret = vfs_open_install(&j->ino, j->flags);
        vfs_fsm_finish(j, ret);
        return VFS_FSM_DONE;
}

static vfs_fsm_disp_t vfs_fsm_open_on_enoent(vfs_fsm_job_t *j)
{
        const char *port = NULL;
        u32 be_mode = 0;
        bool need_commit = false;
        i64 prep;

        if (!(j->flags & VFS_O_CREAT)) {
                vfs_fsm_finish(j, -LINUX_ENOENT);
                return VFS_FSM_DONE;
        }

        if (j->flags & VFS_O_DIRECTORY) {
                prep = vfs_namespace_mkdir_prepare(j->path,
                                                   j->mode,
                                                   &port,
                                                   j->path2,
                                                   sizeof(j->path2),
                                                   &be_mode,
                                                   &need_commit);
                if (prep < 0) {
                        vfs_fsm_finish(j, prep);
                        return VFS_FSM_DONE;
                }
                j->mode = be_mode;
                j->need_commit = need_commit;
                vfs_fsm_job_set_port(j, port);
                return vfs_fsm_park_or_eio(
                        j, VFS_BACKEND_OP_MKDIR, VFS_STEP_MKDIR_BE);
        }

        be_mode = (j->mode & 0777u) | VFS_S_IFREG;
        prep = vfs_namespace_create_prepare(j->path,
                                            be_mode,
                                            &j->ino,
                                            &port,
                                            j->path2,
                                            sizeof(j->path2),
                                            &be_mode,
                                            &need_commit);
        if (prep < 0) {
                vfs_fsm_finish(j, prep);
                return VFS_FSM_DONE;
        }
        j->mode = be_mode;
        vfs_fsm_job_set_port(j, port);
        if (prep == 2) {
                j->need_commit = false;
                return vfs_fsm_park_or_eio(j,
                                            VFS_BACKEND_OP_LOOKUP,
                                            VFS_STEP_CREATE_EXISTING);
        }
        j->need_commit = need_commit;
        return vfs_fsm_park_or_eio(
                j, VFS_BACKEND_OP_CREATE, VFS_STEP_CREATE);
}

static vfs_fsm_disp_t vfs_fsm_start_lookup(vfs_fsm_job_t *j)
{
        const char *port = NULL;
        i64 prep;
        i64 follow;

        j->path2[0] = '\0';
        prep = vfs_namespace_lookup_prepare(
                j->path, &j->ino, &port, j->path2, sizeof(j->path2));
        if (prep < 0) {
                if (j->kind == VFS_KIND_OPEN && prep == -LINUX_ENOENT) {
                        return vfs_fsm_open_on_enoent(j);
                }
                vfs_fsm_finish(j, prep);
                return VFS_FSM_DONE;
        }
        if (prep == 0) {
                follow = vfs_fsm_try_follow_symlink(j);
                if (follow < 0) {
                        vfs_fsm_finish(j, follow);
                        return VFS_FSM_DONE;
                }
                if (follow == 0) {
                        return vfs_fsm_start_lookup(j);
                }
                return vfs_fsm_after_inode(j);
        }

        vfs_fsm_job_set_port(j, port);
        return vfs_fsm_park_or_eio(
                j, VFS_BACKEND_OP_LOOKUP, VFS_STEP_LOOKUP);
}

vfs_fsm_disp_t vfs_fsm_start_path(vfs_fsm_job_t *j)
{
        const char *port = NULL;
        u32 be_mode = 0;
        bool need_commit = false;
        bool need_backend = false;
        i64 prep;

        if (!j) {
                return VFS_FSM_DONE;
        }

        vfs_fsm_apply_cred(j);

        if (j->kind == VFS_KIND_READLINK && j->count == 0) {
                vfs_fsm_finish(j, -LINUX_EINVAL);
                return VFS_FSM_DONE;
        }

        if (j->kind == VFS_KIND_MKDIR) {
                prep = vfs_namespace_mkdir_prepare(j->path,
                                                   j->mode,
                                                   &port,
                                                   j->path2,
                                                   sizeof(j->path2),
                                                   &be_mode,
                                                   &need_commit);
                if (prep < 0) {
                        vfs_fsm_finish(j, prep);
                        return VFS_FSM_DONE;
                }
                j->mode = be_mode;
                j->need_commit = need_commit;
                vfs_fsm_job_set_port(j, port);
                return vfs_fsm_park_or_eio(
                        j, VFS_BACKEND_OP_MKDIR, VFS_STEP_MKDIR_BE);
        }

        if (j->kind == VFS_KIND_UNLINK) {
                if (j->flags & 0x200) {
                        vfs_fsm_finish(j, -LINUX_ENOSYS);
                        return VFS_FSM_DONE;
                }
                prep = vfs_namespace_unlink_prepare(j->path,
                                                    &port,
                                                    j->path2,
                                                    sizeof(j->path2),
                                                    &need_backend,
                                                    &need_commit);
                if (prep < 0) {
                        vfs_fsm_finish(j, prep);
                        return VFS_FSM_DONE;
                }
                j->need_commit = need_commit;
                if (!need_backend) {
                        vfs_fsm_finish(j,
                                        need_commit ?
                                                vfs_namespace_unlink_commit(
                                                        j->path) :
                                                0);
                        return VFS_FSM_DONE;
                }
                vfs_fsm_job_set_port(j, port);
                return vfs_fsm_park_or_eio(j,
                                            VFS_BACKEND_OP_UNLINK,
                                            VFS_STEP_UNLINK_BE);
        }

        if (j->kind == VFS_KIND_RENAME) {
                return vfs_fsm_start_twopath(j,
                                               vfs_namespace_rename_prepare,
                                               VFS_BACKEND_OP_RENAME,
                                               VFS_STEP_RENAME_BE);
        }

        if (j->kind == VFS_KIND_LINK) {
                return vfs_fsm_start_twopath(j,
                                               vfs_namespace_link_prepare,
                                               VFS_BACKEND_OP_LINK,
                                               VFS_STEP_LINK_BE);
        }

        if (j->kind == VFS_KIND_MOUNT) {
                bool need_mkdir = false;

                prep = vfs_mount_register_prepare(j->source,
                                                  j->path,
                                                  j->path2,
                                                  j->count,
                                                  &port,
                                                  j->path,
                                                  sizeof(j->path),
                                                  &need_mkdir);
                if (prep < 0) {
                        vfs_fsm_finish(j, prep);
                        return VFS_FSM_DONE;
                }
                if (prep == 0) {
                        vfs_fsm_finish(j, 0);
                        return VFS_FSM_DONE;
                }
                if (!need_mkdir) {
                        if ((j->count & VFS_MOUNT_OVERLAY) == 0
                            && !vfs_path_is_root(j->path)) {
                                (void)vfs_mount_apply_cover(j->path, true);
                        }
                        vfs_fsm_finish(j, 0);
                        return VFS_FSM_DONE;
                }
                j->mode = 0755u | 0040000u;
                vfs_fsm_job_set_port(j, port);
                if (!vfs_mount_backend_path(j->path,
                                            port,
                                            j->path2,
                                            sizeof(j->path2))) {
                        vfs_fsm_finish(j, -LINUX_ENAMETOOLONG);
                        return VFS_FSM_DONE;
                }
                return vfs_fsm_park_or_eio(
                        j, VFS_BACKEND_OP_MKDIR, VFS_STEP_MKDIR_BE);
        }

        return vfs_fsm_start_lookup(j);
}

void vfs_fsm_resume_path(vfs_fsm_job_t *j,
                          i64 nested_result)
{
        i64 ret;
        i64 follow;

        if (!j) {
                return;
        }

        vfs_fsm_apply_cred(j);
        vfs_fsm_running = j;

        switch (j->step) {
        case VFS_STEP_LOOKUP:
                if (nested_result != 0) {
                        if (j->kind == VFS_KIND_OPEN
                            && nested_result == -LINUX_ENOENT) {
                                (void)vfs_fsm_open_on_enoent(j);
                                return;
                        }
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                /*
                 * Backends under a mount see a stripped path; keep the VFS
                 * absolute path on the inode (getdents/openat rely on it).
                 */
                vfs_inode_fill_path(&j->ino, j->path);
                follow = vfs_fsm_try_follow_symlink(j);
                if (follow < 0) {
                        vfs_fsm_finish(j, follow);
                        return;
                }
                if (follow == 0) {
                        (void)vfs_fsm_start_lookup(j);
                        return;
                }
                (void)vfs_fsm_after_inode(j);
                return;

        case VFS_STEP_CREATE_EXISTING:
                if (nested_result != 0) {
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                vfs_inode_fill_path(&j->ino, j->path);
                if (!j->ino.writable) {
                        vfs_fsm_finish(j, -LINUX_EEXIST);
                        return;
                }
                (void)vfs_fsm_after_inode(j);
                return;

        case VFS_STEP_CREATE:
                if (nested_result < 0) {
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                if (j->need_commit) {
                        ret = vfs_namespace_create_commit(
                                j->path, j->mode, NULL);
                        if (ret < 0) {
                                vfs_fsm_finish(j, ret);
                                return;
                        }
                }
                j->path2[0] = '\0';
                if (vfs_fsm_park_or_eio(j,
                                         VFS_BACKEND_OP_LOOKUP,
                                         VFS_STEP_POST_CREATE_LOOKUP)
                    == VFS_FSM_PARKED) {
                        return;
                }
                return;

        case VFS_STEP_POST_CREATE_LOOKUP:
                if (nested_result != 0) {
                        vfs_fsm_finish(j, -LINUX_EIO);
                        return;
                }
                vfs_inode_fill_path(&j->ino, j->path);
                (void)vfs_fsm_after_inode(j);
                return;

        case VFS_STEP_MKDIR_BE:
                if (j->kind == VFS_KIND_MOUNT) {
                        /* Best-effort mkdir (same as former sync mount). */
                        (void)nested_result;
                        (void)vfs_mount_apply_cover(j->path, true);
                        vfs_fsm_finish(j, 0);
                        return;
                }
                if (nested_result < 0) {
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                if (j->need_commit) {
                        ret = vfs_namespace_mkdir_commit(j->path, j->mode);
                        if (ret < 0) {
                                vfs_fsm_finish(j, ret);
                                return;
                        }
                }
                if (j->kind == VFS_KIND_OPEN) {
                        j->path2[0] = '\0';
                        j->follow_symlink = false;
                        (void)vfs_fsm_start_lookup(j);
                        return;
                }
                vfs_fsm_finish(j, 0);
                return;

        case VFS_STEP_TRUNC:
                if (nested_result < 0) {
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                j->ino.size = 0;
                vfs_page_cache_drop(j->ino.path);
                ret = vfs_open_install(&j->ino, j->flags);
                vfs_fsm_finish(j, ret);
                return;

        case VFS_STEP_UNLINK_BE:
                vfs_fsm_finish_after_be(j, nested_result, vfs_fsm_commit_unlink);
                return;

        case VFS_STEP_RENAME_BE:
                vfs_fsm_finish_after_be(j, nested_result, vfs_fsm_commit_rename);
                return;

        case VFS_STEP_LINK_BE:
                vfs_fsm_finish_after_be(j, nested_result, vfs_fsm_commit_link);
                return;

        case VFS_STEP_READLINK:
                if (nested_result < 0) {
                        vfs_fsm_finish(j, nested_result);
                        return;
                }
                vfs_fsm_finish(
                        j,
                        vfs_fsm_store_readlink(j, j->path2, nested_result));
                return;

        default:
                vfs_fsm_finish(j, -LINUX_EIO);
                return;
        }
}

#define VFS_DIRENT64_HDR 19u

static u16 vfs_dirent64_reclen(u64 name_len)
{
        u16 reclen = (u16)(VFS_DIRENT64_HDR + name_len + 1);

        return (u16)((reclen + 7u) & ~7u);
}

/* Bytes packed, 0 = no room (stop), <0 errno. */
static i64 vfs_fsm_getdents_pack_one(vfs_fsm_job_t *j)
{
        linux_proc_resource_t *task;
        u64 name_len;
        u16 reclen;
        u64 next_index;
        u8 chunk[512];
        error_t e;

        task = vfs_task_user_for_pid(j->pid);
        if (!task) {
                return -LINUX_ESRCH;
        }

        name_len = strlen(j->dent.name);
        reclen = vfs_dirent64_reclen(name_len);
        if (j->total + reclen > j->count) {
                return 0;
        }
        if (reclen > sizeof(chunk)) {
                return -LINUX_EINVAL;
        }

        memset(chunk, 0, reclen);
        memcpy(chunk, &j->dent.d_ino, sizeof(j->dent.d_ino));
        next_index = j->dir_index + 1;
        memcpy(chunk + 8, &next_index, sizeof(next_index));
        memcpy(chunk + 16, &reclen, sizeof(reclen));
        chunk[18] = j->dent.d_type;
        memcpy(chunk + VFS_DIRENT64_HDR, j->dent.name, name_len + 1);

        e = linux_mm_store_to_user(
                task->vs, j->user_buf + j->total, chunk, reclen);
        if (e != REND_SUCCESS) {
                return j->total > 0 ? 0 : -LINUX_EFAULT;
        }
        return (i64)reclen;
}

static void vfs_fsm_getdents_commit_offset(vfs_fsm_job_t *j)
{
        vfs_open_handle_t *file = vfs_handle_get(j->handle);

        if (file) {
                file->offset = j->dir_index;
        }
}

static vfs_fsm_disp_t vfs_fsm_getdents_fill(vfs_fsm_job_t *j)
{
        const char *port = NULL;
        i64 prep;
        i64 packed;

        while (j->total < j->count) {
                j->path2[0] = '\0';
                prep = vfs_namespace_readdir_prepare(j->path,
                                                     j->dir_index,
                                                     &j->dent,
                                                     &port,
                                                     j->path2,
                                                     sizeof(j->path2));
                if (prep < 0) {
                        vfs_fsm_getdents_commit_offset(j);
                        vfs_fsm_finish(j, prep);
                        return VFS_FSM_DONE;
                }
                if (prep == 1) {
                        vfs_fsm_getdents_commit_offset(j);
                        vfs_fsm_finish(j, (i64)j->total);
                        return VFS_FSM_DONE;
                }
                if (prep == 2) {
                        vfs_fsm_job_set_port(j, port);
                        return vfs_fsm_park_or_eio(j,
                                                    VFS_BACKEND_OP_READDIR,
                                                    VFS_STEP_READDIR);
                }

                packed = vfs_fsm_getdents_pack_one(j);
                if (packed < 0) {
                        vfs_fsm_getdents_commit_offset(j);
                        vfs_fsm_finish(j, packed);
                        return VFS_FSM_DONE;
                }
                if (packed == 0) {
                        if (j->total == 0) {
                                vfs_fsm_finish(j, -LINUX_EINVAL);
                        } else {
                                vfs_fsm_getdents_commit_offset(j);
                                vfs_fsm_finish(j, (i64)j->total);
                        }
                        return VFS_FSM_DONE;
                }
                j->total += (u64)packed;
                j->dir_index++;
        }

        vfs_fsm_getdents_commit_offset(j);
        vfs_fsm_finish(j, (i64)j->total);
        return VFS_FSM_DONE;
}

vfs_fsm_disp_t vfs_fsm_start_getdents(vfs_fsm_job_t *j)
{
        vfs_open_handle_t *file;

        if (!j) {
                return VFS_FSM_DONE;
        }

        vfs_fsm_apply_cred(j);

        if (j->count == 0) {
                vfs_fsm_finish(j, 0);
                return VFS_FSM_DONE;
        }

        file = vfs_handle_get(j->handle);
        if (!file) {
                vfs_fsm_finish(j, -LINUX_EBADF);
                return VFS_FSM_DONE;
        }
        if (!file->ino.is_dir) {
                vfs_fsm_finish(j, -LINUX_ENOTDIR);
                return VFS_FSM_DONE;
        }

        strncpy(j->path, file->ino.path, sizeof(j->path) - 1);
        j->path[sizeof(j->path) - 1] = '\0';
        j->dir_index = file->offset;
        j->total = 0;
        return vfs_fsm_getdents_fill(j);
}

void vfs_fsm_resume_getdents(vfs_fsm_job_t *j,
                              i64 nested_result)
{
        i64 packed;

        if (!j) {
                return;
        }

        vfs_fsm_apply_cred(j);
        vfs_fsm_running = j;

        if (j->step != VFS_STEP_READDIR) {
                vfs_fsm_finish(j, -LINUX_EIO);
                return;
        }

        if (nested_result < 0) {
                vfs_fsm_getdents_commit_offset(j);
                vfs_fsm_finish(j, nested_result);
                return;
        }
        if (nested_result > 0) {
                /* EOF from backend */
                vfs_fsm_getdents_commit_offset(j);
                vfs_fsm_finish(j, (i64)j->total);
                return;
        }

        packed = vfs_fsm_getdents_pack_one(j);
        if (packed < 0) {
                vfs_fsm_getdents_commit_offset(j);
                vfs_fsm_finish(j, packed);
                return;
        }
        if (packed == 0) {
                if (j->total == 0) {
                        vfs_fsm_finish(j, -LINUX_EINVAL);
                } else {
                        vfs_fsm_getdents_commit_offset(j);
                        vfs_fsm_finish(j, (i64)j->total);
                }
                return;
        }
        j->total += (u64)packed;
        j->dir_index++;
        (void)vfs_fsm_getdents_fill(j);
}
