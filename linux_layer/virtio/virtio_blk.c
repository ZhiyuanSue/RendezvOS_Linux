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

typedef struct virtio_blk_dev {
        struct virtio_device *vdev;
        struct virtqueue *vq;
        struct virtio_vq_waiter waiter;
        u64 capacity;
        bool ready;
        /*
         * Depth-1 device contract: set by submit, cleared on the
         * try_complete that harvests the request. A submit while set is a
         * caller ordering bug (or a wedged device after a timed-out sync
         * xfer — then we stay latched so no second request races the DMA).
         */
        bool inflight;
        void (*comp_notify)(void *arg);
        void *comp_notify_arg;
} virtio_blk_dev_t;

static virtio_blk_dev_t g_blk[VIRTIO_BLK_DEV_MAX];
static u32 g_blk_count;
static bool g_blk_probe_done;

static virtio_blk_dev_t *virtio_blk_slot(u32 dev)
{
        if (dev >= g_blk_count || !g_blk[dev].ready)
                return NULL;
        return &g_blk[dev];
}

u32 virtio_blk_count(void)
{
        return g_blk_count;
}

bool virtio_blk_present_dev(u32 dev)
{
        return virtio_blk_slot(dev) != NULL;
}

bool virtio_blk_present(void)
{
        return virtio_blk_present_dev(0);
}

u64 virtio_blk_capacity_sectors_dev(u32 dev)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);

        return b ? b->capacity : 0;
}

u64 virtio_blk_capacity_sectors(void)
{
        return virtio_blk_capacity_sectors_dev(0);
}

void virtio_blk_set_completion_notify_dev(u32 dev, void (*fn)(void *arg),
                                          void *arg)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);

        if (!b)
                return;
        b->comp_notify = fn;
        b->comp_notify_arg = arg;
}

void virtio_blk_set_completion_notify(void (*fn)(void *arg), void *arg)
{
        virtio_blk_set_completion_notify_dev(0, fn, arg);
}

void virtio_blk_enable_irq_completion_dev(u32 dev)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);

        if (!b || !b->vq)
                return;
        virtio_vq_waiter_arm_irq(&b->waiter, b->vq);
}

void virtio_blk_enable_irq_completion(void)
{
        virtio_blk_enable_irq_completion_dev(0);
}

error_t virtio_blk_submit_dev(u32 dev, u32 type, u64 sector, void *buf,
                              u32 nsectors, void **cookie_out)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);
        struct allocator *alloc;
        struct virtio_blk_dma_req *req;
        void *addrs[3];
        u32 lens[3];
        i32 head;

        if (!cookie_out)
                return -E_IN_PARAM;
        *cookie_out = NULL;

        if (!b || !buf || nsectors == 0)
                return -E_IN_PARAM;
        /* sector + nsectors can u64-wrap; compare against the remainder. */
        if (sector >= b->capacity || nsectors > b->capacity - sector)
                return -E_IN_PARAM;
        if (b->inflight) {
                pr_error("[virtio-blk] vd%u submit while in flight\n", dev);
                return -E_RENDEZVOS;
        }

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
                head = virtqueue_add(b->vq, addrs, lens, 1, 2, req);
        else
                head = virtqueue_add(b->vq, addrs, lens, 2, 1, req);
        if (head < 0) {
                alloc->m_free(alloc, req);
                return head;
        }

        /*
         * No kick here: the caller must publish its "waiting for IRQ"
         * state *before* the device can complete, or the completion
         * interrupt lands while the state machine still thinks nothing is
         * outstanding and gets dropped. Caller orders: submit → publish
         * state → virtio_blk_kick_dev().
         */
        b->inflight = true;
        *cookie_out = req;
        return REND_SUCCESS;
}

void virtio_blk_kick_dev(u32 dev)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);

        if (!b || !b->vq)
                return;
        virtqueue_kick(b->vq);
}

