#include <linux_compat/virtio/virtio.h>
#include <linux_compat/virtio/virtqueue.h>
#include <linux_compat/virtio/virtio_mb.h>

#include <common/mm.h>
#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>

#if defined(_AARCH64_)

#include <rendezvos/device/device.h>

/* Register offsets (virtio-mmio). Magic *value* is separate — not an offset. */
#define VIRTIO_MMIO_MAGIC         0x000u
#define VIRTIO_MMIO_MAGIC_VALUE   0x74726976u /* little-endian "virt" */
#define VIRTIO_MMIO_VERSION       0x004u
#define VIRTIO_MMIO_DEVICE_ID     0x008u
#define VIRTIO_MMIO_VENDOR_ID     0x00cu
#define VIRTIO_MMIO_DEVICE_FEATURES 0x010u
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014u
#define VIRTIO_MMIO_DRIVER_FEATURES 0x020u
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024u
/* Legacy (transport version 1) only — overlap modern QueueReady region. */
#define VIRTIO_MMIO_GUEST_PAGE_SIZE 0x028u
#define VIRTIO_MMIO_QUEUE_SEL     0x030u
#define VIRTIO_MMIO_QUEUE_NUM_MAX 0x034u
#define VIRTIO_MMIO_QUEUE_NUM     0x038u
#define VIRTIO_MMIO_QUEUE_ALIGN   0x03cu
#define VIRTIO_MMIO_QUEUE_PFN     0x040u
/* Modern (transport version ≥ 2). */
#define VIRTIO_MMIO_QUEUE_READY   0x044u
#define VIRTIO_MMIO_QUEUE_NOTIFY  0x050u
#define VIRTIO_MMIO_INTERRUPT_STATUS 0x060u
#define VIRTIO_MMIO_INTERRUPT_ACK 0x064u
#define VIRTIO_MMIO_STATUS        0x070u
#define VIRTIO_MMIO_QUEUE_DESC_LOW  0x080u
#define VIRTIO_MMIO_QUEUE_DESC_HIGH 0x084u
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW 0x090u
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH 0x094u
#define VIRTIO_MMIO_QUEUE_USED_LOW  0x0a0u
#define VIRTIO_MMIO_QUEUE_USED_HIGH 0x0a4u
#define VIRTIO_MMIO_CONFIG        0x100u

struct virtio_mmio_priv {
        volatile u32 *base;
        paddr phys;
        u64 len;
        u32 version; /* 1 = legacy QueuePFN; ≥2 = modern split rings */
};

static struct virtio_device g_mmio_vdev[VIRTIO_TRANSPORT_SLOT_MAX];
static struct virtio_mmio_priv g_mmio_priv[VIRTIO_TRANSPORT_SLOT_MAX];
static struct virtqueue *g_mmio_vqs[VIRTIO_TRANSPORT_SLOT_MAX][1];
static bool g_mmio_slot_used[VIRTIO_TRANSPORT_SLOT_MAX];

static u32 mmio_readl(struct virtio_mmio_priv *p, u32 off)
{
        return p->base[off / 4];
}

static void mmio_writel(struct virtio_mmio_priv *p, u32 off, u32 val)
{
        p->base[off / 4] = val;
}

static u8 mmio_get_status(struct virtio_device *vdev)
{
        return (u8)mmio_readl(vdev->priv, VIRTIO_MMIO_STATUS);
}

static void mmio_set_status(struct virtio_device *vdev, u8 status)
{
        mmio_writel(vdev->priv, VIRTIO_MMIO_STATUS, status);
}

static void mmio_reset(struct virtio_device *vdev)
{
        mmio_writel(vdev->priv, VIRTIO_MMIO_STATUS, 0);
        while (mmio_readl(vdev->priv, VIRTIO_MMIO_STATUS))
                ;
}

static u64 mmio_get_features(struct virtio_device *vdev)
{
        struct virtio_mmio_priv *p = vdev->priv;
        u64 f;

        mmio_writel(p, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
        f = mmio_readl(p, VIRTIO_MMIO_DEVICE_FEATURES);
        mmio_writel(p, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        f |= ((u64)mmio_readl(p, VIRTIO_MMIO_DEVICE_FEATURES)) << 32;
        return f;
}

static void mmio_set_features(struct virtio_device *vdev, u64 features)
{
        struct virtio_mmio_priv *p = vdev->priv;

        mmio_writel(p, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
        mmio_writel(p, VIRTIO_MMIO_DRIVER_FEATURES, (u32)features);
        mmio_writel(p, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        mmio_writel(p, VIRTIO_MMIO_DRIVER_FEATURES, (u32)(features >> 32));
}

static u8 mmio_cfg_r8(struct virtio_device *vdev, u64 offset)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        return cfg[offset];
}

static u16 mmio_cfg_r16(struct virtio_device *vdev, u64 offset)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        return *(volatile u16 *)(cfg + offset);
}

static u32 mmio_cfg_r32(struct virtio_device *vdev, u64 offset)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        return *(volatile u32 *)(cfg + offset);
}

static u64 mmio_cfg_r64(struct virtio_device *vdev, u64 offset)
{
        return mmio_cfg_r32(vdev, offset)
               | ((u64)mmio_cfg_r32(vdev, offset + 4) << 32);
}

static void mmio_cfg_w8(struct virtio_device *vdev, u64 offset, u8 val)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        cfg[offset] = val;
}

