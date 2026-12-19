#include "vfs_backend.h"

#include "fat32_rofs.h"
#include "vfs_backend_ipc.h"

#include <common/atomic.h>
#include <common/mm.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/blkdev_fsm.h>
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
#include <rendezvos/mm/page_slice.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/initcall.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/task/thread_loader.h>

/*
 * Blkdev FSM leaf — doc/linux_compat/protocols/BLKDEV_FSM.md
 * One instance per virtio disk. Control forwards listen → data inbox.
 */

extern struct Port_Table *global_port_table;

#define VFS_BLKDEV_PSEUDO_SIZE (64u * 1024u)

typedef struct blk_job {
        struct blk_job *next;
        char reply[PORT_NAME_LEN_MAX];
        u64 offset;
        u64 len;
        u64 done;
        void *buf;
        bool is_write;
        u64 sector;
        u64 in_sec;
        u64 chunk;
        bool rmw_after_read;
        void *vq_cookie;
} blk_job_t;

typedef struct blk_inst {
        u32 idx;
        char listen[PORT_NAME_LEN_MAX];
        struct page_slice *slice;
        u32 service_id;
        Thread_Base *control_ptr;
        Thread_Base *data_ptr;
        bool started;
        bool use_virtio;
        volatile bool serving_flag;
        ipc_fsm_server_t fsm;
        volatile blk_fsm_state_t st;
        blk_job_t *active;
        blk_job_t *pending_head;
        blk_job_t *pending_tail;
        u8 *bounce;
        unsigned wait_irq_idle;
        volatile u64 irq_posted;
        /* Telemetry: ISR-context increments — must be atomic. */
        atomic64_t irq_dropped;
        fsm_hang_timeout_t hang;
} blk_inst_t;

static blk_inst_t g_blk[VFS_DISK_MAX];
static bool vfs_blkdev_server_done;

bool vfs_blkdev_serving_dev(u32 dev)
{
        if (dev >= VFS_DISK_MAX) {
                return false;
        }
        return g_blk[dev].serving_flag;
}

bool vfs_blkdev_serving(void)
{
        return vfs_blkdev_serving_dev(0);
}

static void blk_arm_wait_irq_hang(blk_inst_t *b)
{
        Thread_Base *data = b->fsm.data_thr;

        if (!data)
                data = get_cpu_current_thread();
        (void)fsm_hang_timeout_arm(&b->hang, data, "blk WAIT_IRQ", 0);
}

static error_t vfs_blkdev_ensure_slice(blk_inst_t *b)
{
        struct allocator *alloc;
        u64 pgoff;
        u64 pages;
        error_t err;

        if (b->slice)
                return REND_SUCCESS;

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc)
                return -E_REND_NO_MEM;

        b->slice = page_slice_create(0, VFS_BLKDEV_PSEUDO_SIZE);
        if (!b->slice)
                return -E_REND_NO_MEM;

        pages = PAGE_SLICE_SIZE_TO_PAGE_COUNT(VFS_BLKDEV_PSEUDO_SIZE);
        for (pgoff = 0; pgoff < pages; pgoff++) {
                vaddr page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);

                if (!page) {
                        page_slice_destroy(&b->slice);
                        return -E_REND_NO_MEM;
                }
                memset((void *)page, 0, PAGE_SIZE);
                err = page_slice_insert_page(b->slice, pgoff, page, 0);
                if (err != REND_SUCCESS) {
                        alloc->m_free(alloc, (void *)page);
                        page_slice_destroy(&b->slice);
                        return err;
                }
        }
        return REND_SUCCESS;
}

static blk_job_t *blk_job_alloc(void)
{
        struct allocator *alloc = percpu(kallocator);
        blk_job_t *j;

        if (!alloc || !alloc->m_alloc)
                return NULL;
        j = alloc->m_alloc(alloc, sizeof(*j));
        if (!j)
                return NULL;
        memset(j, 0, sizeof(*j));
        return j;
}

