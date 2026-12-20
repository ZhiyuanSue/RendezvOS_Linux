/*
 * VFS FSM I/O + client entry — doc/linux_compat/protocols/VFS_FSM.md
 */

#include "vfs_fsm_internal.h"

#include "vfs_backend.h"
#include "vfs_backend_ipc.h"
#include "vfs_handle.h"
#include "vfs_mount.h"
#include "vfs_open.h"
#include "vfs_page_cache.h"
#include "vfs_perm.h"
#include "vfs_rpc.h"

#include <common/mm.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/linux_mm_radix.h>
#include <linux_compat/proc_registry.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>

#if PAGE_SIZE < 4096u
#define VFS_FSM_IO_CHUNK PAGE_SIZE
#else
#define VFS_FSM_IO_CHUNK 4096u
#endif

/*
 * S2 page-snapped read requests (IO_PERF_PLAN §2): each backend READ round
 * stays inside one page_slice page and extends to that page's end, so a
 * completed round is exactly what vfs_page_cache_fill_inode() can store —
 * only fully fetched pages may enter the cache (a partial page would hold
 * zeros for bytes never read). Linux semantics: any cold read pulls the
 * whole page. The issued length is independent of the user remaining count;
 * copy-out later clamps to remaining. WRITE keeps plain chunking.
 */
static u64 vfs_fsm_read_chunk_len(const vfs_open_handle_t *file)
{
        u64 off = file->offset;
        u64 avail;
        u64 len;

        if (off >= file->ino.size) {
                return 0;
        }
        avail = (u64)PAGE_SIZE - (off & (u64)(PAGE_SIZE - 1u));
        len = avail;
        if (len > VFS_FSM_IO_CHUNK) {
                len = VFS_FSM_IO_CHUNK;
        }
        if (len > file->ino.size - off) {
                len = file->ino.size - off;
        }
        return len;
}

static u64 vfs_fsm_rw_chunk_len(vfs_fsm_job_t *j, vfs_open_handle_t *file)
{
        if (j->kind == VFS_KIND_READ) {
                return vfs_fsm_read_chunk_len(file);
        }
        if (j->remaining > VFS_FSM_IO_CHUNK) {
                return VFS_FSM_IO_CHUNK;
        }
        return j->remaining;
}

/*
 * User buffer safety: a page-snapped round may return more bytes than the
 * caller still wants. Only min(n, remaining) is stored; extra bytes stay in
 * j->chunk for cache fill. Returns false on EFAULT.
 */
static bool vfs_fsm_store_read_user(linux_proc_resource_t *task,
                                    vfs_fsm_job_t *j, vfs_open_handle_t *file,
                                    i64 n)
{
        u64 store = (u64)n;

        if (store > j->remaining) {
                store = j->remaining;
        }
        if (store == 0) {
                return true;
        }
        if (linux_mm_store_to_user(task->vs, j->user_buf + j->total, j->chunk,
                                   (size_t)store)
            != REND_SUCCESS) {
                return false;
        }
        file->offset += store;
        j->total += store;
        j->remaining -= store;
        return true;
}

static error_t vfs_fsm_issue_rw_nested(vfs_fsm_job_t *j,
                                       vfs_open_handle_t *file)
{
        return vfs_fsm_issue_rw(j, &file->ino, file->offset);
}

