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
 * Control forwards listen → data inbox; data never blocks on virtio wait.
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
        /* Current sector segment */
        u64 sector;
        u64 in_sec;
        u64 chunk;
        bool rmw_after_read; /* partial write: bounce read done → write */
        void *vq_cookie;
} blk_job_t;

static struct page_slice *vfs_blkdev_slice;
static u32 vfs_blkdev_service_id;
static Thread_Base *vfs_blkdev_control_ptr;
static Thread_Base *vfs_blkdev_data_ptr;
static bool vfs_blkdev_server_done;
static bool vfs_blkdev_use_virtio;
static volatile bool vfs_blkdev_serving_flag;

static ipc_fsm_server_t vfs_blkdev_fsm;

bool vfs_blkdev_serving(void)
{
        return vfs_blkdev_serving_flag;
}
static volatile blk_fsm_state_t vfs_blk_st = BLK_ST_IDLE;
static blk_job_t *vfs_blk_active;
static blk_job_t *vfs_blk_pending_head;
static blk_job_t *vfs_blk_pending_tail;
static u8 *vfs_blk_bounce; /* one sector for RMW / partial read */
static unsigned vfs_blk_wait_irq_idle; /* idle polls while WAIT_IRQ */
/* ISR→data coalesce: at most one IRQ_DONE in flight (see blk_irq_notify). */
static volatile u64 vfs_blk_irq_posted;
static unsigned vfs_blk_irq_dropped; /* skipped: not WAIT_IRQ or coalesced */
static fsm_hang_timeout_t vfs_blk_hang;

static void blk_arm_wait_irq_hang(void)
{
        Thread_Base *data = vfs_blkdev_fsm.data_thr;

        if (!data)
                data = get_cpu_current_thread();
        (void)fsm_hang_timeout_arm(&vfs_blk_hang, data, "blk WAIT_IRQ", 0);
}

