#include "vfs_backend.h"

#include "fat32_rofs.h"
#include "vfs_backend_ipc.h"
#include "vfs.h"

#include <common/atomic.h>
#include <common/refcount.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/blkdev_fsm.h>
#include <linux_compat/fs/fat32_fsm.h>
#include <linux_compat/initcall.h>
#include <linux_compat/ipc/fsm_hang_timeout.h>
#include <linux_compat/ipc/fsm_server.h>
#include <linux_compat/ipc/fsm_trace.h>
#include <linux_compat/ipc/rpc.h>
#include <linux_compat/virtio/virtio_blk.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/initcall.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/task/thread_loader.h>

/*
 * FAT32 FSM — doc/linux_compat/protocols/FAT32_FSM.md
 * Control forwards listen → data; wait on blk via nest resp inbox.
 * Parser is resumable fat32_step_t; miss fills one cluster then resume.
 * Writes dirty the window / FAT cache, nest BLK_MSG_WRITE, then resume.
 */

extern struct Port_Table *global_port_table;

typedef struct vfs_fat32_inst {
        u32 idx;
        char fat_listen[PORT_NAME_LEN_MAX];
        char blk_listen[PORT_NAME_LEN_MAX];
        u32 service_id;
        Thread_Base *control_ptr;
        Thread_Base *data_ptr;
        bool server_done;
        volatile u64 start_lock;
        volatile u64 stop_gate;
        volatile bool stop_pending;
        fat32_rofs_t *fs;
        volatile bool boot_ready_flag;
        volatile bool boot_io_done_flag;
        vfs_inode_t blk_ino;
        ipc_fsm_server_t fsm;
        Thread_Base *blk_data_thr;
        u32 blk_service_id;
        struct vfs_fat32_job *jobs;
        struct vfs_fat32_job *send_owner;
        struct vfs_fat32_job *io_job;
        volatile bool data_exited;
        volatile bool control_exited;
} vfs_fat32_inst_t;

static vfs_fat32_inst_t g_fat[VFS_DISK_MAX];


bool vfs_fat32_boot_ready_dev(u32 dev)
{
        if (dev >= VFS_DISK_MAX)
                return false;
        return g_fat[dev].boot_ready_flag;
}

bool vfs_fat32_boot_ready(void)
{
        return vfs_fat32_boot_ready_dev(0);
}

bool vfs_fat32_boot_io_done_dev(u32 dev)
{
        if (dev >= VFS_DISK_MAX)
                return false;
        /*
         * Blk must not own virtio until this disk's FAT boot I/O finishes.
         * An unmounted disk keeps blk waiting; that data thread only schedules.
         */
        if (!g_fat[dev].server_done)
                return false;
        return g_fat[dev].boot_io_done_flag;
}

bool vfs_fat32_boot_io_done(void)
{
        return vfs_fat32_boot_io_done_dev(0);
}

/* Boot-only: blk leaf must not own virtio yet. */
static i64 vfs_fat32_boot_blk_read(u64 offset, void *buf, u64 len, void *ctx)
{
        vfs_fat32_inst_t *f = ctx;
        struct allocator *alloc = percpu(kallocator);
        u8 *sec;
        u64 done = 0;
        u64 size;

        if (!f || !buf || !virtio_blk_present_dev(f->idx))
                return -LINUX_ENODEV;
        size = virtio_blk_capacity_sectors_dev(f->idx)
               * VIRTIO_BLK_SECTOR_SIZE;
        if (offset >= size)
                return 0;
        if (len > size - offset)
                len = size - offset;
        if (!alloc || !alloc->m_alloc || !alloc->m_free)
                return -LINUX_ENOMEM;

        sec = alloc->m_alloc(alloc, VIRTIO_BLK_SECTOR_SIZE);
        if (!sec)
                return -LINUX_ENOMEM;

        while (done < len) {
                u64 off = offset + done;
                u64 sector = off / VIRTIO_BLK_SECTOR_SIZE;
                u64 in_sec = off % VIRTIO_BLK_SECTOR_SIZE;
                u64 chunk = VIRTIO_BLK_SECTOR_SIZE - in_sec;
                error_t err;

                if (chunk > len - done)
                        chunk = len - done;

                if (in_sec == 0 && chunk == VIRTIO_BLK_SECTOR_SIZE) {
                        err = virtio_blk_read_sectors_dev(
                                f->idx, sector, (u8 *)buf + done, 1);
                        if (err != REND_SUCCESS) {
                                alloc->m_free(alloc, sec);
                                return -LINUX_EIO;
                        }
                } else {
                        err = virtio_blk_read_sectors_dev(
                                f->idx, sector, sec, 1);
                        if (err != REND_SUCCESS) {
                                alloc->m_free(alloc, sec);
                                return -LINUX_EIO;
                        }
                        memcpy((u8 *)buf + done, sec + in_sec, (size_t)chunk);
                }
                done += chunk;
        }

        alloc->m_free(alloc, sec);
        return (i64)done;
}

enum vfs_fat32_op {
        VFS_FAT32_OP_LOOKUP = 1,
        VFS_FAT32_OP_READ,
        VFS_FAT32_OP_READDIR,
        VFS_FAT32_OP_WRITE,
        VFS_FAT32_OP_TRUNC,
        VFS_FAT32_OP_FLUSH,
        VFS_FAT32_OP_CREATE,
        VFS_FAT32_OP_MKDIR,
        VFS_FAT32_OP_UNLINK,
};

enum vfs_fat32_io {
        VFS_FAT32_IO_NONE = 0,
        VFS_FAT32_IO_READ,
        VFS_FAT32_IO_WIN,
        VFS_FAT32_IO_FAT,
};

typedef struct vfs_fat32_job {
        struct vfs_fat32_job *next;
        vfs_fat32_inst_t *inst;
        fat_fsm_state_t state;
        char reply[PORT_NAME_LEN_MAX];

        enum vfs_fat32_op op;
        char path[VFS_PATH_MAX];
        vfs_inode_t *ino_out;
        vfs_inode_t *ino;
        u64 offset;
        u64 len;
        void *buf;
        u64 dir_index;
        vfs_dirent_t *dirent_out;

        u8 *scratch;
        u32 bpc;
        u64 clus_off;
        u64 clus_len;
        u64 miss_off;
        bool miss;
        bool dirty;
        bool step_done;
        i64 step_ret;
        fat32_rofs_stat_t st_done;
        u64 blk_off;
        u64 blk_len;
        enum vfs_fat32_io io;
        u32 fat_copy;
        u64 fat_pos;
        u64 size_arg;
        u32 mode;
        const void *wbuf;
        fat32_step_t walk;
        ipc_rpc_nest_tx_t nest;
        fsm_hang_timeout_t hang;
} vfs_fat32_job_t;