static void mmio_cfg_w16(struct virtio_device *vdev, u64 offset, u16 val)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        *(volatile u16 *)(cfg + offset) = val;
}

static void mmio_cfg_w32(struct virtio_device *vdev, u64 offset, u32 val)
{
        struct virtio_mmio_priv *p = vdev->priv;
        volatile u8 *cfg = (volatile u8 *)p->base + VIRTIO_MMIO_CONFIG;

        *(volatile u32 *)(cfg + offset) = val;
}

static void mmio_notify(struct virtqueue *vq)
{
        mmio_writel(vq->vdev->priv, VIRTIO_MMIO_QUEUE_NOTIFY, vq->index);
}

static error_t mmio_setup_vq(struct virtio_device *vdev, u16 index,
                             struct virtqueue **vq_out)
{
        struct virtio_mmio_priv *p = vdev->priv;
        u16 qsz;
        struct virtqueue *vq;
        error_t err;
        paddr d, a, u;

        mmio_writel(p, VIRTIO_MMIO_QUEUE_SEL, index);
        qsz = (u16)mmio_readl(p, VIRTIO_MMIO_QUEUE_NUM_MAX);
        if (!qsz)
                return -E_RENDEZVOS;
        if (qsz > 256)
                qsz = 256;
        while (qsz & (qsz - 1))
                qsz--;
        if (qsz < 2)
                return -E_RENDEZVOS;

        err = virtqueue_create(vdev, index, qsz, &vq);
        if (err != REND_SUCCESS)
                return err;

        mmio_writel(p, VIRTIO_MMIO_QUEUE_SEL, index);
        mmio_writel(p, VIRTIO_MMIO_QUEUE_NUM, qsz);

        if (p->version == 1) {
                /* Legacy: one contiguous vring; notify via QueuePFN. */
                if (vq->queue_mem_phys & (PAGE_SIZE - 1ull)) {
                        pr_error("[virtio-mmio] legacy queue not page-aligned\n");
                        virtqueue_destroy(vq);
                        return -E_RENDEZVOS;
                }
                mmio_writel(p, VIRTIO_MMIO_GUEST_PAGE_SIZE, (u32)PAGE_SIZE);
                mmio_writel(p, VIRTIO_MMIO_QUEUE_ALIGN, (u32)PAGE_SIZE);
                virtio_wmb();
                mmio_writel(p, VIRTIO_MMIO_QUEUE_PFN,
                            (u32)(vq->queue_mem_phys / PAGE_SIZE));
        } else {
                d = virtqueue_desc_phys(vq);
                a = virtqueue_avail_phys(vq);
                u = virtqueue_used_phys(vq);

                mmio_writel(p, VIRTIO_MMIO_QUEUE_DESC_LOW, (u32)d);
                mmio_writel(p, VIRTIO_MMIO_QUEUE_DESC_HIGH, (u32)(d >> 32));
                mmio_writel(p, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (u32)a);
                mmio_writel(p, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (u32)(a >> 32));
                mmio_writel(p, VIRTIO_MMIO_QUEUE_USED_LOW, (u32)u);
                mmio_writel(p, VIRTIO_MMIO_QUEUE_USED_HIGH, (u32)(u >> 32));
                virtio_wmb();
                mmio_writel(p, VIRTIO_MMIO_QUEUE_READY, 1);
        }

        *vq_out = vq;
        return REND_SUCCESS;
}

static void mmio_del_vq(struct virtio_device *vdev, struct virtqueue *vq)
{
        struct virtio_mmio_priv *p;

        if (!vq)
                return;
        p = vdev->priv;
        mmio_writel(p, VIRTIO_MMIO_QUEUE_SEL, vq->index);
        if (p->version == 1)
                mmio_writel(p, VIRTIO_MMIO_QUEUE_PFN, 0);
        else
                mmio_writel(p, VIRTIO_MMIO_QUEUE_READY, 0);
        virtqueue_destroy(vq);
}