static error_t vfs_blkdev_ensure_slice(void)
{
        struct allocator *alloc;
        u64 pgoff;
        u64 pages;
        error_t err;

        if (vfs_blkdev_slice)
                return REND_SUCCESS;

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc)
                return -E_REND_NO_MEM;

        vfs_blkdev_slice = page_slice_create(0, VFS_BLKDEV_PSEUDO_SIZE);
        if (!vfs_blkdev_slice)
                return -E_REND_NO_MEM;

        pages = PAGE_SLICE_SIZE_TO_PAGE_COUNT(VFS_BLKDEV_PSEUDO_SIZE);
        for (pgoff = 0; pgoff < pages; pgoff++) {
                vaddr page = (vaddr)alloc->m_alloc(alloc, PAGE_SIZE);

                if (!page) {
                        page_slice_destroy(&vfs_blkdev_slice);
                        return -E_REND_NO_MEM;
                }
                memset((void *)page, 0, PAGE_SIZE);
                err = page_slice_insert_page(vfs_blkdev_slice, pgoff, page, 0);
                if (err != REND_SUCCESS) {
                        alloc->m_free(alloc, (void*)page);
                        page_slice_destroy(&vfs_blkdev_slice);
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

static void blk_pending_push(blk_job_t *j)
{
        j->next = NULL;
        if (!vfs_blk_pending_tail) {
                vfs_blk_pending_head = j;
                vfs_blk_pending_tail = j;
        } else {
                vfs_blk_pending_tail->next = j;
                vfs_blk_pending_tail = j;
        }
}

static blk_job_t *blk_pending_pop(void)
{
        blk_job_t *j = vfs_blk_pending_head;

        if (!j)
                return NULL;
        vfs_blk_pending_head = j->next;
        if (!vfs_blk_pending_head)
                vfs_blk_pending_tail = NULL;
        j->next = NULL;
        return j;
}

static void blk_reply_caller(const char *rp, i64 result)
{
        if (!ipc_rpc_reply_to_caller(vfs_blkdev_service_id,
                                     IPC_RPC_RESP_OPCODE_DEFAULT,
                                     IPC_RPC_RESP_FMT_DEFAULT,
                                     rp,
                                     result)) {
                pr_error("[VFS/blkdev] reply failed result=%lld\n",
                         (long long)result);
        }
}

static i64 blk_pseudo_rw(blk_job_t *j)
{
        u64 done = 0;

        if (vfs_blkdev_ensure_slice() != REND_SUCCESS)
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

                entry = page_slice_lookup(vfs_blkdev_slice, pgoff);
                if (!entry)
                        return -LINUX_EIO;
                chunk = PAGE_SIZE - (size_t)in_page;
                if (chunk > j->len - done)
                        chunk = (size_t)(j->len - done);
                if (j->is_write) {
                        memcpy((void *)(entry->kernel_virtual_address + in_page),
                               (const u8 *)j->buf + done,
                               chunk);
                } else {
                        memcpy((u8 *)j->buf + done,
                               (void *)(entry->kernel_virtual_address + in_page),
                               chunk);
                }
                done += chunk;
        }
        return (i64)done;
}

static u64 blk_virtio_size(void)
{
        return virtio_blk_capacity_sectors() * VIRTIO_BLK_SECTOR_SIZE;
}

static void blk_finish_job(i64 result)
{
        blk_job_t *j = vfs_blk_active;

        fsm_hang_timeout_cancel(&vfs_blk_hang);
        vfs_blk_active = NULL;
        vfs_blk_st = BLK_ST_IDLE;
        if (j) {
                fsm_tr("blk finish res=%lld\n", (long long)result);
                blk_reply_caller(j->reply, result);
                blk_job_free(j);
        }
}

static bool blk_submit_segment(void); /* forward */

static bool blk_advance_after_dma(void)
{
        blk_job_t *j = vfs_blk_active;
        error_t err;

        if (!j)
                return false;

        err = virtio_blk_finish(j->vq_cookie);
        j->vq_cookie = NULL;
        if (err != REND_SUCCESS) {
                blk_finish_job(-LINUX_EIO);
                return true;
        }

        if (j->rmw_after_read) {
                /* Bounce holds sector; patch and write back. */
                memcpy(vfs_blk_bounce + j->in_sec,
                       (const u8 *)j->buf + j->done,
                       (size_t)j->chunk);
                j->rmw_after_read = false;
                err = virtio_blk_submit(VIRTIO_BLK_T_OUT,
                                        j->sector,
                                        vfs_blk_bounce,
                                        1,
                                        &j->vq_cookie);
                if (err != REND_SUCCESS) {
                        blk_finish_job(-LINUX_EIO);
                        return true;
                }
                vfs_blk_st = BLK_ST_RW_WAIT_IRQ;
                blk_arm_wait_irq_hang();
                return true;
        }

        if (!j->is_write && (j->in_sec != 0 || j->chunk != VIRTIO_BLK_SECTOR_SIZE)) {
                memcpy((u8 *)j->buf + j->done,
                       vfs_blk_bounce + j->in_sec,
                       (size_t)j->chunk);
        }

        j->done += j->chunk;
        vfs_blk_st = BLK_ST_RW_PROG;
        return blk_submit_segment();
}

static bool blk_try_harvest(void)
{
        blk_job_t *j = vfs_blk_active;
        void *cookie = NULL;
        u32 len = 0;
        error_t err;

        if (vfs_blk_st != BLK_ST_RW_WAIT_IRQ || !j)
                return false;

        err = virtio_blk_try_complete(&cookie, &len);
        (void)len;
        if (err == -E_REND_AGAIN)
                return false;
        if (err != REND_SUCCESS) {
                blk_finish_job(-LINUX_EIO);
                return true;
        }
        if (j->vq_cookie && cookie != j->vq_cookie) {
                pr_error("[VFS/blkdev] unexpected vq cookie\n");
                (void)virtio_blk_finish(cookie);
                blk_finish_job(-LINUX_EIO);
                return true;
        }
        j->vq_cookie = cookie;
        vfs_blk_wait_irq_idle = 0;
        fsm_hang_timeout_cancel(&vfs_blk_hang);
        fsm_tr("blk harvest ok sec=%llu done=%llu/%llu\n",
               (unsigned long long)j->sector,
               (unsigned long long)j->done,
               (unsigned long long)j->len);
        return blk_advance_after_dma();
}

static bool blk_submit_segment(void)
{
        blk_job_t *j = vfs_blk_active;
        u64 size;
        error_t err;
        u32 type;
        void *dma_buf;

        if (!j)
                return false;

        size = blk_virtio_size();
        if (j->offset >= size) {
                blk_finish_job(0);
                return true;
        }
        if (j->len > size - j->offset)
                j->len = size - j->offset;

        if (j->done >= j->len) {
                vfs_blk_st = BLK_ST_REPLY;
                blk_finish_job((i64)j->done);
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
                /* RMW: read full sector into bounce first. */
                type = VIRTIO_BLK_T_IN;
                dma_buf = vfs_blk_bounce;
                j->rmw_after_read = true;
        } else {
                type = VIRTIO_BLK_T_IN;
                dma_buf = vfs_blk_bounce;
        }

        err = virtio_blk_submit(type, j->sector, dma_buf, 1, &j->vq_cookie);
        if (err != REND_SUCCESS) {
                fsm_tr("blk submit fail err=%d sec=%llu\n", (int)err,
                       (unsigned long long)j->sector);
                blk_finish_job(-LINUX_EIO);
                return true;
        }
        vfs_blk_st = BLK_ST_RW_WAIT_IRQ;
        vfs_blk_wait_irq_idle = 0;
        blk_arm_wait_irq_hang();
        fsm_tr("blk WAIT_IRQ sec=%llu done=%llu/%llu wr=%d\n",
               (unsigned long long)j->sector,
               (unsigned long long)j->done,
               (unsigned long long)j->len,
               j->is_write ? 1 : 0);
        return true;
}

static void blk_start_job(blk_job_t *j)
{
        vfs_blk_active = j;
        vfs_blk_st = BLK_ST_RW_PROG;

        if (!vfs_blkdev_use_virtio) {
                i64 r = blk_pseudo_rw(j);

                blk_finish_job(r);
                return;
        }

        if (!vfs_blk_bounce) {
                struct allocator *alloc = percpu(kallocator);

                if (!alloc || !alloc->m_alloc) {
                        blk_finish_job(-LINUX_ENOMEM);
                        return;
                }
                vfs_blk_bounce = alloc->m_alloc(alloc, VIRTIO_BLK_SECTOR_SIZE);
                if (!vfs_blk_bounce) {
                        blk_finish_job(-LINUX_ENOMEM);
                        return;
                }
        }

        (void)blk_submit_segment();
}

static void blk_kick_pending(void)
{
        blk_job_t *j;

        while (vfs_blk_st == BLK_ST_IDLE) {
                j = blk_pending_pop();
                if (!j)
                        return;
                blk_start_job(j);
        }
}

static blk_job_t *blk_job_from_rw(const kmsg_t *km, bool is_write, char **rp_out)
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
        char *rp = NULL;
        blk_job_t *j;
        void *ino = NULL;
        error_t err;

        (void)srv;
        (void)ctx;
        (void)msg;

        if (!km)
                return;

        if (fsm_hang_timeout_is_timer_opcode(km->hdr.opcode)) {
                (void)fsm_hang_timeout_handle_kmsg(&vfs_blk_hang, km);
                return;
        }

        /* Opportunistic harvest before handling a new opcode. */
        if (vfs_blk_st == BLK_ST_RW_WAIT_IRQ)
                (void)blk_try_harvest();

        switch (km->hdr.opcode) {
        case BLK_MSG_IRQ_DONE:
                /* Allow a new post once this wakeup is consumed. */
                atomic64_store(&vfs_blk_irq_posted, 0);
                if (vfs_blk_st != BLK_ST_RW_WAIT_IRQ) {
                        /* Spurious / late IRQ after finish — do not spam. */
                        return;
                }
                fsm_tr("blk IRQ_DONE st=%d drop=%u\n",
                       (int)vfs_blk_st,
                       vfs_blk_irq_dropped);
                (void)blk_try_harvest();
                blk_kick_pending();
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
                                blk_reply_caller(trp, -LINUX_EINVAL);
                        return;
                }
                if (vfs_blk_st != BLK_ST_IDLE) {
                        fsm_tr("blk pending opc=%u st=%d\n",
                               km->hdr.opcode,
                               (int)vfs_blk_st);
                        blk_pending_push(j);
                        return;
                }
                fsm_tr("blk start opc=%u off=%llu len=%llu\n",
                       km->hdr.opcode,
                       (unsigned long long)j->offset,
                       (unsigned long long)j->len);
                blk_start_job(j);
                blk_kick_pending();
                return;

        case BLK_MSG_FLUSH:
                err = ipc_serial_decode(km->payload,
                                        km->hdr.payload_len,
                                        "pt",
                                        &ino,
                                        &rp);
                (void)ino;
                if (err != REND_SUCCESS || !rp)
                        return;
                blk_reply_caller(rp, 0);
                return;

        case BLK_MSG_LOOKUP:
        case BLK_MSG_TRUNC:
        default: {
                /* Best-effort ENOSYS if a trailing 't' is present. */
                const char *trp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (trp && trp[0])
                        blk_reply_caller(trp, -LINUX_ENOSYS);
                return;
        }
        }
}