static void blk_job_free(blk_job_t *j)
{
        struct allocator *alloc = percpu(kallocator);

        if (!j || !alloc || !alloc->m_free)
                return;
        alloc->m_free(alloc, j);
}

static void blk_pending_push(blk_inst_t *b, blk_job_t *j)
{
        j->next = NULL;
        if (!b->pending_tail) {
                b->pending_head = j;
                b->pending_tail = j;
        } else {
                b->pending_tail->next = j;
                b->pending_tail = j;
        }
}

static blk_job_t *blk_pending_pop(blk_inst_t *b)
{
        blk_job_t *j = b->pending_head;

        if (!j)
                return NULL;
        b->pending_head = j->next;
        if (!b->pending_head)
                b->pending_tail = NULL;
        j->next = NULL;
        return j;
}

static void blk_reply_caller(blk_inst_t *b, const char *rp, i64 result)
{
        if (!ipc_rpc_reply_to_caller(b->service_id,
                                     IPC_RPC_RESP_OPCODE_DEFAULT,
                                     IPC_RPC_RESP_FMT_DEFAULT,
                                     rp,
                                     result)) {
                pr_error("[VFS/blkdev] reply failed result=%lld\n",
                         (long long)result);
        }
}

static i64 blk_pseudo_rw(blk_inst_t *b, blk_job_t *j)
{
        u64 done = 0;

        if (vfs_blkdev_ensure_slice(b) != REND_SUCCESS)
                return -LINUX_ENOMEM;
        if (j->offset >= VFS_BLKDEV_PSEUDO_SIZE)
                return 0;
        if (j->len > VFS_BLKDEV_PSEUDO_SIZE - j->offset)
                j->len = VFS_BLKDEV_PSEUDO_SIZE - j->offset;

        while (done < j->len) {
                u64 off = j->offset + done;
                u64 pgoff = PAGE_SLICE_BYTE_TO_PGOFF(off);
                u64 in_page = PAGE_SLICE_IN_PAGE_OFF(off);
                struct page_slice_entry *entry;
                size_t chunk;

                entry = page_slice_lookup(b->slice, pgoff);
                if (!entry)
                        return -LINUX_EIO;
                chunk = PAGE_SIZE - (size_t)in_page;
                if (chunk > j->len - done)
                        chunk = (size_t)(j->len - done);
                if (j->is_write) {
                        memcpy((void *)(entry->kernel_virtual_address
                                        + in_page),
                               (const u8 *)j->buf + done,
                               chunk);
                } else {
                        memcpy((u8 *)j->buf + done,
                               (void *)(entry->kernel_virtual_address
                                        + in_page),
                               chunk);
                }
                done += chunk;
        }
        return (i64)done;
}

static u64 blk_virtio_size(blk_inst_t *b)
{
        return virtio_blk_capacity_sectors_dev(b->idx) * VIRTIO_BLK_SECTOR_SIZE;
}

static void blk_finish_job(blk_inst_t *b, i64 result)
{
        blk_job_t *j = b->active;

        fsm_hang_timeout_cancel(&b->hang);
        b->active = NULL;
        b->st = BLK_ST_IDLE;
        if (j) {
                fsm_tr("blk finish res=%lld\n", (long long)result);
                blk_reply_caller(b, j->reply, result);
                blk_job_free(j);
        }
}

static bool blk_submit_segment(blk_inst_t *b);