static void mmio_ack_irq(struct virtio_device *vdev)
{
        struct virtio_mmio_priv *p = vdev->priv;
        u32 st;

        st = mmio_readl(p, VIRTIO_MMIO_INTERRUPT_STATUS);
        if (st)
                mmio_writel(p, VIRTIO_MMIO_INTERRUPT_ACK, st);
}

static const struct virtio_config_ops virtio_mmio_ops = {
        .read8 = mmio_cfg_r8,
        .read16 = mmio_cfg_r16,
        .read32 = mmio_cfg_r32,
        .read64 = mmio_cfg_r64,
        .write8 = mmio_cfg_w8,
        .write16 = mmio_cfg_w16,
        .write32 = mmio_cfg_w32,
        .get_status = mmio_get_status,
        .set_status = mmio_set_status,
        .reset = mmio_reset,
        .get_features = mmio_get_features,
        .set_features = mmio_set_features,
        .setup_vq = mmio_setup_vq,
        .del_vq = mmio_del_vq,
        .notify = mmio_notify,
        .ack_irq = mmio_ack_irq,
};

/*
 * QEMU virt assigns virtio-mmio from the high end: first -device gets the
 * highest address. DTB and device_find_matching walk low address first, so
 * bind by descending MMIO phys to keep QEMU attach order (vd0, vd1, ...).
 */
#define VIRTIO_MMIO_CAND_MAX 32u

struct mmio_cand {
        struct device_node *dev;
        paddr phys;
        u32 version;
        bool prep;
};

static void mmio_cand_unprep(struct mmio_cand *c, u32 n, struct device_node *keep)
{
        u32 i;

        for (i = 0; i < n; i++) {
                if (c[i].prep && c[i].dev != keep) {
                        (void)device_unprepare(c[i].dev);
                        c[i].prep = false;
                }
        }
}

static void mmio_cand_sort_desc(struct mmio_cand *c, u32 n)
{
        u32 i, j;

        for (i = 1; i < n; i++) {
                struct mmio_cand t = c[i];

                j = i;
                while (j > 0 && c[j - 1].phys < t.phys) {
                        c[j] = c[j - 1];
                        j--;
                }
                c[j] = t;
        }
}

static bool mmio_node_is_id(struct device_node *dev, u32 virtio_device_id,
                            paddr *phys_out, u32 *version_out,
                            volatile u32 **base_out, u64 *len_out)
{
        struct virtio_mmio_priv tmp;
        struct dev_mmio *mmio;
        u32 magic, version, devid;

        if (device_prepare(dev, 0) != REND_SUCCESS)
                return false;
        mmio = device_get_mmio(dev, 0);
        if (!mmio) {
                (void)device_unprepare(dev);
                return false;
        }
        memset(&tmp, 0, sizeof(tmp));
        tmp.base = (volatile u32 *)mmio->vaddr;
        tmp.phys = mmio->paddr;
        tmp.len = mmio->len;
        magic = mmio_readl(&tmp, VIRTIO_MMIO_MAGIC);
        version = mmio_readl(&tmp, VIRTIO_MMIO_VERSION);
        devid = mmio_readl(&tmp, VIRTIO_MMIO_DEVICE_ID);
        /* Empty: id 0. v1 legacy PFN + v2 split rings. */
        if (magic != VIRTIO_MMIO_MAGIC_VALUE || devid == 0
            || devid != virtio_device_id || version < 1 || version > 2) {
                (void)device_unprepare(dev);
                return false;
        }
        if (phys_out)
                *phys_out = mmio->paddr;
        if (version_out)
                *version_out = version;
        if (base_out)
                *base_out = tmp.base;
        if (len_out)
                *len_out = mmio->len;
        return true;
}

error_t virtio_mmio_probe_nth(u32 virtio_device_id, u32 nth,
                              struct virtio_device **vdev_out)
{
        static const struct device_match matches[] = {
                { .type = DEVICE_MATCH_DT_COMPAT, .str = "virtio,mmio" },
                { .type = DEVICE_MATCH_END },
        };
        struct mmio_cand cand[VIRTIO_MMIO_CAND_MAX];
        struct device_node *dev = NULL;
        struct dev_mmio *mmio;
        paddr phys;
        u32 n = 0;
        u32 i;

        if (!vdev_out || virtio_device_id == 0
            || nth >= VIRTIO_TRANSPORT_SLOT_MAX)
                return -E_IN_PARAM;

        if (g_mmio_slot_used[nth]
            && g_mmio_vdev[nth].device_id == virtio_device_id) {
                *vdev_out = &g_mmio_vdev[nth];
                return REND_SUCCESS;
        }

