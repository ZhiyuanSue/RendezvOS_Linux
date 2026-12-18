#include "vfs_backend.h"

#include "fat32_rofs.h"
#include "vfs_backend_ipc.h"
#include "vfs.h"

#include <common/string.h>
#include <linux_compat/errno.h>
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
 */

extern struct Port_Table *global_port_table;

#define VFS_FAT32_WIN_SLOTS 8u

static u32 vfs_fat32_service_id;
static Thread_Base *vfs_fat32_control_ptr;
static Thread_Base *vfs_fat32_data_ptr;
static bool vfs_fat32_server_done;
static fat32_rofs_t *vfs_fat32_fs;
static volatile bool vfs_fat32_boot_ready_flag;
static volatile bool vfs_fat32_boot_io_done_flag;
static vfs_inode_t vfs_fat32_blk_ino;
static ipc_fsm_server_t vfs_fat32_fsm;

bool vfs_fat32_boot_ready(void)
{
        return vfs_fat32_boot_ready_flag;
}

bool vfs_fat32_boot_io_done(void)
{
        return vfs_fat32_boot_io_done_flag;
}

/* Boot-only: blk leaf must not own virtio yet. */
static i64 vfs_fat32_boot_blk_read(u64 offset, void *buf, u64 len, void *ctx)
{
        struct allocator *alloc = percpu(kallocator);
        u8 *sec;
        u64 done = 0;
        u64 size;

        (void)ctx;
        if (!buf || !virtio_blk_present())
                return -LINUX_ENODEV;
        size = virtio_blk_capacity_sectors() * VIRTIO_BLK_SECTOR_SIZE;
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
                        err = virtio_blk_read_sectors(sector,
                                                      (u8 *)buf + done, 1);
                        if (err != REND_SUCCESS) {
                                alloc->m_free(alloc, sec);
                                return -LINUX_EIO;
                        }
                } else {
                        err = virtio_blk_read_sectors(sector, sec, 1);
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
};

typedef struct vfs_fat32_win {
        u64 off;
        u64 len;
} vfs_fat32_win_t;

typedef struct vfs_fat32_job {
        struct vfs_fat32_job *next;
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
        vfs_fat32_win_t wins[VFS_FAT32_WIN_SLOTS];
        u32 fill_slot;
        u64 miss_off;
        bool miss;
        u64 blk_off;
        u64 blk_len;
        ipc_rpc_nest_tx_t nest;
        fsm_hang_timeout_t hang;
} vfs_fat32_job_t;

static vfs_fat32_job_t *vfs_fat32_jobs; /* active list */
static vfs_fat32_job_t *vfs_fat32_send_owner; /* single nest send */
static vfs_fat32_job_t *vfs_fat32_io_job;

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
        Thread_Base *data = vfs_fat32_fsm.data_thr;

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
        j->next = vfs_fat32_jobs;
        vfs_fat32_jobs = j;
}

static void vfs_fat32_jobs_del(vfs_fat32_job_t *j)
{
        vfs_fat32_job_t **pp = &vfs_fat32_jobs;

        while (*pp) {
                if (*pp == j) {
                        *pp = j->next;
                        j->next = NULL;
                        return;
                }
                pp = &(*pp)->next;
        }
}

static vfs_fat32_job_t *vfs_fat32_job_by_cookie(u64 cookie)
{
        vfs_fat32_job_t *j;

        for (j = vfs_fat32_jobs; j; j = j->next) {
                if (j->nest.cookie == cookie)
                        return j;
        }
        return NULL;
}