static bool blk_advance_after_dma(blk_inst_t *b)
{
        blk_job_t *j = b->active;
        error_t err;

        if (!j)
                return false;

        err = virtio_blk_finish(j->vq_cookie);
        j->vq_cookie = NULL;
        if (err != REND_SUCCESS) {
                blk_finish_job(b, -LINUX_EIO);
                return true;
        }

        if (j->rmw_after_read) {
                memcpy(b->bounce + j->in_sec,
                       (const u8 *)j->buf + j->done,
                       (size_t)j->chunk);
                j->rmw_after_read = false;
                err = virtio_blk_submit_dev(b->idx,
                                            VIRTIO_BLK_T_OUT,
                                            j->sector,
                                            b->bounce,
                                            1,
                                            &j->vq_cookie);
                if (err != REND_SUCCESS) {
                        blk_finish_job(b, -LINUX_EIO);
                        return true;
                }
                /* Publish WAIT_IRQ before kicking (see blk_submit_segment). */
                b->st = BLK_ST_RW_WAIT_IRQ;
                b->wait_irq_idle = 0;
                blk_arm_wait_irq_hang(b);
                virtio_blk_kick_dev(b->idx);
                return true;
        }

        if (!j->is_write
            && (j->in_sec != 0 || j->chunk != VIRTIO_BLK_SECTOR_SIZE)) {
                memcpy((u8 *)j->buf + j->done,
                       b->bounce + j->in_sec,
                       (size_t)j->chunk);
        }

        j->done += j->chunk;
        b->st = BLK_ST_RW_PROG;
        return blk_submit_segment(b);
}

static bool blk_try_harvest(blk_inst_t *b)
{
        blk_job_t *j = b->active;
        void *cookie = NULL;
        u32 len = 0;
        error_t err;

        if (b->st != BLK_ST_RW_WAIT_IRQ || !j)
                return false;

        err = virtio_blk_try_complete_dev(b->idx, &cookie, &len);
        (void)len;
        if (err == -E_REND_AGAIN)
                return false;
        if (err != REND_SUCCESS) {
                blk_finish_job(b, -LINUX_EIO);
                return true;
        }
        if (j->vq_cookie && cookie != j->vq_cookie) {
                pr_error("[VFS/blkdev] unexpected vq cookie\n");
                (void)virtio_blk_finish(cookie);
                blk_finish_job(b, -LINUX_EIO);
                return true;
        }
        j->vq_cookie = cookie;
        b->wait_irq_idle = 0;
        fsm_hang_timeout_cancel(&b->hang);
        fsm_tr("blk harvest ok sec=%llu done=%llu/%llu\n",
               (unsigned long long)j->sector,
               (unsigned long long)j->done,
               (unsigned long long)j->len);
        return blk_advance_after_dma(b);
}

static bool blk_submit_segment(blk_inst_t *b)
{
        blk_job_t *j = b->active;
        u64 size;
        error_t err;
        u32 type;
        void *dma_buf;

        if (!j)
                return false;

        size = blk_virtio_size(b);
        if (j->offset >= size) {
                blk_finish_job(b, 0);
                return true;
        }
        if (j->len > size - j->offset)
                j->len = size - j->offset;

        if (j->done >= j->len) {
                b->st = BLK_ST_REPLY;
                blk_finish_job(b, (i64)j->done);
                return true;
        }

        {
                u64 off = j->offset + j->done;

                j->sector = off / VIRTIO_BLK_SECTOR_SIZE;
                j->in_sec = off % VIRTIO_BLK_SECTOR_SIZE;
                j->chunk = VIRTIO_BLK_SECTOR_SIZE - j->in_sec;
                if (j->chunk > j->len - j->done)
                        j->chunk = j->len - j->done;
        }

        j->rmw_after_read = false;

        if (j->in_sec == 0 && j->chunk == VIRTIO_BLK_SECTOR_SIZE) {
                type = j->is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
                dma_buf = (u8 *)j->buf + j->done;
        } else if (j->is_write) {
                type = VIRTIO_BLK_T_IN;
                dma_buf = b->bounce;
                j->rmw_after_read = true;
        } else {
                type = VIRTIO_BLK_T_IN;
                dma_buf = b->bounce;
        }

        err = virtio_blk_submit_dev(
                b->idx, type, j->sector, dma_buf, 1, &j->vq_cookie);
        if (err != REND_SUCCESS) {
                fsm_tr("blk submit fail err=%d sec=%llu\n",
                       (int)err,
                       (unsigned long long)j->sector);
                blk_finish_job(b, -LINUX_EIO);
                return true;
        }
        b->st = BLK_ST_RW_WAIT_IRQ;
        b->wait_irq_idle = 0;
        blk_arm_wait_irq_hang(b);
        /*
         * Kick last: submit only queued the request. If we kicked before
         * st==WAIT_IRQ was published, the completion IRQ (ISR gates on
         * st==BLK_ST_WAIT_IRQ) would fire too early and be dropped, and
         * IRQ mode would silently degrade to idle-poll forever.
         */
        virtio_blk_kick_dev(b->idx);
        fsm_tr("blk WAIT_IRQ sec=%llu done=%llu/%llu wr=%d\n",
               (unsigned long long)j->sector,
               (unsigned long long)j->done,
               (unsigned long long)j->len,
               j->is_write ? 1 : 0);
        return true;
}