static bool blk_idle(ipc_fsm_server_t *srv, void *ctx)
{
        bool progressed;

        (void)srv;
        (void)ctx;
        progressed = blk_try_harvest();
        if (progressed) {
                blk_kick_pending();
                return true;
        }
        if (vfs_blk_st == BLK_ST_RW_WAIT_IRQ) {
                vfs_blk_wait_irq_idle++;
                /* ~every large idle streak while waiting DMA */
                if ((vfs_blk_wait_irq_idle % 200000u) == 0u) {
                        fsm_tr("blk STALL WAIT_IRQ idle=%u pending=%d\n",
                               vfs_blk_wait_irq_idle,
                               vfs_blk_pending_head ? 1 : 0);
                }
        }
        return false;
}

static void blk_irq_notify(void *arg)
{
        ipc_fsm_server_t *srv = arg;

        /*
         * Protocol: IRQ_DONE only meaningful in WAIT_IRQ. Idle harvest covers
         * the race where completion lands just as we enter WAIT_IRQ. Always
         * posting floods the data inbox (1000+ alloc/free per test under
         * virtio) and correlates with aarch64 free_message / kfree panics.
         */
        if (vfs_blk_st != BLK_ST_RW_WAIT_IRQ) {
                vfs_blk_irq_dropped++;
                return;
        }
        if (atomic64_cas(&vfs_blk_irq_posted, 0, 1) != 0) {
                vfs_blk_irq_dropped++;
                return;
        }
        if (ipc_fsm_post_to_data(srv, BLK_MSG_IRQ_DONE, "q", (i64)0)
            != REND_SUCCESS) {
                atomic64_store(&vfs_blk_irq_posted, 0);
                vfs_blk_irq_dropped++;
        }
}