vfs_fsm_disp_t vfs_fsm_start_rw(vfs_fsm_job_t *j)
{
        vfs_open_handle_t *file;
        linux_proc_resource_t *task;
        error_t e;
        struct allocator *alloc = percpu(kallocator);

        task = vfs_task_user_for_pid(j->pid);
        if (!task) {
                vfs_fsm_finish(j, -LINUX_ESRCH);
                return VFS_FSM_DONE;
        }

        file = vfs_handle_get(j->handle);
        if (!file) {
                vfs_fsm_finish(j, -LINUX_EBADF);
                return VFS_FSM_DONE;
        }

        if (file->ino.is_dir) {
                vfs_fsm_finish(j, -LINUX_EISDIR);
                return VFS_FSM_DONE;
        }

        if (j->kind == VFS_KIND_READ) {
                if ((file->open_flags & VFS_O_ACCMODE) == VFS_O_WRONLY) {
                        vfs_fsm_finish(j, -LINUX_EBADF);
                        return VFS_FSM_DONE;
                }
        } else {
                if ((file->open_flags & VFS_O_ACCMODE) == VFS_O_RDONLY) {
                        vfs_fsm_finish(j, -LINUX_EBADF);
                        return VFS_FSM_DONE;
                }
                if (file->open_flags & VFS_O_APPEND) {
                        file->offset = file->ino.size;
                }
        }

        if (!file->ino.backend_port) {
                vfs_fsm_finish(j, 0);
                return VFS_FSM_DONE;
        }

        if (!alloc || !alloc->m_alloc) {
                vfs_fsm_finish(j, -LINUX_ENOMEM);
                return VFS_FSM_DONE;
        }

        j->chunk = (u8 *)alloc->m_alloc(alloc, PAGE_SIZE);
        if (!j->chunk) {
                vfs_fsm_finish(j, -LINUX_ENOMEM);
                return VFS_FSM_DONE;
        }

        j->remaining = j->count;
        j->total = 0;
        if (j->remaining == 0) {
                vfs_fsm_finish(j, 0);
                return VFS_FSM_DONE;
        }

        j->chunk_len = vfs_fsm_rw_chunk_len(j, file);
        if (j->chunk_len == 0) {
                vfs_fsm_finish(j, (i64)j->total);
                return VFS_FSM_DONE;
        }

        if (j->kind == VFS_KIND_WRITE) {
                if (linux_mm_load_from_user(task->vs,
                                            j->user_buf,
                                            j->chunk,
                                            (size_t)j->chunk_len)
                    != REND_SUCCESS) {
                        vfs_fsm_finish(j, -LINUX_EFAULT);
                        return VFS_FSM_DONE;
                }
        } else {
                /*
                 * Hit-only page cache. Miss → nested backend I/O.
                 * Disk fill happens on the READ reply (S2), never as a
                 * sync fill here (would block VFS data in FAT→blk).
                 */
                i64 n = vfs_page_cache_try_read_inode(
                        &file->ino, file->offset, j->chunk, j->chunk_len);
                if (n >= 0) {
                        while (j->remaining > 0) {
                                if (n < 0) {
                                        n = vfs_page_cache_try_read_inode(
                                                &file->ino,
                                                file->offset,
                                                j->chunk,
                                                j->chunk_len);
                                }
                                if (n < 0) {
                                        break;
                                }
                                if (n == 0) {
                                        vfs_fsm_finish(j, (i64)j->total);
                                        return VFS_FSM_DONE;
                                }
                                if (!vfs_fsm_store_read_user(task, j, file,
                                                             n)) {
                                        vfs_fsm_finish(j,
                                                       j->total > 0 ?
                                                               (i64)j->total :
                                                               -LINUX_EFAULT);
                                        return VFS_FSM_DONE;
                                }
                                if (j->remaining == 0
                                    || (u64)n < j->chunk_len) {
                                        vfs_fsm_finish(j, (i64)j->total);
                                        return VFS_FSM_DONE;
                                }
                                j->chunk_len = vfs_fsm_rw_chunk_len(j, file);
                                if (j->chunk_len == 0) {
                                        vfs_fsm_finish(j, (i64)j->total);
                                        return VFS_FSM_DONE;
                                }
                                n = -1;
                        }
                }
        }

        vfs_fsm_running = j;
        e = vfs_fsm_issue_rw_nested(j, file);
        if (e == REND_SUCCESS || e == -E_REND_AGAIN) {
                return VFS_FSM_PARKED;
        }
        vfs_fsm_running = NULL;
        vfs_fsm_finish(j, j->total > 0 ? (i64)j->total : -LINUX_EIO);
        return VFS_FSM_DONE;
}