static vfs_fat32_job_t *vfs_fat32_job_alloc(void)
{
        struct allocator *a = percpu(kallocator);
        vfs_fat32_job_t *j;

        if (!a || !a->m_alloc)
                return NULL;
        j = a->m_alloc(a, sizeof(*j));
        if (!j)
                return NULL;
        memset(j, 0, sizeof(*j));
        return j;
}

static void vfs_fat32_arm_wait_hang(vfs_fat32_job_t *j, const char *tag)
{
        Thread_Base *data = j && j->inst ? j->inst->fsm.data_thr : NULL;

        if (!j)
                return;
        if (!data)
                data = get_cpu_current_thread();
        (void)fsm_hang_timeout_arm(&j->hang, data, tag, 0);
}

static void vfs_fat32_job_free(vfs_fat32_job_t *j)
{
        struct allocator *a = percpu(kallocator);

        if (!j)
                return;
        fsm_hang_timeout_cancel(&j->hang);
        ipc_rpc_nest_tx_clear(&j->nest);
        if (j->scratch && a && a->m_free)
                a->m_free(a, j->scratch);
        if (a && a->m_free)
                a->m_free(a, j);
}

static void vfs_fat32_jobs_add(vfs_fat32_job_t *j)
{
        vfs_fat32_inst_t *f = j->inst;

        j->next = f->jobs;
        f->jobs = j;
}

static void vfs_fat32_jobs_del(vfs_fat32_job_t *j)
{
        vfs_fat32_job_t **pp = &j->inst->jobs;

        while (*pp) {
                if (*pp == j) {
                        *pp = j->next;
                        j->next = NULL;
                        return;
                }
                pp = &(*pp)->next;
        }
}

static vfs_fat32_job_t *vfs_fat32_job_by_cookie(vfs_fat32_inst_t *f, u64 cookie)
{
        vfs_fat32_job_t *j;

        for (j = f->jobs; j; j = j->next) {
                if (j->nest.cookie == cookie)
                        return j;
        }
        return NULL;
}

static void vfs_fat32_reply(vfs_fat32_inst_t *f, const char *rp, i64 result)
{
        /* Internal jobs (stop-flush) carry no reply port; nothing to do. */
        if (!rp || !rp[0])
                return;
        if (!ipc_rpc_reply_to_caller(f->service_id,
                                     IPC_RPC_RESP_OPCODE_DEFAULT,
                                     IPC_RPC_RESP_FMT_DEFAULT,
                                     rp,
                                     result)) {
                pr_error("[VFS/fat32] reply failed result=%lld\n",
                         (long long)result);
        }
}

static void vfs_fat32_complete(vfs_fat32_job_t *j, i64 result)
{
        vfs_fat32_inst_t *f;
        char reply[PORT_NAME_LEN_MAX];

        if (!j)
                return;
        f = j->inst;
        strncpy(reply, j->reply, sizeof(reply) - 1u);
        reply[sizeof(reply) - 1u] = '\0';
        if (f && f->send_owner == j)
                f->send_owner = NULL;
        vfs_fat32_jobs_del(j);
        vfs_fat32_job_free(j);
        if (f)
                vfs_fat32_reply(f, reply, result);
}

static i64 vfs_fat32_window_read(u64 offset, void *buf, u64 len, void *ctx)
{
        vfs_fat32_inst_t *f = ctx;
        vfs_fat32_job_t *j = f ? f->io_job : NULL;

        if (!j || !buf || !j->scratch || j->bpc == 0)
                return -LINUX_EINVAL;
        if (len != 0 && offset + len < offset)
                return -LINUX_EINVAL;
        if (j->clus_len != 0 && offset >= j->clus_off
            && offset + len <= j->clus_off + j->clus_len) {
                memcpy(buf, j->scratch + (offset - j->clus_off), (size_t)len);
                return (i64)len;
        }
        j->miss = true;
        j->miss_off = offset;
        return -LINUX_EAGAIN;
}

static i64 vfs_fat32_window_write(u64 offset, const void *buf, u64 len,
                                  void *ctx)
{
        vfs_fat32_inst_t *f = ctx;
        vfs_fat32_job_t *j = f ? f->io_job : NULL;
        u32 bpc;

        if (!j || !buf || !j->scratch)
                return -LINUX_EINVAL;
        bpc = j->bpc ? j->bpc : fat32_rofs_bpc(f->fs);
        if (len != 0 && offset + len < offset)
                return -LINUX_EINVAL;
        if (j->clus_len != 0 && offset >= j->clus_off
            && offset + len <= j->clus_off + j->clus_len) {
                memcpy(j->scratch + (offset - j->clus_off), buf, (size_t)len);
                j->dirty = true;
                return (i64)len;
        }
        /*
         * Full aligned cluster write can take the window without a disk
         * read. A dirty window for another cluster must be flushed first.
         */
        if (j->dirty
            && !(j->clus_len != 0 && offset >= j->clus_off
                 && offset < j->clus_off + j->clus_len))
                return -LINUX_EAGAIN;
        if (bpc != 0 && len == bpc && (offset % bpc) == 0) {
                memcpy(j->scratch, buf, (size_t)len);
                j->clus_off = offset;
                j->clus_len = bpc;
                j->dirty = true;
                return (i64)len;
        }
        j->miss = true;
        j->miss_off = offset;
        return -LINUX_EAGAIN;
}

static void vfs_fat32_ino_fields(vfs_fat32_inst_t *f, const vfs_inode_t *ino,
                                 fat32_rofs_stat_t *st, u32 *parent, char *nm,
                                 u64 nm_cap)
{
        st->first_cluster = FAT32_INO_CLUS(ino->storage);
        st->size = (u32)ino->size;
        st->is_dir = ino->is_dir;
        st->mode = ino->mode;
        *parent = FAT32_INO_PARENT(ino->storage);
        if (*parent < 2)
                *parent = fat32_rofs_root_clus(f->fs);
        if (!vfs_path_basename(ino->path, nm, nm_cap))
                nm[0] = '\0';
}

static i64 vfs_fat32_fill_inode(vfs_fat32_job_t *j, const fat32_rofs_stat_t *st)
{
        u32 parent;

        if (!j->ino_out || !st)
                return -LINUX_EINVAL;
        parent = fat32_step_parent_clus(&j->walk);
        if (vfs_path_is_root(j->path))
                parent = 0;
        memset(j->ino_out, 0, sizeof(*j->ino_out));
        vfs_inode_fill_path(j->ino_out, j->path);
        j->ino_out->backend_port = j->inst->fat_listen;
        j->ino_out->backend_caps =
                vfs_backend_caps_for_port(j->inst->fat_listen);
        j->ino_out->storage = FAT32_INO_PACK(st->first_cluster, parent);
        j->ino_out->mode = st->mode;
        j->ino_out->size = st->size;
        j->ino_out->nlink = 1;
        j->ino_out->is_dir = st->is_dir;
        j->ino_out->writable = !st->is_dir;
        return 0;
}