error_t virtio_blk_submit(u32 type, u64 sector, void *buf, u32 nsectors,
                          void **cookie_out)
{
        return virtio_blk_submit_dev(0, type, sector, buf, nsectors, cookie_out);
}

error_t virtio_blk_try_complete_dev(u32 dev, void **cookie_out, u32 *len_out)
{
        virtio_blk_dev_t *b = virtio_blk_slot(dev);
        void *cookie;

        if (!cookie_out || !b || !b->vq)
                return -E_IN_PARAM;

        cookie = virtqueue_get_buf(b->vq, len_out);
        if (!cookie)
                return -E_REND_AGAIN;
        b->inflight = false;
        *cookie_out = cookie;
        return REND_SUCCESS;
}

error_t virtio_blk_try_complete(void **cookie_out, u32 *len_out)
{
        return virtio_blk_try_complete_dev(0, cookie_out, len_out);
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

static error_t virtio_blk_xfer_dev(u32 dev, u32 type, u64 sector, void *buf,
                                   u32 nsectors)
{
        void *cookie = NULL;
        u32 len = 0;
        error_t err;
        unsigned spins = 0;
        const unsigned spin_limit = 10000000u;

        err = virtio_blk_submit_dev(dev, type, sector, buf, nsectors, &cookie);
        if (err != REND_SUCCESS)
                return err;
        virtio_blk_kick_dev(dev);

        /* Boot/smoke: NO_INTERRUPT; poll used ring (no blkdev FSM yet). */
        for (;;) {
                err = virtio_blk_try_complete_dev(dev, &cookie, &len);
                if (err == REND_SUCCESS)
                        break;
                if (++spins > spin_limit) {
                        /*
                         * Timeout containment: the request may still be
                         * live in the ring — do NOT free the req or clear
                         * inflight (freeing would let the device DMA into
                         * recycled memory, and a follow-up submit would
                         * race it). Leave the device latched so submits
                         * keep failing; caller surfaces the I/O error.
                         */
                        pr_error("[virtio-blk] sync xfer poll timeout\n");
                        return -E_RENDEZVOS;
                }
                if ((spins & 0xffu) == 0u)
                        schedule(percpu(core_tm));
        }
        (void)len;
        return virtio_blk_finish(cookie);
}

error_t virtio_blk_read_sectors_dev(u32 dev, u64 sector, void *buf,
                                    u32 nsectors)
{
        return virtio_blk_xfer_dev(dev, VIRTIO_BLK_T_IN, sector, buf, nsectors);
}

error_t virtio_blk_write_sectors_dev(u32 dev, u64 sector, const void *buf,
                                     u32 nsectors)
{
        return virtio_blk_xfer_dev(
                dev, VIRTIO_BLK_T_OUT, sector, (void *)buf, nsectors);
}

error_t virtio_blk_read_sectors(u64 sector, void *buf, u32 nsectors)
{
        return virtio_blk_read_sectors_dev(0, sector, buf, nsectors);
}

error_t virtio_blk_write_sectors(u64 sector, const void *buf, u32 nsectors)
{
        return virtio_blk_write_sectors_dev(0, sector, buf, nsectors);
}

static void virtio_blk_isr_dev(u32 dev)
{
        virtio_blk_dev_t *b;

        if (dev >= VIRTIO_BLK_DEV_MAX)
                return;
        b = &g_blk[dev];
        if (b->comp_notify) {
                if (b->vdev && b->vdev->ops && b->vdev->ops->ack_irq)
                        b->vdev->ops->ack_irq(b->vdev);
                b->comp_notify(b->comp_notify_arg);
                return;
        }
        virtio_vq_isr_ack_wake(b->vdev, &b->waiter);
}

static void virtio_blk_isr0(struct trap_frame *tf)
{
        (void)tf;
        virtio_blk_isr_dev(0);
}

static void virtio_blk_isr1(struct trap_frame *tf)
{
        (void)tf;
        virtio_blk_isr_dev(1);
}

static error_t virtio_blk_bind(u32 dev, struct virtio_device *vdev)
{
        virtio_blk_dev_t *b = &g_blk[dev];
        u64 want;
        error_t err;
        void (*isr)(struct trap_frame *tf);

        virtio_device_reset(vdev);
        if (virtio_add_status(vdev, VIRTIO_STATUS_ACKNOWLEDGE) != REND_SUCCESS)
                return -E_RENDEZVOS;
        if (virtio_add_status(vdev, VIRTIO_STATUS_DRIVER) != REND_SUCCESS)
                return -E_RENDEZVOS;

        want = (1ull << VIRTIO_F_VERSION_1);
        err = virtio_finalize_features(vdev, want);
        if (err != REND_SUCCESS)
                goto fail;

        err = vdev->ops->setup_vq(vdev, 0, &b->vq);
        if (err != REND_SUCCESS)
                goto fail;
        vdev->vqs[0] = b->vq;

        b->capacity = vdev->ops->read64(vdev, 0);
        if (!b->capacity) {
                pr_error("[virtio-blk] zero capacity\n");
                err = -E_RENDEZVOS;
                goto fail_vq;
        }

        if (virtio_add_status(vdev, VIRTIO_STATUS_DRIVER_OK) != REND_SUCCESS) {
                err = -E_RENDEZVOS;
                goto fail_vq;
        }

        b->vdev = vdev;
        (void)virtio_vq_waiter_init(&b->waiter,
                                    VIRTIO_BLK_WAIT_SERVICE_ID + dev);

        /*
         * Bind IRQ early; leave NO_INTERRUPT until blkdev registers notify
         * and calls virtio_blk_enable_irq_completion(). Smoke uses poll.
         */
        isr = (dev == 0) ? virtio_blk_isr0 : virtio_blk_isr1;
        (void)virtio_request_irq(vdev, isr);

        b->ready = true;
        if (dev >= g_blk_count)
                g_blk_count = dev + 1;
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
                err = virtio_blk_read_sectors_dev(dev, 0, buf, 1);
                alloc->m_free(alloc, buf);
                if (err != REND_SUCCESS) {
                        pr_error("[virtio-blk] bind smoke read failed (%d)\n",
                                 (int)err);
                        goto fail_ready;
                }
        }
        pr_info("[virtio-blk] vd%u ready sectors=%llu\n",
                dev,
                (unsigned long long)b->capacity);
        return REND_SUCCESS;

fail_ready:
        b->ready = false;
        b->vdev = NULL;
        if (g_blk_count == dev + 1)
                g_blk_count = dev;
fail_vq:
        if (b->vq) {
                vdev->ops->del_vq(vdev, b->vq);
                b->vq = NULL;
        }
fail:
        virtio_add_status(vdev, VIRTIO_STATUS_FAILED);
        return err;
}

error_t virtio_blk_probe(void)
{
        u32 i;
        error_t last = -E_RENDEZVOS;

        if (g_blk_count)
                return REND_SUCCESS;

        for (i = 0; i < VIRTIO_BLK_DEV_MAX; i++) {
                struct virtio_device *vdev = NULL;
                error_t err;

                err = virtio_pci_probe_nth(VIRTIO_ID_BLOCK, i, &vdev);
                if (err != REND_SUCCESS)
                        err = virtio_mmio_probe_nth(VIRTIO_ID_BLOCK, i, &vdev);
                if (err != REND_SUCCESS) {
                        last = err;
                        break;
                }
                err = virtio_blk_bind(i, vdev);
                if (err != REND_SUCCESS) {
                        last = err;
                        break;
                }
        }
        return g_blk_count ? REND_SUCCESS : last;
}

static void virtio_blk_initcall(void)
{
        if (!linux_init_bsp_once(&g_blk_probe_done))
                return;
        (void)virtio_blk_probe();
        linux_init_bsp_mark_done(&g_blk_probe_done);
}

DEFINE_INIT_LEVEL(virtio_blk_initcall, 4);