static void blk_start_job(blk_inst_t *b, blk_job_t *j)
{
        b->active = j;
        b->st = BLK_ST_RW_PROG;

        if (!b->use_virtio) {
                i64 r = blk_pseudo_rw(b, j);

                blk_finish_job(b, r);
                return;
        }

        if (!b->bounce) {
                struct allocator *alloc = percpu(kallocator);

                if (!alloc || !alloc->m_alloc) {
                        blk_finish_job(b, -LINUX_ENOMEM);
                        return;
                }
                b->bounce = alloc->m_alloc(alloc, VIRTIO_BLK_SECTOR_SIZE);
                if (!b->bounce) {
                        blk_finish_job(b, -LINUX_ENOMEM);
                        return;
                }
        }

        (void)blk_submit_segment(b);
}

static void blk_kick_pending(blk_inst_t *b)
{
        blk_job_t *j;

        while (b->st == BLK_ST_IDLE) {
                j = blk_pending_pop(b);
                if (!j)
                        return;
                blk_start_job(b, j);
        }
}

static blk_job_t *blk_job_from_rw(const kmsg_t *km, bool is_write,
                                  char **rp_out)
{
        blk_job_t *j;
        void *ino = NULL;
        void *buf = NULL;
        u64 off = 0;
        u64 len = 0;
        char *rp = NULL;
        error_t err;

        err = ipc_serial_decode(km->payload,
                                km->hdr.payload_len,
                                "pqqpt",
                                &ino,
                                &off,
                                &len,
                                &buf,
                                &rp);
        (void)ino;
        if (err != REND_SUCCESS || !rp || !rp[0])
                return NULL;

        j = blk_job_alloc();
        if (!j)
                return NULL;
        strncpy(j->reply, rp, sizeof(j->reply) - 1u);
        j->reply[sizeof(j->reply) - 1u] = '\0';
        j->offset = off;
        j->len = len;
        j->buf = buf;
        j->is_write = is_write;
        if (rp_out)
                *rp_out = rp;
        return j;
}