static bool vfs_fat32_ensure_scratch(vfs_fat32_job_t *j)
{
        struct allocator *a = percpu(kallocator);
        u32 bpc;

        if (j->scratch)
                return true;
        bpc = fat32_rofs_bpc(j->inst->fs);
        if (!a || !a->m_alloc || bpc == 0)
                return false;
        j->scratch = a->m_alloc(a, bpc);
        if (!j->scratch)
                return false;
        j->bpc = bpc;
        return true;
}

static void vfs_fat32_prepare_miss_slot(vfs_fat32_job_t *j)
{
        u32 bpc = j->bpc ? j->bpc : fat32_rofs_bpc(j->inst->fs);

        if (bpc == 0)
                bpc = 512;
        j->bpc = bpc;
        j->blk_off = j->miss_off - (j->miss_off % bpc);
        j->blk_len = bpc;
        j->clus_len = 0;
}

static void vfs_fat32_commit_filled_slot(vfs_fat32_job_t *j)
{
        j->clus_off = j->blk_off;
        j->clus_len = j->blk_len;
        j->miss = false;
}

static void vfs_fat32_progress(vfs_fat32_job_t *j, i64 nested_result);
static bool vfs_fat32_retry_sends(vfs_fat32_inst_t *f);

static error_t vfs_fat32_issue_blk(vfs_fat32_job_t *j)
{
        error_t e;
        void *slot_buf = j->scratch;
        u32 opc = (j->io == VFS_FAT32_IO_READ) ? BLK_MSG_READ : BLK_MSG_WRITE;

        if (j->inst->send_owner && j->inst->send_owner != j)
                return -E_REND_AGAIN;

        if (!j->inst->blk_data_thr || !j->inst->blk_service_id)
                return -E_RENDEZVOS;
        e = ipc_rpc_nest_tx_start_thr(&j->nest,
                                      j->inst->blk_data_thr,
                                      j->inst->blk_service_id,
                                      opc,
                                      "pqqp",
                                      &j->inst->blk_ino,
                                      j->blk_off,
                                      j->blk_len,
                                      slot_buf);
        if (e == REND_SUCCESS) {
                j->inst->send_owner = NULL;
                j->state = FAT_ST_WAIT_BLK;
                vfs_fat32_arm_wait_hang(j, "fat WAIT_BLK");
                fsm_tr("fat nest→blk cookie=%llu off=%llu len=%llu op=%d\n",
                       (unsigned long long)j->nest.cookie,
                       (unsigned long long)j->blk_off,
                       (unsigned long long)j->blk_len,
                       (int)j->op);
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN) {
                j->inst->send_owner = j;
                j->state = FAT_ST_WAIT_BLK_SEND;
                vfs_fat32_arm_wait_hang(j, "fat WAIT_BLK_SEND");
                fsm_tr("fat nest→blk AGAIN cookie=%llu\n",
                       (unsigned long long)j->nest.cookie);
                return -E_REND_AGAIN;
        }
        fsm_tr("fat nest→blk fail e=%d\n", (int)e);
        return e;
}

static void vfs_fat32_progress(vfs_fat32_job_t *j, i64 nested_result)
{
        fat32_rofs_stat_t st;
        i64 r;
        error_t e;

        if (!j->inst->fs) {
                vfs_fat32_complete(j, -LINUX_ENODEV);
                return;
        }

        if (j->state == FAT_ST_WAIT_BLK || j->state == FAT_ST_WAIT_BLK_SEND) {
                fsm_hang_timeout_cancel(&j->hang);
                fsm_tr("fat BLK_DONE res=%lld want=%llu st=%d op=%d\n",
                       (long long)nested_result,
                       (unsigned long long)j->blk_len,
                       (int)j->state,
                       (int)j->op);
                if (nested_result < 0 || (u64)nested_result != j->blk_len) {
                        vfs_fat32_complete(j,
                                           nested_result < 0 ? nested_result :
                                                               -LINUX_EIO);
                        return;
                }
                if (j->io == VFS_FAT32_IO_READ)
                        vfs_fat32_commit_filled_slot(j);
                else if (j->io == VFS_FAT32_IO_WIN)
                        j->dirty = false;
                else if (j->io == VFS_FAT32_IO_FAT) {
                        u64 chunk = j->blk_len;

                        j->fat_pos += chunk;
                        if (j->fat_pos >= fat32_rofs_fat_bytes(j->inst->fs)) {
                                j->fat_pos = 0;
                                j->fat_copy++;
                        }
                }
                j->io = VFS_FAT32_IO_NONE;
                ipc_rpc_nest_tx_clear(&j->nest);
        }

        if (!vfs_fat32_ensure_scratch(j)) {
                vfs_fat32_complete(j, -LINUX_ENOMEM);
                return;
        }

        j->state = FAT_ST_OP_PROG;
        fat32_rofs_set_read(j->inst->fs, vfs_fat32_window_read, j->inst);
        fat32_rofs_set_write(j->inst->fs, vfs_fat32_window_write, j->inst);

        if (!j->step_done && j->op != VFS_FAT32_OP_FLUSH) {
                j->miss = false;
                j->inst->io_job = j;
                r = fat32_step_run(&j->walk, &st);
                j->inst->io_job = NULL;

                /*
                 * Success must be recorded before a dirty-window WRITE.
                 * Otherwise BLK_DONE re-enters the completed parser and
                 * CREATE/WRITE livelock on nest flush.
                 */
                if (r < 0 && r != -LINUX_EAGAIN) {
                        vfs_fat32_complete(j, r);
                        return;
                }
                if (r >= 0) {
                        j->step_done = true;
                        j->step_ret = r;
                        j->st_done = st;
                        if (j->ino
                            && (j->op == VFS_FAT32_OP_WRITE
                                || j->op == VFS_FAT32_OP_TRUNC)) {
                                j->ino->size = j->walk.st.size;
                                j->ino->storage = FAT32_INO_PACK(
                                        j->walk.st.first_cluster,
                                        FAT32_INO_PARENT(j->ino->storage));
                        }
                }
        } else if (j->op == VFS_FAT32_OP_FLUSH) {
                j->step_done = true;
                j->step_ret = 0;
        }

        if (j->dirty) {
                j->io = VFS_FAT32_IO_WIN;
                j->blk_off = j->clus_off;
                j->blk_len = j->clus_len;
                e = vfs_fat32_issue_blk(j);
                if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                        return;
                vfs_fat32_complete(j, -LINUX_EIO);
                return;
        }
        if (!j->step_done) {
                if (j->miss) {
                        j->io = VFS_FAT32_IO_READ;
                        vfs_fat32_prepare_miss_slot(j);
                        e = vfs_fat32_issue_blk(j);
                        if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                                return;
                        vfs_fat32_complete(j, -LINUX_EIO);
                        return;
                }
                vfs_fat32_complete(j, -LINUX_EIO);
                return;
        }

        if (fat32_rofs_fat_dirty(j->inst->fs)
            && (j->op == VFS_FAT32_OP_WRITE || j->op == VFS_FAT32_OP_TRUNC
                || j->op == VFS_FAT32_OP_FLUSH || j->op == VFS_FAT32_OP_CREATE
                || j->op == VFS_FAT32_OP_MKDIR
                || j->op == VFS_FAT32_OP_UNLINK)) {
                u64 fat_bytes = fat32_rofs_fat_bytes(j->inst->fs);
                u32 fats = fat32_rofs_fats(j->inst->fs);
                u64 chunk;
                const u8 *cache =
                        (const u8 *)fat32_rofs_fat_cache(j->inst->fs);

                if (j->fat_copy >= fats) {
                        fat32_rofs_fat_mark_clean(j->inst->fs);
                } else if (cache && fat_bytes) {
                        chunk = j->bpc;
                        if (chunk > fat_bytes - j->fat_pos)
                                chunk = fat_bytes - j->fat_pos;
                        memcpy(j->scratch, cache + j->fat_pos, (size_t)chunk);
                        j->io = VFS_FAT32_IO_FAT;
                        j->blk_off = fat32_rofs_fat_off(j->inst->fs)
                                     + (u64)j->fat_copy * fat_bytes
                                     + j->fat_pos;
                        j->blk_len = chunk;
                        e = vfs_fat32_issue_blk(j);
                        if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                                return;
                        vfs_fat32_complete(j, -LINUX_EIO);
                        return;
                }
        }

        j->state = FAT_ST_REPLY;
        if (j->op == VFS_FAT32_OP_LOOKUP) {
                vfs_fat32_complete(j, vfs_fat32_fill_inode(j, &j->st_done));
                return;
        }
        vfs_fat32_complete(j, j->step_ret);
}