void vfs_fsm_resume_rw(vfs_fsm_job_t *j, i64 nested_result)
{
        vfs_open_handle_t *file;
        linux_proc_resource_t *task;
        error_t e;
        i64 n = nested_result;
        u64 advance = (u64)n;

        vfs_fsm_apply_cred(j);
        vfs_fsm_running = j;

        task = vfs_task_user_for_pid(j->pid);
        file = vfs_handle_get(j->handle);
        if (!task || !file) {
                vfs_fsm_finish(j, j->total > 0 ? (i64)j->total : -LINUX_EBADF);
                return;
        }

        if (n < 0) {
                vfs_fsm_finish(j, j->total > 0 ? (i64)j->total : n);
                return;
        }
        if (n == 0) {
                vfs_fsm_finish(j, (i64)j->total);
                return;
        }

        if (j->kind == VFS_KIND_READ) {
                /*
                 * S2: the request was page-snapped (extended to page end)
                 * so the completed round is cache-fillable; n can exceed
                 * what the user still wants. Fill uses the full n at the
                 * request offset; copy-out and the offset/total advance
                 * use only min(n, remaining).
                 */
                vfs_page_cache_fill_inode(&file->ino, file->offset, j->chunk,
                                          (u64)n);
                if (!vfs_fsm_store_read_user(task, j, file, n)) {
                        vfs_fsm_finish(j,
                                       j->total > 0 ? (i64)j->total :
                                                      -LINUX_EFAULT);
                        return;
                }
                advance = 0;
        } else if (j->kind == VFS_KIND_WRITE) {
                /* Disk-backed files may have been cached on exec/read. */
                vfs_page_cache_drop(file->ino.path);
        }

        file->offset += advance;
        j->total += advance;
        if (j->remaining >= advance) {
                j->remaining -= advance;
        } else {
                j->remaining = 0;
        }

        if (j->remaining == 0 || (u64)n < j->chunk_len) {
                vfs_fsm_finish(j, (i64)j->total);
                return;
        }

        j->chunk_len = vfs_fsm_rw_chunk_len(j, file);
        if (j->chunk_len == 0) {
                vfs_fsm_finish(j, (i64)j->total);
                return;
        }

        if (j->kind == VFS_KIND_WRITE) {
                if (linux_mm_load_from_user(task->vs,
                                            j->user_buf + j->total,
                                            j->chunk,
                                            (size_t)j->chunk_len)
                    != REND_SUCCESS) {
                        vfs_fsm_finish(j, (i64)j->total);
                        return;
                }
        }

        e = vfs_fsm_issue_rw_nested(j, file);
        if (e == REND_SUCCESS || e == -E_REND_AGAIN) {
                return;
        }
        vfs_fsm_finish(j, j->total > 0 ? (i64)j->total : -LINUX_EIO);
}

static bool vfs_fsm_is_path_opcode(u32 opcode)
{
        switch (opcode) {
        case KMSG_OP_VFS_OPEN:
        case KMSG_OP_VFS_MKDIRAT:
        case KMSG_OP_VFS_UNLINKAT:
        case KMSG_OP_VFS_NEWFSTATAT:
        case KMSG_OP_VFS_CHDIR:
        case KMSG_OP_VFS_VALIDATE_DIR:
        case KMSG_OP_VFS_FACCESSAT:
        case KMSG_OP_VFS_RENAMEAT:
        case KMSG_OP_VFS_LINKAT:
        case KMSG_OP_VFS_READLINKAT:
        case KMSG_OP_VFS_MOUNT:
                return true;
        default:
                return false;
        }
}

static void vfs_fsm_reply_oneshot(const char *reply, i64 result)
{
        (void)ipc_rpc_reply_to_caller(vfs_fsm_service_id,
                                      KMSG_OP_VFS_RESP,
                                      VFS_KMSG_FMT_RESP,
                                      reply,
                                      result);
}

static vfs_fsm_job_t *vfs_fsm_job_begin(const char *rp, const char *hint,
                                        pid_t pid)
{
        vfs_fsm_job_t *j = vfs_fsm_job_alloc();

        if (!j)
                return NULL;
        if (rp && rp[0])
                strncpy(j->reply, rp, sizeof(j->reply) - 1u);
        else if (hint && hint[0])
                strncpy(j->reply, hint, sizeof(j->reply) - 1u);
        j->reply[sizeof(j->reply) - 1u] = '\0';
        vfs_fsm_fill_cred(j, pid);
        vfs_fsm_jobs_add(j);
        j->state = VFS_ST_RUN;
        return j;
}

static bool vfs_fsm_pid_from_reply(const char *hint, const char *rp, pid_t *pid)
{
        if (hint && vfs_rpc_client_pid(hint, pid))
                return true;
        if (rp && vfs_rpc_client_pid(rp, pid))
                return true;
        /* Kernel/UT clients (vfs_cli_k_* / vfs_cli_ut_*): pid 0. */
        if ((hint && vfs_rpc_is_kern_client(hint))
            || (rp && vfs_rpc_is_kern_client(rp))) {
                if (pid)
                        *pid = 0;
                return true;
        }
        return false;
}