static void blk_dispatch(ipc_fsm_server_t *srv, void *ctx, Message_t *msg,
                         const kmsg_t *km)
{
        blk_inst_t *b = ctx;
        blk_job_t *j;
        char *rp = NULL;
        void *ino = NULL;
        error_t err;

        if (!b)
                return;

        (void)srv;
        (void)msg;

        if (!km)
                return;

        if (fsm_hang_timeout_is_timer_opcode(km->hdr.opcode)) {
                (void)fsm_hang_timeout_handle_kmsg(&b->hang, km);
                return;
        }

        if (b->st == BLK_ST_RW_WAIT_IRQ)
                (void)blk_try_harvest(b);

        switch (km->hdr.opcode) {
        case BLK_MSG_IRQ_DONE:
                atomic64_store(&b->irq_posted, 0);
                if (b->st != BLK_ST_RW_WAIT_IRQ) {
                        return;
                }
                fsm_tr("blk IRQ_DONE st=%d drop=%u\n",
                       (int)b->st,
                       (unsigned)b->irq_dropped.counter);
                (void)blk_try_harvest(b);
                blk_kick_pending(b);
                return;

        case BLK_MSG_READ:
        case BLK_MSG_WRITE:
                j = blk_job_from_rw(km, km->hdr.opcode == BLK_MSG_WRITE, &rp);
                if (!j) {
                        const char *trp = rp;

                        if (!trp || !trp[0])
                                trp = ipc_serial_payload_reply_port(
                                        km->payload, km->hdr.payload_len);
                        if (trp && trp[0])
                                blk_reply_caller(b, trp, -LINUX_EINVAL);
                        return;
                }
                if (b->st != BLK_ST_IDLE) {
                        fsm_tr("blk pending opc=%u st=%d\n",
                               km->hdr.opcode,
                               (int)b->st);
                        blk_pending_push(b, j);
                        return;
                }
                fsm_tr("blk start opc=%u off=%llu len=%llu\n",
                       km->hdr.opcode,
                       (unsigned long long)j->offset,
                       (unsigned long long)j->len);
                blk_start_job(b, j);
                blk_kick_pending(b);
                return;

        case BLK_MSG_FLUSH:
                err = ipc_serial_decode(
                        km->payload, km->hdr.payload_len, "pt", &ino, &rp);
                (void)ino;
                if (err != REND_SUCCESS || !rp)
                        return;
                blk_reply_caller(b, rp, 0);
                return;

        case BLK_MSG_LOOKUP:
        case BLK_MSG_TRUNC:
        default: {
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (trp && trp[0])
                        blk_reply_caller(b, trp, -LINUX_ENOSYS);
                return;
        }
        }
}

static bool blk_idle(ipc_fsm_server_t *srv, void *ctx)
{
        blk_inst_t *b = ctx;
        bool progressed;

        (void)srv;
        if (!b)
                return false;
        progressed = blk_try_harvest(b);
        if (progressed) {
                blk_kick_pending(b);
                return true;
        }
        if (b->st == BLK_ST_RW_WAIT_IRQ) {
                b->wait_irq_idle++;
                if ((b->wait_irq_idle % 200000u) == 0u) {
                        fsm_tr("blk STALL WAIT_IRQ idle=%u pending=%d\n",
                               b->wait_irq_idle,
                               b->pending_head ? 1 : 0);
                }
        }
        return false;
}

static void blk_irq_notify(void *arg)
{
        blk_inst_t *b = arg;

        if (!b)
                return;
        if (b->st != BLK_ST_RW_WAIT_IRQ) {
                atomic64_inc(&b->irq_dropped);
                return;
        }
        if (atomic64_cas(&b->irq_posted, 0, 1) != 0) {
                atomic64_inc(&b->irq_dropped);
                return;
        }
        if (ipc_fsm_post_to_data(&b->fsm, BLK_MSG_IRQ_DONE, "q", (i64)0)
            != REND_SUCCESS) {
                atomic64_store(&b->irq_posted, 0);
                atomic64_inc(&b->irq_dropped);
        }
}

static void *vfs_blkdev_data_entry(void *arg)
{
        blk_inst_t *b = arg;
        i64 reg_ret;
        unsigned spins = 0;

        if (!b)
                return NULL;

        b->fsm.data_thr = get_cpu_current_thread();
        b->use_virtio = virtio_blk_present_dev(b->idx);
        if (!b->use_virtio) {
                if (vfs_blkdev_ensure_slice(b) != REND_SUCCESS) {
                        pr_error("[VFS/blkdev] pseudo slice alloc failed\n");
                        return NULL;
                }
        }

        while (b->use_virtio && !vfs_fat32_boot_io_done_dev(b->idx)) {
                if (++spins > 10000000u) {
                        pr_error("[VFS/blkdev] wait FAT boot I/O timed out\n");
                        break;
                }
                schedule(percpu(core_tm));
        }

        reg_ret = vfs_backend_ipc_register(
                b->listen,
                VFS_BACKEND_FSTYPE_BLKDEV,
                VFS_BACKEND_CAP_READ_SOURCE | VFS_BACKEND_CAP_WRITE_SOURCE,
                0,
                b->fsm.data_thr);
        if (reg_ret < 0) {
                pr_error("[VFS/blkdev] register failed: %lld\n",
                         (long long)reg_ret);
                return NULL;
        }

        if (b->use_virtio) {
                virtio_blk_set_completion_notify_dev(
                        b->idx, blk_irq_notify, b);
                virtio_blk_enable_irq_completion_dev(b->idx);
        }

        pr_info("[VFS/blkdev] FSM data ready vd%u virtio=%d listen=%s\n",
                b->idx,
                b->use_virtio ? 1 : 0,
                b->listen);

        b->serving_flag = true;
        ipc_fsm_data_loop(&b->fsm, blk_dispatch, b, blk_idle);
        return NULL;
}