static void vfs_fat32_start_job(vfs_fat32_job_t *j)
{
        vfs_fat32_jobs_add(j);
        j->state = FAT_ST_OP_PROG;
        vfs_fat32_progress(j, 0);
}

static bool vfs_fat32_retry_sends(vfs_fat32_inst_t *f)
{
        vfs_fat32_job_t *j;
        error_t e;

        if (!f)
                return false;
        j = f->send_owner;
        if (!j || j->state != FAT_ST_WAIT_BLK_SEND)
                return false;
        e = ipc_rpc_nest_tx_retry_send(&j->nest);
        if (e == REND_SUCCESS) {
                f->send_owner = NULL;
                j->state = FAT_ST_WAIT_BLK;
                vfs_fat32_arm_wait_hang(j, "fat WAIT_BLK");
                return true;
        }
        return false;
}

static void fat_dispatch(ipc_fsm_server_t *srv, void *ctx, Message_t *msg,
                         const kmsg_t *km)
{
        char *rp = NULL;
        const char *path = NULL;
        vfs_inode_t *ino_out = NULL;
        vfs_inode_t *ino = NULL;
        vfs_dirent_t *dirent_out = NULL;
        void *buf = NULL;
        u64 offset = 0, len = 0, dir_index = 0;
        vfs_fat32_inst_t *f = ctx;
        vfs_fat32_job_t *j;
        fat32_rofs_stat_t st;
        error_t err;
        u64 cookie = 0;
        i64 nest_res = 0;

        (void)srv;
        (void)msg;

        if (!f)
                return;

        (void)vfs_fat32_retry_sends(f);

        if (!km)
                return;

        if (fsm_hang_timeout_is_timer_opcode(km->hdr.opcode)) {
                for (j = f->jobs; j; j = j->next) {
                        if (fsm_hang_timeout_handle_kmsg(&j->hang, km))
                                return;
                }
                return;
        }

        if (ipc_rpc_nest_resp_decode(km, &cookie, &nest_res)) {
                j = vfs_fat32_job_by_cookie(f, cookie);
                if (!j)
                        return;
                if (j->state != FAT_ST_WAIT_BLK
                    && j->state != FAT_ST_WAIT_BLK_SEND)
                        return;
                vfs_fat32_progress(j, nest_res);
                (void)vfs_fat32_retry_sends(f);
                return;
        }

        switch (km->hdr.opcode) {
        case FAT_MSG_LOOKUP:
                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "spt",
                                        &path,
                                        &ino_out,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_READ:
                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "pqqpt",
                                        &ino,
                                        &offset,
                                        &len,
                                        &buf,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_READDIR:
                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "sqpt",
                                        &path,
                                        &dir_index,
                                        &dirent_out,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_WRITE:
                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "pqqpt",
                                        &ino,
                                        &offset,
                                        &len,
                                        &buf,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_TRUNC: {
                u64 sz = 0;

                err = ipc_serial_decode(
                        km->payload, km->hdr.payload_len, "pqt", &ino, &sz, &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                offset = sz;
                break;
        }
        case FAT_MSG_FLUSH: {
                void *igno = NULL;

                err = ipc_serial_decode(
                        km->payload, km->hdr.payload_len, "pt", &igno, &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                ino = igno;
                break;
        }
        case FAT_MSG_CREATE:
        case FAT_MSG_MKDIR: {
                u64 mode64 = 0;

                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "sut",
                                        &path,
                                        &mode64,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                dir_index = mode64;
                break;
        }
        case FAT_MSG_UNLINK:
                err = ipc_serial_decode(
                        km->payload, km->hdr.payload_len, "st", &path, &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        default: {
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (trp && trp[0])
                        vfs_fat32_reply(f, trp, -LINUX_ENOSYS);
                return;
        }
        }

        if (!f->fs) {
                if (rp)
                        vfs_fat32_reply(f, rp, -LINUX_ENODEV);
                return;
        }

        j = vfs_fat32_job_alloc();
        if (!j) {
                if (rp)
                        vfs_fat32_reply(f, rp, -LINUX_ENOMEM);
                return;
        }
        j->inst = f;
        if (rp) {
                strncpy(j->reply, rp, sizeof(j->reply) - 1u);
                j->reply[sizeof(j->reply) - 1u] = '\0';
        }

        switch (km->hdr.opcode) {
        case FAT_MSG_LOOKUP:
                j->op = VFS_FAT32_OP_LOOKUP;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                j->ino_out = ino_out;
                fat32_step_lookup_init(&j->walk, j->inst->fs, j->path);
                break;
        case FAT_MSG_READ:
                j->op = VFS_FAT32_OP_READ;
                j->ino = ino;
                j->offset = offset;
                j->len = len;
                j->buf = buf;
                if (!ino) {
                        vfs_fat32_job_free(j);
                        if (rp)
                                vfs_fat32_reply(f, rp, -LINUX_EINVAL);
                        return;
                }
                st.first_cluster = FAT32_INO_CLUS(ino->storage);
                st.size = (u32)ino->size;
                st.is_dir = ino->is_dir;
                st.mode = ino->mode;
                fat32_step_read_init(
                        &j->walk, j->inst->fs, &st, offset, buf, len);
                break;
        case FAT_MSG_READDIR:
                j->op = VFS_FAT32_OP_READDIR;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                j->dir_index = dir_index;
                j->dirent_out = dirent_out;
                fat32_step_readdir_init(
                        &j->walk, j->inst->fs, j->path, dir_index, dirent_out);
                break;
        case FAT_MSG_WRITE: {
                char nm[FAT32_ROFS_NAME_MAX + 1];
                u32 parent;

                j->op = VFS_FAT32_OP_WRITE;
                j->ino = ino;
                j->offset = offset;
                j->len = len;
                j->wbuf = buf;
                if (!ino || !buf) {
                        vfs_fat32_job_free(j);
                        if (rp)
                                vfs_fat32_reply(f, rp, -LINUX_EINVAL);
                        return;
                }
                if (ino->is_dir) {
                        vfs_fat32_job_free(j);
                        if (rp)
                                vfs_fat32_reply(f, rp, -LINUX_EISDIR);
                        return;
                }
                vfs_fat32_ino_fields(f, ino, &st, &parent, nm, sizeof(nm));
                st.is_dir = false;
                fat32_step_write_init(&j->walk,
                                      j->inst->fs,
                                      &st,
                                      parent,
                                      nm,
                                      offset,
                                      buf,
                                      len);
                break;
        }
        case FAT_MSG_TRUNC: {
                char nm[FAT32_ROFS_NAME_MAX + 1];
                u32 parent;

                j->op = VFS_FAT32_OP_TRUNC;
                j->ino = ino;
                j->size_arg = offset;
                if (!ino) {
                        vfs_fat32_job_free(j);
                        if (rp)
                                vfs_fat32_reply(f, rp, -LINUX_EINVAL);
                        return;
                }
                vfs_fat32_ino_fields(f, ino, &st, &parent, nm, sizeof(nm));
                fat32_step_trunc_init(
                        &j->walk, j->inst->fs, &st, parent, nm, offset);
                break;
        }
        case FAT_MSG_FLUSH:
                j->op = VFS_FAT32_OP_FLUSH;
                j->ino = ino;
                break;
        case FAT_MSG_CREATE:
        case FAT_MSG_MKDIR:
                j->op = (km->hdr.opcode == FAT_MSG_MKDIR) ? VFS_FAT32_OP_MKDIR :
                                                            VFS_FAT32_OP_CREATE;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                j->mode = (u32)dir_index;
                fat32_step_create_init(&j->walk,
                                       j->inst->fs,
                                       j->path,
                                       j->op == VFS_FAT32_OP_MKDIR);
                break;
        case FAT_MSG_UNLINK:
                j->op = VFS_FAT32_OP_UNLINK;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                fat32_step_unlink_init(&j->walk, j->inst->fs, j->path);
                break;
        default:
                vfs_fat32_job_free(j);
                goto bad;
        }

        /* Nest send serializes via send_owner. */
        vfs_fat32_start_job(j);
        return;

bad:
        if (rp)
                vfs_fat32_reply(f, rp, -LINUX_EINVAL);
        else {
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (trp)
                        vfs_fat32_reply(f, trp, -LINUX_EINVAL);
        }
}

static bool fat_idle(ipc_fsm_server_t *srv, void *ctx)
{
        (void)srv;
        return vfs_fat32_retry_sends(ctx);
}

static void *vfs_fat32_data_entry(void *arg)
{
        vfs_fat32_inst_t *f = arg;
        i64 reg_ret;
        unsigned spins = 0;

        if (!f)
                return NULL;

        f->data_ptr = get_cpu_current_thread();
        f->fsm.data_thr = f->data_ptr;

        for (;;) {
                if (virtio_blk_present_dev(f->idx))
                        break;
                if (++spins > 10000000u) {
                        pr_error("[VFS/fat32] virtio-blk missing\n");
                        f->boot_io_done_flag = true;
                        f->boot_ready_flag = true;
                        f->data_exited = true;
                        return NULL;
                }
                schedule(percpu(core_tm));
        }

        memset(&f->blk_ino, 0, sizeof(f->blk_ino));
        f->fs = fat32_rofs_open(vfs_fat32_boot_blk_read, f);
        f->boot_io_done_flag = true;
        if (!f->fs) {
                f->boot_ready_flag = true;
                f->data_exited = true;
                return NULL;
        }
        if (!fat32_rofs_has_fat_cache(f->fs)) {
                pr_error("[VFS/fat32] FAT cache required for nest I/O\n");
                fat32_rofs_close(f->fs);
                f->fs = NULL;
                f->boot_ready_flag = true;
                f->data_exited = true;
                return NULL;
        }

        fat32_rofs_set_read(f->fs, vfs_fat32_window_read, f);
        fat32_rofs_set_write(f->fs, vfs_fat32_window_write, f);

        /*
         * One-shot register before data loop (not an in-loop wait).
         * /disk cover is mounted by boot thread via VFS_MOUNT — FAT must not
         * mutate the VFS mount table from this thread.
         * WRITE_SOURCE routes creates onto FAT; page cache must not treat
         * FAT storage as ramfs (WRITE_CACHE is ramfs-only).
         * Hand VFS the data thread so nest I/O does not use listen.
         */
        reg_ret = vfs_backend_ipc_register(
                f->fat_listen,
                VFS_BACKEND_FSTYPE_VFAT,
                VFS_BACKEND_CAP_READ_SOURCE | VFS_BACKEND_CAP_WRITE_SOURCE,
                0,
                f->fsm.data_thr);
        if (reg_ret < 0) {
                pr_error("[VFS/fat32] register failed: %lld\n",
                         (long long)reg_ret);
                f->boot_ready_flag = true;
                f->data_exited = true;
                return NULL;
        }

        /*
         * FAT32_FSM: after boot_io_done, only nest→blk. Do not blocking-IPC
         * ping blk from this data thread — poll serving flag + schedule.
         */
        spins = 0;
        while (!vfs_blkdev_serving_dev(f->idx)) {
                if (++spins > 10000000u) {
                        pr_error("[VFS/fat32] wait blk serving timed out\n");
                        break;
                }
                schedule(percpu(core_tm));
        }

        /* Pre-loop BIND: blocking RPC is allowed before the inbox loop. */
        f->blk_data_thr = ipc_fsm_bind_named(f->blk_listen, &f->blk_service_id);
        if (!f->blk_data_thr || !f->blk_service_id) {
                pr_error("[VFS/fat32] BIND blk data thread failed\n");
                f->boot_ready_flag = true;
                f->data_exited = true;
                return NULL;
        }

        f->boot_ready_flag = true;

        pr_info("[VFS/fat32] FSM data ready vd%u listen=%s\n",
                f->idx,
                f->fat_listen);
        ipc_fsm_data_loop(&f->fsm, fat_dispatch, f, fat_idle);

        while (f->jobs) {
                vfs_fat32_job_t *j = f->jobs;

                f->jobs = j->next;
                j->next = NULL;
                vfs_fat32_job_free(j);
        }
        f->send_owner = NULL;
        f->io_job = NULL;

        if (f->fs) {
                fat32_rofs_close(f->fs);
                f->fs = NULL;
        }
        if (f->blk_data_thr) {
                ref_put(&f->blk_data_thr->refcount, free_thread_ref);
                f->blk_data_thr = NULL;
        }
        f->data_exited = true;
        return NULL;
}

static void *vfs_fat32_control_entry(void *arg)
{
        vfs_fat32_inst_t *f = arg;
        error_t err;

        if (!f)
                return NULL;

        f->control_ptr = get_cpu_current_thread();
        err = gen_thread_from_func(&f->data_ptr,
                                   vfs_fat32_data_entry,
                                   "vfs_fat32_data",
                                   percpu(core_tm),
                                   f);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/fat32] spawn data failed: %d\n", (int)err);
                f->data_exited = true;
                f->boot_io_done_flag = true;
                f->boot_ready_flag = true;
                if (global_port_table)
                        (void)unregister_named_port(global_port_table,
                                                    f->fat_listen);
                f->control_exited = true;
                return NULL;
        }
        f->fsm.data_thr = f->data_ptr;
        ipc_fsm_control_forward_loop(f->fat_listen, &f->fsm);
        f->control_exited = true;
        return NULL;
}

static bool vfs_fat32_threads_exited(const vfs_fat32_inst_t *f)
{
        return f && f->data_exited && f->control_exited;
}

static bool vfs_fat32_caller_is_vfs_data(void)
{
        Thread_Base *vfs = vfs_server_thread_get();
        Thread_Base *self = get_cpu_current_thread();

        return vfs && self == vfs;
}

/* Drop thread refs after a completed stop. Listen must already be unregistered. */
static void vfs_fat32_reap_stopped(vfs_fat32_inst_t *f)
{
        if (!f)
                return;
        /*
         * The backend registry belongs to the VFS data thread. Other
         * contexts (reaper / start) ask VFS via RPC. The VFS data thread
         * itself must not sync-RPC its own listen — that wait never
         * completes. Direct unregister is legal only on that thread.
         * The sync reply also orders this ahead of any remount REGISTER:
         * start_lock is still held, so a remount cannot even send until
         * we return.
         */
        if (vfs_fat32_caller_is_vfs_data()) {
                (void)vfs_backend_unregister(f->fat_listen);
        } else {
                (void)vfs_backend_ipc_register(f->fat_listen, "", 0,
                                               VFS_BACKEND_REG_UNREGISTER,
                                               NULL);
        }
        if (f->data_ptr) {
                ref_put(&f->data_ptr->refcount, free_thread_ref);
                f->data_ptr = NULL;
        }
        if (f->control_ptr) {
                ref_put(&f->control_ptr->refcount, free_thread_ref);
                f->control_ptr = NULL;
        }
        f->server_done = false;
        f->fsm.data_thr = NULL;
}

void vfs_fat32_ensure_started_dev(u32 dev)
{
        vfs_fat32_inst_t *f;
        Named_Message_Port_t *port;
        Task_Manager *tm;
        const char *fat_listen;
        const char *blk_listen;
        error_t err;
        unsigned spins = 0;

        if (dev >= VFS_DISK_MAX) {
                return;
        }
        f = &g_fat[dev];
        if (f->stop_pending) {
                const char *listen = vfs_disk_fat_listen(dev);

                /*
                 * A VFS-data umount may have marked stop without waiting.
                 * Completing teardown needs a blocking context; the data
                 * thread itself just returns and lets the next mount/UT
                 * wait_ready finish it.
                 */
                if (vfs_fat32_caller_is_vfs_data()) {
                        return;
                }
                if (listen) {
                        vfs_fat32_stop_listen(listen);
                }
                if (f->stop_pending) {
                        return;
                }
        }
        if (f->server_done && f->boot_ready_flag) {
                return;
        }
        if (!global_port_table) {
                return;
        }
        if (atomic64_cas(&f->start_lock, 0, 1) != 0) {
                /*
                 * Lock owned by a concurrent start, or by an async stop
                 * still draining (the reaper keeps start_lock held until
                 * reap; server_done stays true until then, so testing it
                 * here would never wait). Wait bounded for either the
                 * instance to come up ready or the stop to finish and
                 * free the lock; on the latter take it ourselves and
                 * fall through to a fresh start. Callers (boot / mount
                 * syscall / UT) are legitimate blocking contexts.
                 */
                while (f->start_lock && !(f->server_done && f->boot_ready_flag)
                       && ++spins < 10000000u) {
                        schedule(percpu(core_tm));
                }
                if (f->server_done && f->boot_ready_flag) {
                        return;
                }
                if (atomic64_cas(&f->start_lock, 0, 1) != 0) {
                        pr_error("[VFS/fat32] vd%u start busy timeout\n", dev);
                        return;
                }
        }
        if (f->server_done && f->boot_ready_flag) {
                f->start_lock = 0;
                return;
        }
        if (f->server_done && !f->boot_ready_flag) {
                /* Stop in progress: wait, reap, then restart. */
                spins = 0;
                while (!vfs_fat32_threads_exited(f) && ++spins < 10000000u) {
                        schedule(percpu(core_tm));
                }
                if (!vfs_fat32_threads_exited(f)) {
                        pr_error("[VFS/fat32] vd%u still stopping\n", dev);
                        f->start_lock = 0;
                        return;
                }
                vfs_fat32_reap_stopped(f);
                f->start_lock = 1;
        }

        /* Previous stop must finish before the listen name can be reused. */
        spins = 0;
        while ((f->data_ptr || f->control_ptr)
               && !vfs_fat32_threads_exited(f)
               && ++spins < 10000000u) {
                schedule(percpu(core_tm));
        }
        if ((f->data_ptr || f->control_ptr)
            && !vfs_fat32_threads_exited(f)) {
                pr_error("[VFS/fat32] previous vd%u stop still running\n",
                         dev);
                f->start_lock = 0;
                return;
        }
        if (f->data_ptr || f->control_ptr)
                vfs_fat32_reap_stopped(f);

        fat_listen = vfs_disk_fat_listen(dev);
        blk_listen = vfs_disk_blk_listen(dev);
        if (!fat_listen || !blk_listen) {
                f->start_lock = 0;
                return;
        }

        memset(f, 0, sizeof(*f));
        f->idx = dev;
        f->start_lock = 1;
        strncpy(f->fat_listen, fat_listen, sizeof(f->fat_listen) - 1);
        strncpy(f->blk_listen, blk_listen, sizeof(f->blk_listen) - 1);

        tm = task_manager_for_cpu(VFS_SERVICE_CPU_ID);
        if (!tm) {
                pr_error("[VFS/fat32] VFS CPU task manager missing\n");
                goto start_fail;
        }

        port = create_named_message_port(f->fat_listen, NULL, NULL);
        if (!port) {
                pr_error("[VFS/fat32] create port failed\n");
                goto start_fail;
        }
        err = register_named_port(global_port_table, port);
        if (err != REND_SUCCESS) {
                named_message_port_put_owner_ref(port);
                pr_error("[VFS/fat32] register port failed: %d\n", (int)err);
                goto start_fail;
        }
        named_message_port_put_owner_ref(port);
        f->service_id = port->service_id;
        ipc_fsm_server_init(&f->fsm, f->service_id);

        err = gen_thread_from_func(&f->control_ptr,
                                   vfs_fat32_control_entry,
                                   "vfs_fat32_ctrl",
                                   tm,
                                   f);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/fat32] spawn control failed: %d\n", (int)err);
                (void)unregister_named_port(global_port_table, f->fat_listen);
                goto start_fail;
        }

        f->server_done = true;
        return;