static void vfs_blkdev_data_entry(void)
{
        i64 reg_ret;
        unsigned spins = 0;

        vfs_blkdev_use_virtio = virtio_blk_present();
        if (!vfs_blkdev_use_virtio) {
                if (vfs_blkdev_ensure_slice() != REND_SUCCESS) {
                        pr_error("[VFS/blkdev] pseudo slice alloc failed\n");
                        return;
                }
        }

        while (vfs_blkdev_use_virtio && !vfs_fat32_boot_io_done()) {
                if (++spins > 10000000u) {
                        pr_error("[VFS/blkdev] wait FAT boot I/O timed out\n");
                        break;
                }
                schedule(percpu(core_tm));
        }

        reg_ret = vfs_backend_ipc_register(
                VFS_BACKEND_PORT_BLKDEV,
                VFS_BACKEND_FSTYPE_BLKDEV,
                VFS_BACKEND_CAP_READ_SOURCE | VFS_BACKEND_CAP_WRITE_SOURCE,
                0);
        if (reg_ret < 0) {
                pr_error("[VFS/blkdev] register failed: %lld\n",
                         (long long)reg_ret);
                return;
        }

        if (vfs_blkdev_use_virtio) {
                virtio_blk_set_completion_notify(blk_irq_notify, &vfs_blkdev_fsm);
                virtio_blk_enable_irq_completion();
        }

        pr_info("[VFS/blkdev] FSM data ready virtio=%d\n",
                vfs_blkdev_use_virtio ? 1 : 0);

        vfs_blkdev_serving_flag = true;
        ipc_fsm_data_loop(&vfs_blkdev_fsm, blk_dispatch, NULL, blk_idle);
}

static void vfs_blkdev_control_entry(void)
{
        error_t err;

        err = gen_thread_from_func(&vfs_blkdev_data_ptr,
                                   (kthread_func)vfs_blkdev_data_entry,
                                   "vfs_blkdev_data",
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/blkdev] spawn data failed: %d\n", (int)err);
                return;
        }

        vfs_blkdev_fsm.data_thr = vfs_blkdev_data_ptr;
        ipc_fsm_control_forward_loop(VFS_BACKEND_PORT_BLKDEV, &vfs_blkdev_fsm);
}

static void vfs_backend_blkdev_init(void)
{
        Named_Message_Port_t *port;
        error_t err;

        (void)virtio_blk_probe();

        if (!global_port_table)
                return;
        if (!linux_init_vfs_service_once(&vfs_blkdev_server_done))
                return;

        port = create_named_message_port(VFS_BACKEND_PORT_BLKDEV, NULL, NULL);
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
        vfs_blkdev_service_id = port->service_id;
        ipc_fsm_server_init(&vfs_blkdev_fsm, vfs_blkdev_service_id);

        err = gen_thread_from_func(&vfs_blkdev_control_ptr,
                                   (kthread_func)vfs_blkdev_control_entry,
                                   "vfs_blkdev_ctrl",
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS/blkdev] spawn control failed: %d\n", (int)err);
                return;
        }

        linux_init_vfs_service_mark_done(&vfs_blkdev_server_done);
}

error_t vfs_blkdev_ut_inject(u32 opcode, const char *fmt, ...)
{
        va_list ap;
        error_t e;

        if (!fmt || !vfs_blkdev_fsm.data_thr)
                return -E_IN_PARAM;
        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(&vfs_blkdev_fsm, opcode, fmt, ap);
        va_end(ap);
        return e;
}

int vfs_blkdev_ut_state(void)
{
        return (int)vfs_blk_st;
}

unsigned vfs_blkdev_ut_irq_dropped(void)
{
        return vfs_blk_irq_dropped;
}

DEFINE_INIT_LEVEL(vfs_backend_blkdev_init, 5);