static void *vfs_blkdev_control_entry(void *arg)
{
        blk_inst_t *b = arg;
        error_t err;

        if (!b)
                return NULL;

        err = gen_thread_from_func(&b->data_ptr,
                                   vfs_blkdev_data_entry,
                                   "vfs_blkdev_data",
                                   percpu(core_tm),
                                   b);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/blkdev] spawn data failed: %d\n", (int)err);
                return NULL;
        }

        b->fsm.data_thr = b->data_ptr;
        ipc_fsm_control_forward_loop(b->listen, &b->fsm);
        return NULL;
}

static void vfs_blkdev_start_one(u32 idx)
{
        blk_inst_t *b = &g_blk[idx];
        Named_Message_Port_t *port;
        const char *listen;
        error_t err;

        if (b->started)
                return;

        listen = vfs_disk_blk_listen(idx);
        if (!listen)
                return;

        memset(b, 0, sizeof(*b));
        b->idx = idx;
        b->st = BLK_ST_IDLE;
        strncpy(b->listen, listen, sizeof(b->listen) - 1);

        port = create_named_message_port(b->listen, NULL, NULL);
        if (!port) {
                pr_error("[VFS/blkdev] create port failed\n");
                return;
        }
        err = register_named_port(global_port_table, port);
        if (err != REND_SUCCESS) {
                named_message_port_put_owner_ref(port);
                pr_error("[VFS/blkdev] register port failed: %d\n", (int)err);
                return;
        }
        named_message_port_put_owner_ref(port);
        b->service_id = port->service_id;
        ipc_fsm_server_init(&b->fsm, b->service_id);

        err = gen_thread_from_func(&b->control_ptr,
                                   vfs_blkdev_control_entry,
                                   "vfs_blkdev_ctrl",
                                   percpu(core_tm),
                                   b);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/blkdev] spawn control failed: %d\n", (int)err);
                return;
        }
        b->started = true;
}

static void vfs_backend_blkdev_init(void)
{
        u32 n;
        u32 i;

        (void)virtio_blk_probe();

        if (!global_port_table)
                return;
        if (!linux_init_vfs_service_once(&vfs_blkdev_server_done))
                return;

        n = virtio_blk_count();
        if (n == 0)
                n = 1; /* pseudo vd0 when no virtio */
        if (n > VFS_DISK_MAX)
                n = VFS_DISK_MAX;

        for (i = 0; i < n; i++)
                vfs_blkdev_start_one(i);

        linux_init_vfs_service_mark_done(&vfs_blkdev_server_done);
}

error_t vfs_blkdev_ut_inject(u32 opcode, const char *fmt, ...)
{
        va_list ap;
        error_t e;

        if (!fmt || !g_blk[0].fsm.data_thr)
                return -E_IN_PARAM;
        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(&g_blk[0].fsm, opcode, fmt, ap);
        va_end(ap);
        return e;
}

int vfs_blkdev_ut_state(void)
{
        return (int)g_blk[0].st;
}

unsigned vfs_blkdev_ut_irq_dropped(void)
{
        return (unsigned)g_blk[0].irq_dropped.counter;
}

DEFINE_INIT_LEVEL(vfs_backend_blkdev_init, 5);