start_fail:
        f->boot_io_done_flag = true;
        f->start_lock = 0;
}

error_t vfs_fat32_wait_ready_dev(u32 dev)
{
        vfs_fat32_inst_t *f;
        unsigned spins = 0;

        vfs_fat32_ensure_started_dev(dev);
        if (dev >= VFS_DISK_MAX)
                return -LINUX_ENODEV;
        f = &g_fat[dev];
        if (!f->server_done)
                return -LINUX_ENODEV;
        /*
         * Bounded wait: a half-stopped instance (either thread exited
         * without boot_ready) or a wedged boot must return an error, not
         * spin forever — an infinite wait here escalates to the 15s hang
         * timeout and powers the machine off.
         */
        while (!vfs_fat32_boot_ready_dev(dev)) {
                if (f->data_exited || f->control_exited)
                        return -LINUX_EIO;
                if (++spins >= 10000000u) {
                        pr_error("[VFS/fat32] vd%u wait ready timeout\n", dev);
                        return -LINUX_EIO;
                }
                schedule(percpu(core_tm));
        }
        return REND_SUCCESS;
}

void vfs_fat32_stop_listen(const char *listen)
{
        u32 i;
        vfs_fat32_inst_t *f = NULL;
        unsigned spins = 0;

        if (!listen || !listen[0]) {
                return;
        }
        for (i = 0; i < VFS_DISK_MAX; i++) {
                if (g_fat[i].server_done
                    && strcmp_s(g_fat[i].fat_listen, listen, PORT_NAME_LEN_MAX)
                               == 0) {
                        f = &g_fat[i];
                        break;
                }
        }
        if (!f) {
                return;
        }
        if (!f->stop_pending) {
                f->stop_pending = true;
                f->boot_ready_flag = false;
        }
        if (atomic64_cas(&f->stop_gate, 0, 1) != 0) {
                unsigned wait = 0;

                /* Another context already owns this teardown. */
                while (f->stop_pending && ++wait < 10000000u) {
                        schedule(percpu(core_tm));
                }
                return;
        }

        /*
         * Phase 1 — durability. Post a real FLUSH job while the data
         * thread is still live, and wait for the dirty FAT-table cache to
         * drain to disk. The payload must match the dispatch decode format
         * exactly ("pt"): the old "p" post failed ipc_serial_decode's
         * item-count check and was silently dropped, so stop "flushed"
         * nothing. Latching stop first is not an option either —
         * ipc_fsm_data_loop exits at the top of its loop and would
         * abandon the flush job mid-blk-round-trip.
         */
        if (f->fsm.data_thr) {
                (void)ipc_fsm_post_to_data(&f->fsm, FAT_MSG_FLUSH, "pt",
                                           (void *)0, (char *)NULL);
        }
        while (f->fs && fat32_rofs_fat_dirty(f->fs) && !f->data_exited
               && ++spins < 10000000u) {
                schedule(percpu(core_tm));
        }
        if (f->fs && fat32_rofs_fat_dirty(f->fs)) {
                pr_error("[VFS/fat32] vd%u stop: fat cache still dirty\n",
                         f->idx);
        }

        /*
         * Phase 2 — teardown. stop is checked at the top of the data loop,
         * but the thread may already be sleeping in schedule(); post one
         * more FLUSH-shaped message purely as the wake (cache is clean by
         * now, so it completes as a no-op). start_lock deliberately stays
         * held until reap: clearing it early let a concurrent remount
         * memset a half-dead instance and restart threads mid-teardown.
         */
        f->fsm.stop = true;
        f->boot_ready_flag = false;
        if (f->fsm.data_thr) {
                (void)ipc_fsm_post_to_data(&f->fsm, FAT_MSG_FLUSH, "pt",
                                           (void *)0, (char *)NULL);
        }
        if (global_port_table) {
                (void)unregister_named_port(global_port_table, f->fat_listen);
        }

        spins = 0;
        while (!vfs_fat32_threads_exited(f) && ++spins < 10000000u) {
                schedule(percpu(core_tm));
        }
        if (!vfs_fat32_threads_exited(f)) {
                /*
                 * Half-stopped containment: keep start_lock held so
                 * ensure_started cannot hand out a zombie instance (a
                 * remount now fails after a bounded wait instead of
                 * hanging or resurrecting live-but-stopped threads).
                 */
                pr_error("[VFS/fat32] stop vd%u timed out\n", f->idx);
                return;
        }

        vfs_fat32_reap_stopped(f);
        f->stop_pending = false;
        f->stop_gate = 0;
        f->start_lock = 0;
        pr_info("[VFS/fat32] stopped vd%u\n", f->idx);
}

