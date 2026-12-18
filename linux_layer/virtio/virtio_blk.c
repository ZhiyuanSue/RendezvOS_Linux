#include <linux_compat/virtio/virtio_blk.h>
#include <linux_compat/virtio/virtio.h>
#include <linux_compat/virtio/virtqueue.h>
#include <linux_compat/virtio/virtio_mb.h>
#include <linux_compat/initcall.h>

#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/initcall.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/trap/trap.h>

/** DMA request — not on stack (device DMA + compiler). */
struct virtio_blk_dma_req {
        struct virtio_blk_req_hdr hdr;
        volatile u8 status;
} __attribute__((packed));

#define VIRTIO_BLK_WAIT_SERVICE_ID ((u32)0x56424c4bu) /* 'VBLK' */

static struct virtio_device *g_blk_vdev;
static struct virtqueue *g_blk_vq;
static struct virtio_vq_waiter g_blk_waiter;
static u64 g_blk_capacity;
static bool g_blk_ready;
static bool g_blk_probe_done;

static void (*g_comp_notify)(void *arg);
static void *g_comp_notify_arg;

bool virtio_blk_present(void)
{
        return g_blk_ready;
}

u64 virtio_blk_capacity_sectors(void)
{
        return g_blk_capacity;
}

void virtio_blk_set_completion_notify(void (*fn)(void *arg), void *arg)
{
        g_comp_notify = fn;
        g_comp_notify_arg = arg;
}

void virtio_blk_enable_irq_completion(void)
{
        if (!g_blk_vq)
                return;
        virtio_vq_waiter_arm_irq(&g_blk_waiter, g_blk_vq);
}

error_t virtio_blk_submit(u32 type, u64 sector, void *buf, u32 nsectors,
                          void **cookie_out)
{
        struct allocator *alloc;
        struct virtio_blk_dma_req *req;
        void *addrs[3];
        u32 lens[3];
        i32 head;

        if (!cookie_out)
                return -E_IN_PARAM;
        *cookie_out = NULL;

        if (!g_blk_ready || !buf || nsectors == 0)
                return -E_IN_PARAM;
        if (sector + nsectors > g_blk_capacity)
                return -E_IN_PARAM;

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc || !alloc->m_free)
                return -E_REND_NO_MEM;

        req = alloc->m_alloc(alloc, sizeof(*req));
        if (!req)
                return -E_REND_NO_MEM;
        memset(req, 0, sizeof(*req));
        req->hdr.type = type;
        req->hdr.sector = sector;
        req->status = 0xff;

        addrs[0] = &req->hdr;
        lens[0] = sizeof(req->hdr);
        addrs[1] = buf;
        lens[1] = nsectors * VIRTIO_BLK_SECTOR_SIZE;
        addrs[2] = (void *)&req->status;
        lens[2] = 1;

        if (type == VIRTIO_BLK_T_IN)
                head = virtqueue_add(g_blk_vq, addrs, lens, 1, 2, req);
        else
                head = virtqueue_add(g_blk_vq, addrs, lens, 2, 1, req);
        if (head < 0) {
                alloc->m_free(alloc, req);
                return head;
        }

        virtqueue_kick(g_blk_vq);
        *cookie_out = req;
        return REND_SUCCESS;
}

error_t virtio_blk_try_complete(void **cookie_out, u32 *len_out)
{
        void *cookie;

        if (!cookie_out || !g_blk_vq)
                return -E_IN_PARAM;

        cookie = virtqueue_get_buf(g_blk_vq, len_out);
        if (!cookie)
                return -E_REND_AGAIN;
        *cookie_out = cookie;
        return REND_SUCCESS;
}

error_t virtio_blk_finish(void *cookie)
{
        struct allocator *alloc;
        struct virtio_blk_dma_req *req = cookie;
        u8 status;

        if (!req)
                return -E_IN_PARAM;

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_free)
                return -E_REND_NO_MEM;

        virtio_rmb();
        status = req->status;
        alloc->m_free(alloc, req);

        if (status != VIRTIO_BLK_S_OK) {
                pr_error("[virtio-blk] status %u\n", status);
                return -E_RENDEZVOS;
        }
        return REND_SUCCESS;
}

static error_t virtio_blk_xfer(u32 type, u64 sector, void *buf, u32 nsectors)
{
        void *cookie = NULL;
        u32 len = 0;
        error_t err;
        unsigned spins = 0;
        const unsigned spin_limit = 10000000u;

        err = virtio_blk_submit(type, sector, buf, nsectors, &cookie);
        if (err != REND_SUCCESS)
                return err;

        /* Boot/smoke: NO_INTERRUPT; poll used ring (no blkdev FSM yet). */
        for (;;) {
                err = virtio_blk_try_complete(&cookie, &len);
                if (err == REND_SUCCESS)
                        break;
                if (++spins > spin_limit) {
                        pr_error("[virtio-blk] sync xfer poll timeout\n");
                        return -E_RENDEZVOS;
                }
                if ((spins & 0xffu) == 0u)
                        schedule(percpu(core_tm));
        }
        (void)len;
        return virtio_blk_finish(cookie);
}