        memset(cand, 0, sizeof(cand));
        for (dev = device_find_matching(NULL, matches, NULL); dev;
             dev = device_find_matching(dev, matches, NULL)) {
                u32 slot;
                bool owned = false;

                if (n >= VIRTIO_MMIO_CAND_MAX)
                        break;
                for (slot = 0; slot < VIRTIO_TRANSPORT_SLOT_MAX; slot++) {
                        if (g_mmio_slot_used[slot]
                            && g_mmio_vdev[slot].dev == dev) {
                                owned = true;
                                break;
                        }
                }
                if (owned) {
                        /*
                         * Already bound. Count it only when the bound
                         * device matches the requested id; a different-type
                         * device (say blk bound by a net probe) must be
                         * skipped — never re-prep another driver's device.
                         */
                        if (g_mmio_vdev[slot].device_id
                            != virtio_device_id) {
                                continue;
                        }
                        cand[n].dev = dev;
                        cand[n].phys = g_mmio_priv[slot].phys;
                        cand[n].version = g_mmio_priv[slot].version;
                        cand[n].prep = false;
                        n++;
                        continue;
                }
                if (!mmio_node_is_id(dev, virtio_device_id, &phys,
                                     &cand[n].version, NULL, NULL))
                        continue;
                cand[n].dev = dev;
                cand[n].phys = phys;
                cand[n].prep = true;
                n++;
        }
        mmio_cand_sort_desc(cand, n);
        if (nth >= n) {
                mmio_cand_unprep(cand, n, NULL);
                return -E_RENDEZVOS;
        }

        for (i = 0; i < VIRTIO_TRANSPORT_SLOT_MAX; i++) {
                if (g_mmio_slot_used[i] && g_mmio_vdev[i].dev == cand[nth].dev) {
                        mmio_cand_unprep(cand, n, NULL);
                        *vdev_out = &g_mmio_vdev[i];
                        return REND_SUCCESS;
                }
        }

        mmio_cand_unprep(cand, n, cand[nth].dev);
        if (!cand[nth].prep) {
                return -E_RENDEZVOS;
        }
        if (g_mmio_slot_used[nth]) {
                /*
                 * Slot nth is held by a different device type (same-type
                 * re-probe was answered above). Overwriting would yank a
                 * live vdev from its driver — refuse instead.
                 */
                pr_error("[virtio-mmio] slot %u held by id %u, cannot bind id %u\n",
                         nth,
                         g_mmio_vdev[nth].device_id,
                         virtio_device_id);
                if (cand[nth].prep) {
                        (void)device_unprepare(cand[nth].dev);
                }
                return -E_RENDEZVOS;
        }
        mmio = device_get_mmio(cand[nth].dev, 0);
        if (!mmio) {
                (void)device_unprepare(cand[nth].dev);
                return -E_RENDEZVOS;
        }

        memset(&g_mmio_priv[nth], 0, sizeof(g_mmio_priv[nth]));
        g_mmio_priv[nth].base = (volatile u32 *)mmio->vaddr;
        g_mmio_priv[nth].phys = mmio->paddr;
        g_mmio_priv[nth].len = mmio->len;
        g_mmio_priv[nth].version = cand[nth].version;

        memset(&g_mmio_vdev[nth], 0, sizeof(g_mmio_vdev[nth]));
        g_mmio_vdev[nth].priv = &g_mmio_priv[nth];
        g_mmio_vdev[nth].dev = cand[nth].dev;
        g_mmio_vdev[nth].ops = &virtio_mmio_ops;
        g_mmio_vdev[nth].device_id = virtio_device_id;
        g_mmio_vdev[nth].vqs = g_mmio_vqs[nth];
        g_mmio_vdev[nth].num_vqs = 1;
        g_mmio_vdev[nth].irq_local = IRQ_LOCAL_ID_INVALID;
        g_mmio_vdev[nth].irq_cpu = CPU_ID_INVALID;
        g_mmio_slot_used[nth] = true;
        *vdev_out = &g_mmio_vdev[nth];
        return REND_SUCCESS;
}

error_t virtio_mmio_probe(u32 virtio_device_id, struct virtio_device **vdev_out)
{
        return virtio_mmio_probe_nth(virtio_device_id, 0, vdev_out);
}

#else /* !_AARCH64_ */

error_t virtio_mmio_probe_nth(u32 virtio_device_id, u32 nth,
                              struct virtio_device **vdev_out)
{
        (void)virtio_device_id;
        (void)nth;
        (void)vdev_out;
        return -E_RENDEZVOS;
}

error_t virtio_mmio_probe(u32 virtio_device_id, struct virtio_device **vdev_out)
{
        return virtio_mmio_probe_nth(virtio_device_id, 0, vdev_out);
}

#endif