/*
 * Async stop plumbing. FS rule: a server data thread never runs a blocking
 * wait — not even a bounded one. vfs_mount_unregister runs on the VFS data
 * thread, so umount only marks + enqueues here; a one-shot reaper kthread
 * performs vfs_fat32_stop_listen (FLUSH drain + joins).
 *
 * Ring handoff: producer = VFS data thread (serialized by its own loop),
 * consumer = reaper. Every state flip is atomic64_cas (same ordering idiom
 * as start_lock); the name bytes are written before the QUEUED flip.
 */
#define VFS_FAT32_STOP_RING   4u
#define VFS_FAT32_STOP_IDLE   0ull
#define VFS_FAT32_STOP_QUEUED 1ull
#define VFS_FAT32_STOP_TAKEN  2ull

typedef struct vfs_fat32_stop_slot {
        volatile u64 state;
        char listen[PORT_NAME_LEN_MAX];
} vfs_fat32_stop_slot_t;

static vfs_fat32_stop_slot_t g_stop_ring[VFS_FAT32_STOP_RING];
static volatile u64 g_stop_reaper_live;

static void vfs_fat32_stop_run_slot(vfs_fat32_stop_slot_t *s)
{
        vfs_fat32_stop_listen(s->listen);
        s->listen[0] = '\0';
        (void)atomic64_cas(&s->state, VFS_FAT32_STOP_TAKEN,
                           VFS_FAT32_STOP_IDLE);
}