static void vfs_fsm_on_path(u32 opcode, const kmsg_t *km, const char *hint)
{
        error_t decode_err;
        u64 param1 = 0, param2 = 0;
        char *str = NULL, *str2 = NULL, *str3 = NULL, *rp = NULL;
        pid_t pid = 0;
        vfs_fsm_job_t *j;

        decode_err = -E_IN_PARAM;
        switch (opcode) {
        case KMSG_OP_VFS_OPEN:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_OPEN "t",
                                               &str,
                                               &param1,
                                               &param2,
                                               &rp);
                break;
        case KMSG_OP_VFS_MKDIRAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_MKDIRAT "t",
                                               &str,
                                               &param1,
                                               &rp);
                break;
        case KMSG_OP_VFS_UNLINKAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_UNLINKAT "t",
                                               &str,
                                               &param1,
                                               &rp);
                break;
        case KMSG_OP_VFS_NEWFSTATAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_NEWFSTATAT "t",
                                               &str,
                                               &param1,
                                               &param2,
                                               &rp);
                break;
        case KMSG_OP_VFS_CHDIR:
        case KMSG_OP_VFS_VALIDATE_DIR:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               (opcode == KMSG_OP_VFS_CHDIR) ?
                                                       VFS_KMSG_FMT_CHDIR "t" :
                                                       VFS_KMSG_FMT_VALIDATE_DIR
                                                       "t",
                                               &str,
                                               &rp);
                break;
        case KMSG_OP_VFS_FACCESSAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_FACCESSAT "t",
                                               &str,
                                               &param1,
                                               &param2,
                                               &rp);
                break;
        case KMSG_OP_VFS_RENAMEAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_RENAMEAT "t",
                                               &str,
                                               &str2,
                                               &param1,
                                               &rp);
                break;
        case KMSG_OP_VFS_LINKAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_LINKAT "t",
                                               &str,
                                               &str2,
                                               &param1,
                                               &rp);
                break;
        case KMSG_OP_VFS_READLINKAT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_READLINKAT "t",
                                               &str,
                                               &param1,
                                               &param2,
                                               &rp);
                break;
        case KMSG_OP_VFS_MOUNT:
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_MOUNT "t",
                                               &str,
                                               &str2,
                                               &str3,
                                               &param1,
                                               &rp);
                break;
        default:
                break;
        }

        if (decode_err != REND_SUCCESS) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                return;
        }
        if (opcode == KMSG_OP_VFS_MOUNT) {
                if (!str) {
                        str = "";
                }
        } else if (!str) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                return;
        }
        if ((opcode == KMSG_OP_VFS_RENAMEAT || opcode == KMSG_OP_VFS_LINKAT)
            && !str2) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                return;
        }
        if (opcode == KMSG_OP_VFS_MOUNT && (!str2 || !str3)) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                return;
        }
        if (!vfs_fsm_pid_from_reply(hint, rp, &pid)) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                return;
        }
        j = vfs_fsm_job_begin(rp, hint, pid);
        if (!j) {
                vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_ENOMEM);
                return;
        }
        if (opcode == KMSG_OP_VFS_MOUNT) {
                strncpy(j->source, str, sizeof(j->source) - 1);
                j->source[sizeof(j->source) - 1] = '\0';
                strncpy(j->path, str2, sizeof(j->path) - 1);
                j->path[sizeof(j->path) - 1] = '\0';
                strncpy(j->path2, str3, sizeof(j->path2) - 1);
                j->path2[sizeof(j->path2) - 1] = '\0';
        } else {
                strncpy(j->path, str, sizeof(j->path) - 1);
                j->path[sizeof(j->path) - 1] = '\0';
                if (str2) {
                        strncpy(j->path2, str2, sizeof(j->path2) - 1);
                        j->path2[sizeof(j->path2) - 1] = '\0';
                }
        }
        switch (opcode) {
        case KMSG_OP_VFS_OPEN:
                j->kind = VFS_KIND_OPEN;
                j->flags = (i32)param1;
                j->mode = (u32)param2;
                j->follow_symlink = true;
                break;
        case KMSG_OP_VFS_MKDIRAT:
                j->kind = VFS_KIND_MKDIR;
                j->mode = (u32)param1;
                break;
        case KMSG_OP_VFS_UNLINKAT:
                j->kind = VFS_KIND_UNLINK;
                j->flags = (i32)param1;
                break;
        case KMSG_OP_VFS_NEWFSTATAT:
                j->kind = VFS_KIND_STAT;
                j->user_buf = param1;
                j->at_flags = (u32)param2;
                j->follow_symlink = !(param2 & 0x100);
                break;
        case KMSG_OP_VFS_CHDIR:
                j->kind = VFS_KIND_CHDIR;
                j->follow_symlink = true;
                break;
        case KMSG_OP_VFS_VALIDATE_DIR:
                j->kind = VFS_KIND_STAT;
                j->follow_symlink = true;
                j->flags = 1;
                break;
        case KMSG_OP_VFS_FACCESSAT:
                j->kind = VFS_KIND_FACCESSAT;
                j->mode = (u32)param1;
                j->at_flags = (u32)param2;
                j->follow_symlink = !(param2 & 0x100);
                break;
        case KMSG_OP_VFS_RENAMEAT:
                j->kind = VFS_KIND_RENAME;
                j->flags = (i32)param1;
                break;
        case KMSG_OP_VFS_LINKAT:
                j->kind = VFS_KIND_LINK;
                j->flags = (i32)param1;
                break;
        case KMSG_OP_VFS_READLINKAT:
                j->kind = VFS_KIND_READLINK;
                j->user_buf = param1;
                j->count = param2;
                j->follow_symlink = false;
                break;
        case KMSG_OP_VFS_MOUNT:
                j->kind = VFS_KIND_MOUNT;
                j->count = param1;
                break;
        default:
                vfs_fsm_finish(j, -LINUX_ENOSYS);
                return;
        }
        (void)vfs_fsm_start_path(j);
}