static void vfs_fat32_reply(const char *rp, i64 result)
{
        if (!ipc_rpc_reply_to_caller(vfs_fat32_service_id,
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
        char reply[PORT_NAME_LEN_MAX];

        if (!j)
                return;
        strncpy(reply, j->reply, sizeof(reply) - 1u);
        reply[sizeof(reply) - 1u] = '\0';
        if (vfs_fat32_send_owner == j)
                vfs_fat32_send_owner = NULL;
        vfs_fat32_jobs_del(j);
        vfs_fat32_job_free(j);
        vfs_fat32_reply(reply, result);
}

static i64 vfs_fat32_window_read(u64 offset, void *buf, u64 len, void *ctx)
{
        vfs_fat32_job_t *j = vfs_fat32_io_job;
        u32 i;

        (void)ctx;
        if (!j || !buf || !j->scratch || j->bpc == 0)
                return -LINUX_EINVAL;
        for (i = 0; i < VFS_FAT32_WIN_SLOTS; i++) {
                vfs_fat32_win_t *w = &j->wins[i];

                if (w->len == 0)
                        continue;
                if (offset >= w->off && offset + len <= w->off + w->len) {
                        memcpy(buf,
                               j->scratch + (u64)i * j->bpc + (offset - w->off),
                               (size_t)len);
                        return (i64)len;
                }
        }
        j->miss = true;
        j->miss_off = offset;
        return -LINUX_EAGAIN;
}

static i64 vfs_fat32_fill_inode(vfs_fat32_job_t *j, const fat32_rofs_stat_t *st)
{
        if (!j->ino_out || !st)
                return -LINUX_EINVAL;
        memset(j->ino_out, 0, sizeof(*j->ino_out));
        vfs_inode_fill_path(j->ino_out, j->path);
        j->ino_out->backend_port = VFS_BACKEND_PORT_FAT32;
        j->ino_out->backend_caps =
                vfs_backend_caps_for_port(VFS_BACKEND_PORT_FAT32);
        j->ino_out->storage = (void *)(uintptr_t)st->first_cluster;
        j->ino_out->mode = st->mode;
        j->ino_out->size = st->size;
        j->ino_out->nlink = 1;
        j->ino_out->is_dir = st->is_dir;
        j->ino_out->writable = false;
        return 0;
}

static bool vfs_fat32_ensure_scratch(vfs_fat32_job_t *j)
{
        struct allocator *a = percpu(kallocator);
        u32 bpc;

        if (j->scratch)
                return true;
        bpc = fat32_rofs_bpc(vfs_fat32_fs);
        if (!a || !a->m_alloc || bpc == 0)
                return false;
        j->scratch = a->m_alloc(a, bpc * VFS_FAT32_WIN_SLOTS);
        if (!j->scratch)
                return false;
        j->bpc = bpc;
        return true;
}

static void vfs_fat32_prepare_miss_slot(vfs_fat32_job_t *j)
{
        u32 bpc = j->bpc ? j->bpc : fat32_rofs_bpc(vfs_fat32_fs);
        u32 i;
        u32 slot = 0;

        if (bpc == 0)
                bpc = 512;
        j->bpc = bpc;
        j->blk_off = j->miss_off - (j->miss_off % bpc);
        j->blk_len = bpc;

        for (i = 0; i < VFS_FAT32_WIN_SLOTS; i++) {
                if (j->wins[i].len == 0) {
                        slot = i;
                        break;
                }
        }
        j->fill_slot = slot;
        j->wins[slot].len = 0;
}

static void vfs_fat32_commit_filled_slot(vfs_fat32_job_t *j)
{
        j->wins[j->fill_slot].off = j->blk_off;
        j->wins[j->fill_slot].len = j->blk_len;
        j->miss = false;
}

static void vfs_fat32_progress(vfs_fat32_job_t *j, i64 nested_result);
static bool vfs_fat32_retry_sends(void);

static error_t vfs_fat32_issue_blk(vfs_fat32_job_t *j)
{
        error_t e;
        void *slot_buf = j->scratch + (u64)j->fill_slot * j->bpc;

        if (vfs_fat32_send_owner && vfs_fat32_send_owner != j)
                return -E_REND_AGAIN;

        e = ipc_rpc_nest_tx_start(&j->nest,
                                  VFS_BACKEND_PORT_BLKDEV,
                                  FAT_MSG_READ /* == BLK_MSG_READ */,
                                  "pqqp",
                                  &vfs_fat32_blk_ino,
                                  j->blk_off,
                                  j->blk_len,
                                  slot_buf);
        if (e == REND_SUCCESS) {
                vfs_fat32_send_owner = NULL;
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
                vfs_fat32_send_owner = j;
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

        if (!vfs_fat32_fs) {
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
                if (nested_result < 0
                    || (u64)nested_result != j->blk_len
                    || j->fill_slot >= VFS_FAT32_WIN_SLOTS) {
                        vfs_fat32_complete(j,
                                           nested_result < 0 ? nested_result
                                                             : -LINUX_EIO);
                        return;
                }
                vfs_fat32_commit_filled_slot(j);
                ipc_rpc_nest_tx_clear(&j->nest);
        }

        if (!vfs_fat32_ensure_scratch(j)) {
                vfs_fat32_complete(j, -LINUX_ENOMEM);
                return;
        }

        j->miss = false;
        j->state = FAT_ST_OP_PROG;
        fat32_rofs_set_read(vfs_fat32_fs, vfs_fat32_window_read, NULL);
        vfs_fat32_io_job = j;

        switch (j->op) {
        case VFS_FAT32_OP_LOOKUP:
                r = fat32_rofs_lookup_r(vfs_fat32_fs, j->path, &st);
                break;
        case VFS_FAT32_OP_READ:
                st.first_cluster = (u32)(uintptr_t)j->ino->storage;
                st.size = (u32)j->ino->size;
                st.is_dir = j->ino->is_dir;
                st.mode = j->ino->mode;
                r = fat32_rofs_read(vfs_fat32_fs, &st, j->offset, j->buf, j->len);
                break;
        case VFS_FAT32_OP_READDIR:
                r = fat32_rofs_readdir(vfs_fat32_fs, j->path, j->dir_index,
                                      j->dirent_out);
                break;
        default:
                vfs_fat32_io_job = NULL;
                vfs_fat32_complete(j, -LINUX_EINVAL);
                return;
        }

        vfs_fat32_io_job = NULL;

        if (r == -LINUX_EAGAIN || j->miss) {
                vfs_fat32_prepare_miss_slot(j);
                e = vfs_fat32_issue_blk(j);
                if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                        return;
                vfs_fat32_complete(j, -LINUX_EIO);
                return;
        }

        j->state = FAT_ST_REPLY;
        if (j->op == VFS_FAT32_OP_LOOKUP) {
                if (r < 0) {
                        vfs_fat32_complete(j, r);
                        return;
                }
                vfs_fat32_complete(j, vfs_fat32_fill_inode(j, &st));
                return;
        }
        vfs_fat32_complete(j, r);
}

static void vfs_fat32_start_job(vfs_fat32_job_t *j)
{
        vfs_fat32_jobs_add(j);
        j->state = FAT_ST_OP_PROG;
        vfs_fat32_progress(j, 0);
}

static bool vfs_fat32_retry_sends(void)
{
        vfs_fat32_job_t *j = vfs_fat32_send_owner;
        error_t e;

        if (!j || j->state != FAT_ST_WAIT_BLK_SEND)
                return false;
        e = ipc_rpc_nest_tx_retry_send(&j->nest);
        if (e == REND_SUCCESS) {
                vfs_fat32_send_owner = NULL;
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
        vfs_fat32_job_t *j;
        error_t err;
        u64 cookie = 0;
        i64 nest_res = 0;

        (void)srv;
        (void)ctx;
        (void)msg;

        (void)vfs_fat32_retry_sends();

        if (!km)
                return;

        if (fsm_hang_timeout_is_timer_opcode(km->hdr.opcode)) {
                for (j = vfs_fat32_jobs; j; j = j->next) {
                        if (fsm_hang_timeout_handle_kmsg(&j->hang, km))
                                return;
                }
                return;
        }

        if (ipc_rpc_nest_resp_decode(km, &cookie, &nest_res)) {
                j = vfs_fat32_job_by_cookie(cookie);
                if (!j)
                        return;
                if (j->state != FAT_ST_WAIT_BLK
                    && j->state != FAT_ST_WAIT_BLK_SEND)
                        return;
                vfs_fat32_progress(j, nest_res);
                (void)vfs_fat32_retry_sends();
                return;
        }

        switch (km->hdr.opcode) {
        case FAT_MSG_LOOKUP:
                err = ipc_serial_decode(km->payload, km->hdr.payload_len, "spt",
                                        &path, &ino_out, &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_READ:
                err = ipc_serial_decode(km->payload, km->hdr.payload_len,
                                        "pqqpt", &ino, &offset, &len, &buf,
                                        &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_READDIR:
                err = ipc_serial_decode(km->payload, km->hdr.payload_len, "sqpt",
                                        &path, &dir_index, &dirent_out, &rp);
                if (err != REND_SUCCESS)
                        goto bad;
                break;
        case FAT_MSG_FLUSH: {
                void *igno = NULL;

                err = ipc_serial_decode(km->payload, km->hdr.payload_len, "pt",
                                        &igno, &rp);
                if (err == REND_SUCCESS && rp)
                        vfs_fat32_reply(rp, 0);
                return;
        }
        case FAT_MSG_WRITE:
        case FAT_MSG_TRUNC:
        default: {
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);
                i64 er = -LINUX_EROFS;

                if (km->hdr.opcode == FAT_MSG_LOOKUP
                    || km->hdr.opcode > FAT_MSG_READDIR)
                        er = -LINUX_ENOSYS;
                if (trp && trp[0])
                        vfs_fat32_reply(trp, er);
                return;
        }
        }

        if (!vfs_fat32_fs) {
                if (rp)
                        vfs_fat32_reply(rp, -LINUX_ENODEV);
                return;
        }

        j = vfs_fat32_job_alloc();
        if (!j) {
                if (rp)
                        vfs_fat32_reply(rp, -LINUX_ENOMEM);
                return;
        }
        if (rp) {
                strncpy(j->reply, rp, sizeof(j->reply) - 1u);
                j->reply[sizeof(j->reply) - 1u] = '\0';
        }

        switch (km->hdr.opcode) {
        case FAT_MSG_LOOKUP:
                j->op = VFS_FAT32_OP_LOOKUP;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                j->ino_out = ino_out;
                break;
        case FAT_MSG_READ:
                j->op = VFS_FAT32_OP_READ;
                j->ino = ino;
                j->offset = offset;
                j->len = len;
                j->buf = buf;
                break;
        case FAT_MSG_READDIR:
                j->op = VFS_FAT32_OP_READDIR;
                strncpy(j->path, path ? path : "", sizeof(j->path) - 1);
                j->dir_index = dir_index;
                j->dirent_out = dirent_out;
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
                vfs_fat32_reply(rp, -LINUX_EINVAL);
        else {
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (trp)
                        vfs_fat32_reply(trp, -LINUX_EINVAL);
        }
}

static bool fat_idle(ipc_fsm_server_t *srv, void *ctx)
{
        (void)srv;
        (void)ctx;
        return vfs_fat32_retry_sends();
}

static void vfs_fat32_data_entry(void)
{
        i64 reg_ret;
        unsigned spins = 0;

        for (;;) {
                if (virtio_blk_present())
                        break;
                if (++spins > 10000000u) {
                        pr_error("[VFS/fat32] virtio-blk missing\n");
                        vfs_fat32_boot_io_done_flag = true;
                        vfs_fat32_boot_ready_flag = true;
                        return;
                }
                schedule(percpu(core_tm));
        }

        memset(&vfs_fat32_blk_ino, 0, sizeof(vfs_fat32_blk_ino));
        vfs_fat32_fs = fat32_rofs_open(vfs_fat32_boot_blk_read, NULL);
        vfs_fat32_boot_io_done_flag = true;
        if (!vfs_fat32_fs) {
                vfs_fat32_boot_ready_flag = true;
                return;
        }
        if (!fat32_rofs_has_fat_cache(vfs_fat32_fs)) {
                pr_error("[VFS/fat32] FAT cache required for nest I/O\n");
                fat32_rofs_close(vfs_fat32_fs);
                vfs_fat32_fs = NULL;
                vfs_fat32_boot_ready_flag = true;
                return;
        }

        fat32_rofs_set_read(vfs_fat32_fs, vfs_fat32_window_read, NULL);

        /*
         * One-shot register before data loop (not an in-loop wait).
         * /disk cover is mounted by boot thread via VFS_MOUNT — FAT must not
         * mutate the VFS mount table from this thread.
         */
        reg_ret = vfs_backend_ipc_register(VFS_BACKEND_PORT_FAT32,
                                           VFS_BACKEND_FSTYPE_VFAT,
                                           VFS_BACKEND_CAP_READ_SOURCE, 0);
        if (reg_ret < 0) {
                pr_error("[VFS/fat32] register failed: %lld\n",
                         (long long)reg_ret);
                vfs_fat32_boot_ready_flag = true;
                return;
        }

        /*
         * FAT32_FSM: after boot_io_done, only nest→blk. Do not blocking-IPC
         * ping blk from this data thread — poll serving flag + schedule.
         */
        spins = 0;
        while (!vfs_blkdev_serving()) {
                if (++spins > 10000000u) {
                        pr_error("[VFS/fat32] wait blk serving timed out\n");
                        break;
                }
                schedule(percpu(core_tm));
        }

        vfs_fat32_boot_ready_flag = true;

        pr_info("[VFS/fat32] FSM data ready\n");
        ipc_fsm_data_loop(&vfs_fat32_fsm, fat_dispatch, NULL, fat_idle);
}

static void vfs_fat32_control_entry(void)
{
        error_t err;

        err = gen_thread_from_func(&vfs_fat32_data_ptr,
                                   (kthread_func)vfs_fat32_data_entry,
                                   "vfs_fat32_data",
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/fat32] spawn data failed: %d\n", (int)err);
                return;
        }
        vfs_fat32_fsm.data_thr = vfs_fat32_data_ptr;
        ipc_fsm_control_forward_loop(VFS_BACKEND_PORT_FAT32, &vfs_fat32_fsm);
}

static void vfs_backend_fat32_init(void)
{
        Named_Message_Port_t *port;
        error_t err;

        if (!global_port_table)
                return;
        if (!linux_init_vfs_service_once(&vfs_fat32_server_done))
                return;

        port = create_named_message_port(VFS_BACKEND_PORT_FAT32, NULL, NULL);
        if (!port) {
                pr_error("[VFS/fat32] create port failed\n");
                return;
        }
        err = register_named_port(global_port_table, port);
        if (err != REND_SUCCESS) {
                named_message_port_put_owner_ref(port);
                pr_error("[VFS/fat32] register port failed: %d\n", (int)err);
                return;
        }
        named_message_port_put_owner_ref(port);
        vfs_fat32_service_id = port->service_id;
        ipc_fsm_server_init(&vfs_fat32_fsm, vfs_fat32_service_id);

        err = gen_thread_from_func(&vfs_fat32_control_ptr,
                                   (kthread_func)vfs_fat32_control_entry,
                                   "vfs_fat32_ctrl",
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/fat32] spawn control failed: %d\n", (int)err);
                return;
        }

        linux_init_vfs_service_mark_done(&vfs_fat32_server_done);
}

error_t vfs_fat32_ut_inject(u32 opcode, const char *fmt, ...)
{
        va_list ap;
        error_t e;

        if (!fmt || !vfs_fat32_fsm.data_thr)
                return -E_IN_PARAM;
        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(&vfs_fat32_fsm, opcode, fmt, ap);
        va_end(ap);
        return e;
}

DEFINE_INIT_LEVEL(vfs_backend_fat32_init, 5);