static void vfs_fat32_stop_drain_inline(void)
{
        u32 i;

        /* Last-resort path (reaper spawn failed): caller thread eats the
         * bounded waits rather than drop a stop request. */
        for (i = 0; i < VFS_FAT32_STOP_RING; i++) {
                vfs_fat32_stop_slot_t *s = &g_stop_ring[i];

                if (atomic64_cas(&s->state, VFS_FAT32_STOP_QUEUED,
                                 VFS_FAT32_STOP_TAKEN)
                    == VFS_FAT32_STOP_QUEUED)
                        vfs_fat32_stop_run_slot(s);
        }
}

static void *vfs_fat32_stop_reaper(void *arg)
{
        (void)arg;

        for (;;) {
                bool did = false;
                u32 i;

                for (i = 0; i < VFS_FAT32_STOP_RING; i++) {
                        vfs_fat32_stop_slot_t *s = &g_stop_ring[i];

                        if (atomic64_cas(&s->state, VFS_FAT32_STOP_QUEUED,
                                         VFS_FAT32_STOP_TAKEN)
                            != VFS_FAT32_STOP_QUEUED)
                                continue;
                        vfs_fat32_stop_run_slot(s);
                        did = true;
                }
                if (did)
                        continue;

                /*
                 * Advertise exit, then re-check (clear-then-look vs the
                 * producer's enqueue-then-test): an enqueue that raced our
                 * final scan is adopted here instead of orphaned. A racing
                 * second reaper is harmless — slots hand off by CAS.
                 */
                (void)atomic64_cas(&g_stop_reaper_live, 1, 0);
                for (i = 0; i < VFS_FAT32_STOP_RING; i++) {
                        vfs_fat32_stop_slot_t *s = &g_stop_ring[i];

                        if (atomic64_cas(&s->state, VFS_FAT32_STOP_QUEUED,
                                         VFS_FAT32_STOP_TAKEN)
                            == VFS_FAT32_STOP_QUEUED) {
                                vfs_fat32_stop_run_slot(s);
                                did = true;
                                break;
                        }
                }
                if (!did)
                        return NULL;
                (void)atomic64_cas(&g_stop_reaper_live, 0, 1);
        }
}