error_t virtio_blk_read_sectors(u64 sector, void *buf, u32 nsectors)
{
        return virtio_blk_xfer(VIRTIO_BLK_T_IN, sector, buf, nsectors);
}

error_t virtio_blk_write_sectors(u64 sector, const void *buf, u32 nsectors)
{
        return virtio_blk_xfer(VIRTIO_BLK_T_OUT, sector, (void *)buf, nsectors);
}

static void virtio_blk_isr(struct trap_frame *tf)
{
        (void)tf;

        if (g_comp_notify) {
                if (g_blk_vdev && g_blk_vdev->ops && g_blk_vdev->ops->ack_irq)
                        g_blk_vdev->ops->ack_irq(g_blk_vdev);
                g_comp_notify(g_comp_notify_arg);
                return;
        }
        virtio_vq_isr_ack_wake(g_blk_vdev, &g_blk_waiter);
}

static error_t virtio_blk_bind(struct virtio_device *vdev)
{
        u64 want;
        error_t err;

        virtio_device_reset(vdev);
        if (virtio_add_status(vdev, VIRTIO_STATUS_ACKNOWLEDGE) != REND_SUCCESS)
                return -E_RENDEZVOS;
        if (virtio_add_status(vdev, VIRTIO_STATUS_DRIVER) != REND_SUCCESS)
                return -E_RENDEZVOS;

        want = (1ull << VIRTIO_F_VERSION_1);
        err = virtio_finalize_features(vdev, want);
        if (err != REND_SUCCESS)
                goto fail;

        err = vdev->ops->setup_vq(vdev, 0, &g_blk_vq);
        if (err != REND_SUCCESS)
                goto fail;
        vdev->vqs[0] = g_blk_vq;

        g_blk_capacity = vdev->ops->read64(vdev, 0);
        if (!g_blk_capacity) {
                pr_error("[virtio-blk] zero capacity\n");
                err = -E_RENDEZVOS;
                goto fail_vq;
        }

        if (virtio_add_status(vdev, VIRTIO_STATUS_DRIVER_OK) != REND_SUCCESS) {
                err = -E_RENDEZVOS;
                goto fail_vq;
        }

        g_blk_vdev = vdev;
        (void)virtio_vq_waiter_init(&g_blk_waiter, VIRTIO_BLK_WAIT_SERVICE_ID);

        /*
         * Bind IRQ early; leave NO_INTERRUPT until blkdev registers notify
         * and calls virtio_blk_enable_irq_completion(). Smoke uses poll.
         */
        (void)virtio_request_irq(vdev, virtio_blk_isr);

        g_blk_ready = true;
        {
                struct allocator *alloc = percpu(kallocator);
                u8 *buf;

                if (!alloc || !alloc->m_alloc || !alloc->m_free) {
                        err = -E_REND_NO_MEM;
                        goto fail_ready;
                }
                buf = alloc->m_alloc(alloc, VIRTIO_BLK_SECTOR_SIZE);
                if (!buf) {
                        err = -E_REND_NO_MEM;
                        goto fail_ready;
                }
                err = virtio_blk_read_sectors(0, buf, 1);
                alloc->m_free(alloc, buf);
                if (err != REND_SUCCESS) {
                        pr_error("[virtio-blk] bind smoke read failed (%d)\n",
                                 (int)err);
                        goto fail_ready;
                }
        }
        return REND_SUCCESS;

fail_ready:
        g_blk_ready = false;
        g_blk_vdev = NULL;
fail_vq:
        if (g_blk_vq) {
                vdev->ops->del_vq(vdev, g_blk_vq);
                g_blk_vq = NULL;
        }
fail:
        virtio_add_status(vdev, VIRTIO_STATUS_FAILED);
        return err;
}

error_t virtio_blk_probe(void)
{
        struct virtio_device *vdev = NULL;
        error_t err;

        if (g_blk_ready)
                return REND_SUCCESS;

        err = virtio_pci_probe(VIRTIO_ID_BLOCK, &vdev);
        if (err != REND_SUCCESS)
                err = virtio_mmio_probe(VIRTIO_ID_BLOCK, &vdev);
        if (err != REND_SUCCESS)
                return err;
        return virtio_blk_bind(vdev);
}

static void virtio_blk_initcall(void)
{
        if (!linux_init_bsp_once(&g_blk_probe_done))
                return;
        (void)virtio_blk_probe();
        linux_init_bsp_mark_done(&g_blk_probe_done);
}

DEFINE_INIT_LEVEL(virtio_blk_initcall, 4);