void vfs_fsm_on_client_msg(const kmsg_t *km)
{
        const char *hint;
        char *rp = NULL;
        error_t decode_err;
        u64 param1 = 0, param2 = 0, param3 = 0;
        pid_t pid = 0;
        vfs_fsm_job_t *j;
        u32 opcode;

        if (!km)
                return;
        opcode = km->hdr.opcode;
        hint = ipc_serial_payload_reply_port(km->payload, km->hdr.payload_len);

        if (vfs_fsm_is_path_opcode(opcode)) {
                vfs_fsm_on_path(opcode, km, hint);
                return;
        }

        if (opcode == KMSG_OP_VFS_GETDENTS64) {
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               VFS_KMSG_FMT_GETDENTS64 "t",
                                               &param1,
                                               &param2,
                                               &param3,
                                               &rp);
                if (decode_err != REND_SUCCESS
                    || !vfs_fsm_pid_from_reply(hint, rp, &pid)) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                        return;
                }
                j = vfs_fsm_job_begin(rp, hint, pid);
                if (!j) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_ENOMEM);
                        return;
                }
                j->kind = VFS_KIND_GETDENTS;
                j->handle = (u32)param1;
                j->user_buf = param2;
                j->count = param3;
                (void)vfs_fsm_start_getdents(j);
                return;
        }

        if (opcode == KMSG_OP_VFS_READ || opcode == KMSG_OP_VFS_WRITE) {
                decode_err = ipc_serial_decode(km->payload,
                                               km->hdr.payload_len,
                                               (opcode == KMSG_OP_VFS_READ) ?
                                                       VFS_KMSG_FMT_READ "t" :
                                                       VFS_KMSG_FMT_WRITE "t",
                                               &param1,
                                               &param2,
                                               &param3,
                                               &rp);
                if (decode_err != REND_SUCCESS
                    || !vfs_fsm_pid_from_reply(hint, rp, &pid)) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                        return;
                }
                j = vfs_fsm_job_begin(rp, hint, pid);
                if (!j) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_ENOMEM);
                        return;
                }
                j->kind = (opcode == KMSG_OP_VFS_READ) ? VFS_KIND_READ :
                                                         VFS_KIND_WRITE;
                j->handle = (u32)param1;
                j->user_buf = param2;
                j->count = param3;
                (void)vfs_fsm_start_rw(j);
                return;
        }

        /* Local one-shot */
        {
                char *str = NULL, *str2 = NULL;
                u32 uid = 0, gid = 0;
                i64 result = -LINUX_ENOSYS;

                decode_err = -E_IN_PARAM;
                switch (opcode) {
                case KMSG_OP_VFS_CLOSE:
                case KMSG_OP_VFS_HANDLE_RETAIN:
                        decode_err = ipc_serial_decode(
                                km->payload,
                                km->hdr.payload_len,
                                (opcode == KMSG_OP_VFS_CLOSE) ?
                                        VFS_KMSG_FMT_CLOSE "t" :
                                        VFS_KMSG_FMT_HANDLE_RETAIN "t",
                                &param1,
                                &rp);
                        break;
                case KMSG_OP_VFS_FSTAT:
                        decode_err = ipc_serial_decode(km->payload,
                                                       km->hdr.payload_len,
                                                       VFS_KMSG_FMT_FSTAT "t",
                                                       &param1,
                                                       &param2,
                                                       &rp);
                        break;
                case KMSG_OP_VFS_LSEEK:
                        decode_err = ipc_serial_decode(km->payload,
                                                       km->hdr.payload_len,
                                                       VFS_KMSG_FMT_LSEEK "t",
                                                       &param1,
                                                       &param2,
                                                       &param3,
                                                       &rp);
                        break;
                case KMSG_OP_VFS_UMOUNT:
                        decode_err = ipc_serial_decode(km->payload,
                                                       km->hdr.payload_len,
                                                       VFS_KMSG_FMT_UMOUNT "t",
                                                       &str,
                                                       &param1,
                                                       &rp);
                        break;
                case KMSG_OP_VFS_BACKEND_REGISTER: {
                        Thread_Base *data_thr = NULL;
                        u32 caps32 = 0;
                        u32 flags32 = 0;

                        decode_err = ipc_serial_decode(
                                km->payload,
                                km->hdr.payload_len,
                                VFS_KMSG_FMT_BACKEND_REGISTER "t",
                                &str,
                                &str2,
                                &caps32,
                                &flags32,
                                &data_thr,
                                &rp);
                        if (decode_err == REND_SUCCESS) {
                                result = vfs_backend_register(
                                        str, str2, caps32, flags32, data_thr);
                                vfs_fsm_reply_oneshot(rp ? rp : hint, result);
                                return;
                        }
                        break;
                }
                case KMSG_OP_VFS_DUP3:
                case KMSG_OP_VFS_PIPE2:
                case KMSG_OP_VFS_GETCWD:
                        rp = (char *)hint;
                        result = -LINUX_ENOSYS;
                        vfs_fsm_reply_oneshot(rp ? rp : hint, result);
                        return;
                default:
                        decode_err = ipc_serial_decode(
                                km->payload, km->hdr.payload_len, "t", &rp);
                        result = (decode_err == REND_SUCCESS) ? -LINUX_ENOSYS :
                                                                -LINUX_EINVAL;
                        vfs_fsm_reply_oneshot(rp ? rp : hint, result);
                        return;
                }
                if (decode_err != REND_SUCCESS) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                        return;
                }
                if (!vfs_fsm_pid_from_reply(hint, rp, &pid)) {
                        vfs_fsm_reply_oneshot(rp ? rp : hint, -LINUX_EINVAL);
                        return;
                }
                if (vfs_perm_task_cred(pid, &uid, &gid))
                        vfs_perm_set_request(uid, gid);
                else
                        vfs_perm_set_request(0, 0);
                switch (opcode) {
                case KMSG_OP_VFS_CLOSE:
                        result = vfs_handle_close((u32)param1);
                        break;
                case KMSG_OP_VFS_HANDLE_RETAIN:
                        result = vfs_handle_retain((u32)param1);
                        break;
                case KMSG_OP_VFS_FSTAT:
                        result = vfs_fstat_handle(pid, (u32)param1, param2);
                        break;
                case KMSG_OP_VFS_LSEEK:
                        result = vfs_lseek_handle(
                                (u32)param1, (i64)param2, (i32)param3);
                        break;
                case KMSG_OP_VFS_UMOUNT:
                        result = vfs_mount_unregister(str, param1);
                        break;
                default:
                        result = -LINUX_ENOSYS;
                        break;
                }
                vfs_fsm_reply_oneshot(rp ? rp : hint, result);
        }
}