error_t vfs_fat32_stop_listen_async(const char *listen)
{
        vfs_fat32_inst_t *f = NULL;
        bool enq = false;
        u32 i;

        if (!listen || !listen[0]) {
                return -E_IN_PARAM;
        }

        for (i = 0; i < VFS_DISK_MAX; i++) {
                if (g_fat[i].server_done
                    && strcmp_s(g_fat[i].fat_listen, listen, PORT_NAME_LEN_MAX)
                               == 0) {
                        f = &g_fat[i];
                        break;
                }
        }
        if (!f) {
                return REND_SUCCESS; /* not running — nothing to reap */
        }

        /*
         * Gate the serving flag now: a remount RPC behind this umount must
         * fail bounded (wait_ready → EIO) against the dying instance, not
         * fast-path ensure_started while the reaper has not started.
         */
        f->boot_ready_flag = false;
        f->stop_pending = true;

        for (i = 0; i < VFS_FAT32_STOP_RING; i++) {
                vfs_fat32_stop_slot_t *s = &g_stop_ring[i];

                if (s->state != VFS_FAT32_STOP_IDLE)
                        continue;
                strncpy(s->listen, listen, sizeof(s->listen) - 1);
                s->listen[sizeof(s->listen) - 1] = '\0';
                if (atomic64_cas(&s->state, VFS_FAT32_STOP_IDLE,
                                 VFS_FAT32_STOP_QUEUED)
                    == VFS_FAT32_STOP_IDLE) {
                        enq = true;
                        break;
                }
        }
        if (!enq) {
                pr_error("[VFS/fat32] stop ring full\n");
                /*
                 * VFS data thread must not run FLUSH/join waits or a
                 * self-RPC unregister. Leave stop_pending for the next
                 * blocking ensure/wait_ready.
                 */
                if (!vfs_fat32_caller_is_vfs_data()) {
                        vfs_fat32_stop_listen(listen);
                }
                return REND_SUCCESS;
        }

        if (atomic64_cas(&g_stop_reaper_live, 0, 1) == 0) {
                Task_Manager *tm = task_manager_for_cpu(VFS_SERVICE_CPU_ID);

                if (!tm
                    || gen_thread_from_func(NULL, vfs_fat32_stop_reaper,
                                            "vfs_fat_stop", tm, NULL)
                               != REND_SUCCESS) {
                        (void)atomic64_cas(&g_stop_reaper_live, 1, 0);
                        pr_error("[VFS/fat32] reaper spawn failed\n");
                        if (!vfs_fat32_caller_is_vfs_data()) {
                                vfs_fat32_stop_drain_inline();
                        }
                }
        }
        return REND_SUCCESS;
}

static void vfs_backend_fat32_init(void)
{
        /* Device (blk) comes up at DEFINE_INIT. FAT starts on first vfat mount. */
}

error_t vfs_fat32_ut_inject(u32 opcode, const char *fmt, ...)
{
        va_list ap;
        error_t e;

        if (!fmt || !g_fat[0].fsm.data_thr)
                return -E_IN_PARAM;
        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(&g_fat[0].fsm, opcode, fmt, ap);
        va_end(ap);
        return e;
}

DEFINE_INIT_LEVEL(vfs_backend_fat32_init, 5);
