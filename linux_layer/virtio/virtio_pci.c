#include <linux_compat/virtio/virtio.h>
#include <linux_compat/virtio/virtqueue.h>
#include <linux_compat/virtio/virtio_mb.h>

#include <common/mm.h>
#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/device/device.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>

#if defined(_X86_64_)

#include <modules/pci/pci.h>
#include <modules/pci/pci_ops.h>
#include <modules/pci/dev_tree.h>

#define VIRTIO_PCI_VENDOR 0x1AF4u
/* Modern / transitional PCI device IDs for virtio device class. */
#define VIRTIO_PCI_DEVICE_BLK_MODERN 0x1042u
#define VIRTIO_PCI_DEVICE_BLK_TRANS  0x1001u

static bool virtio_pci_ids_for(u32 virtio_id, u16 *modern, u16 *trans)
{
        switch (virtio_id) {
        case VIRTIO_ID_BLOCK:
                *modern = VIRTIO_PCI_DEVICE_BLK_MODERN;
                *trans = VIRTIO_PCI_DEVICE_BLK_TRANS;
                return true;
        default:
                return false;
        }
}

#define PCI_STATUS             0x06u
#define PCI_STATUS_CAP_LIST    0x10u
#define PCI_CAPABILITY_LIST    0x34u
#define PCI_CAP_ID_VNDR        0x09u

#define VIRTIO_PCI_CAP_COMMON_CFG 1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2u
#define VIRTIO_PCI_CAP_ISR_CFG    3u
#define VIRTIO_PCI_CAP_DEVICE_CFG 4u

struct virtio_pci_cap {
        u8 cap_vndr;
        u8 cap_next;
        u8 cap_len;
        u8 cfg_type;
        u8 bar;
        u8 id;
        u8 padding[2];
        u32 offset;
        u32 length;
} __attribute__((packed));

struct virtio_pci_notify_cap {
        struct virtio_pci_cap cap;
        u32 notify_off_multiplier;
} __attribute__((packed));

struct virtio_pci_common_cfg {
        u32 device_feature_select;
        u32 device_feature;
        u32 driver_feature_select;
        u32 driver_feature;
        u16 msix_config;
        u16 num_queues;
        u8 device_status;
        u8 config_generation;
        u16 queue_select;
        u16 queue_size;
        u16 queue_msix_vector;
        u16 queue_enable;
        u16 queue_notify_off;
        u32 queue_desc_lo;
        u32 queue_desc_hi;
        u32 queue_avail_lo;
        u32 queue_avail_hi;
        u32 queue_used_lo;
        u32 queue_used_hi;
} __attribute__((packed));

struct virtio_pci_priv {
        struct pci_node *pdev;
        volatile struct virtio_pci_common_cfg *common;
        volatile u8 *notify_base;
        u32 notify_mul;
        volatile u8 *device_cfg;
        volatile u8 *isr;
};

static struct virtio_device g_pci_vdev[VIRTIO_TRANSPORT_SLOT_MAX];
static struct virtio_pci_priv g_pci_priv[VIRTIO_TRANSPORT_SLOT_MAX];
static struct virtqueue *g_pci_vqs[VIRTIO_TRANSPORT_SLOT_MAX][1];
static bool g_pci_slot_used[VIRTIO_TRANSPORT_SLOT_MAX];

static u32 pci_cfg_read32(struct pci_node *pdev, u8 off)
{
        return pci_config_read_IO_dword(pdev->bus, pdev->device, pdev->func,
                                        off);
}

static u8 pci_cfg_read8(struct pci_node *pdev, u8 off)
{
        u32 v = pci_cfg_read32(pdev, (u8)(off & ~3u));
        return (u8)((v >> ((off & 3u) * 8u)) & 0xffu);
}

static volatile u8 *cap_map(struct virtio_pci_priv *priv,
                            const struct virtio_pci_cap *cap)
{
        struct dev_mmio *m;

        if (cap->bar >= MAX_PCI_BAR_NUMBER)
                return NULL;
        m = device_get_mmio(&priv->pdev->dev_node, cap->bar);
        if (!m || !m->vaddr)
                return NULL;
        if ((u64)cap->offset + cap->length > m->len)
                return NULL;
        return (volatile u8 *)m->vaddr + cap->offset;
}

static void pci_read_cap(struct pci_node *pdev, u8 pos,
                         struct virtio_pci_cap *cap)
{
        u32 words[4];
        unsigned i;

        for (i = 0; i < 4; i++)
                words[i] = pci_cfg_read32(pdev, (u8)(pos + i * 4));
        memcpy(cap, words, sizeof(*cap));
}

static error_t virtio_pci_find_caps(struct virtio_pci_priv *priv)
{
        struct pci_node *pdev = priv->pdev;
        u16 status;
        u8 pos;
        struct virtio_pci_cap cap;
        struct virtio_pci_notify_cap ncap;

        /* command@0x04 + status@0x06 in one dword */
        status = (u16)(pci_cfg_read32(pdev, 0x04) >> 16);
        if (!(status & PCI_STATUS_CAP_LIST))
                return -E_RENDEZVOS;

        pos = pci_cfg_read8(pdev, PCI_CAPABILITY_LIST);
        while (pos) {
                pci_read_cap(pdev, pos, &cap);
                if (cap.cap_vndr == PCI_CAP_ID_VNDR) {
                        volatile u8 *mapped;

                        mapped = cap_map(priv, &cap);
                        if (!mapped) {
                                pos = cap.cap_next;
                                continue;
                        }
                        switch (cap.cfg_type) {
                        case VIRTIO_PCI_CAP_COMMON_CFG:
                                priv->common =
                                        (volatile struct virtio_pci_common_cfg *)
                                                mapped;
                                break;
                        case VIRTIO_PCI_CAP_NOTIFY_CFG: {
                                u32 words[5];
                                unsigned i;

                                for (i = 0; i < 5; i++)
                                        words[i] = pci_cfg_read32(
                                                pdev, (u8)(pos + i * 4));
                                memcpy(&ncap, words, sizeof(ncap));
                                priv->notify_base = mapped;
                                priv->notify_mul = ncap.notify_off_multiplier;
                                break;
                        }
                        case VIRTIO_PCI_CAP_DEVICE_CFG:
                                priv->device_cfg = mapped;
                                break;
                        case VIRTIO_PCI_CAP_ISR_CFG:
                                priv->isr = mapped;
                                break;
                        default:
                                break;
                        }
                }
                pos = cap.cap_next;
        }

        if (!priv->common || !priv->notify_base || !priv->device_cfg)
                return -E_RENDEZVOS;
        return REND_SUCCESS;
}

static u8 pci_get_status(struct virtio_device *vdev)
{
        struct virtio_pci_priv *p = vdev->priv;
        return p->common->device_status;
}

static void pci_set_status(struct virtio_device *vdev, u8 status)
{
        struct virtio_pci_priv *p = vdev->priv;
        p->common->device_status = status;
}

static void pci_reset(struct virtio_device *vdev)
{
        struct virtio_pci_priv *p = vdev->priv;
        p->common->device_status = 0;
        while (p->common->device_status)
                ;
}

static u64 pci_get_features(struct virtio_device *vdev)
{
        struct virtio_pci_priv *p = vdev->priv;
        u64 f;

        p->common->device_feature_select = 0;
        f = p->common->device_feature;
        p->common->device_feature_select = 1;
        f |= ((u64)p->common->device_feature) << 32;
        return f;
}

static void pci_set_features(struct virtio_device *vdev, u64 features)
{
        struct virtio_pci_priv *p = vdev->priv;

        p->common->driver_feature_select = 0;
        p->common->driver_feature = (u32)features;
        p->common->driver_feature_select = 1;
        p->common->driver_feature = (u32)(features >> 32);
}

static u8 pci_cfg_read8_dev(struct virtio_device *vdev, u64 offset)
{
        struct virtio_pci_priv *p = vdev->priv;
        return p->device_cfg[offset];
}

static u16 pci_cfg_read16_dev(struct virtio_device *vdev, u64 offset)
{
        struct virtio_pci_priv *p = vdev->priv;
        return *(volatile u16 *)(p->device_cfg + offset);
}

static u32 pci_cfg_read32_dev(struct virtio_device *vdev, u64 offset)
{
        struct virtio_pci_priv *p = vdev->priv;
        return *(volatile u32 *)(p->device_cfg + offset);
}

static u64 pci_cfg_read64_dev(struct virtio_device *vdev, u64 offset)
{
        u64 lo = pci_cfg_read32_dev(vdev, offset);
        u64 hi = pci_cfg_read32_dev(vdev, offset + 4);
        return lo | (hi << 32);
}

static void pci_cfg_write8_dev(struct virtio_device *vdev, u64 offset, u8 val)
{
        struct virtio_pci_priv *p = vdev->priv;
        p->device_cfg[offset] = val;
}

static void pci_cfg_write16_dev(struct virtio_device *vdev, u64 offset, u16 val)
{
        struct virtio_pci_priv *p = vdev->priv;
        *(volatile u16 *)(p->device_cfg + offset) = val;
}

static void pci_cfg_write32_dev(struct virtio_device *vdev, u64 offset, u32 val)
{
        struct virtio_pci_priv *p = vdev->priv;
        *(volatile u32 *)(p->device_cfg + offset) = val;
}

static void pci_notify(struct virtqueue *vq)
{
        struct virtio_pci_priv *p = vq->vdev->priv;
        u16 off;
        volatile u16 *notify;

        p->common->queue_select = vq->index;
        off = p->common->queue_notify_off;
        notify = (volatile u16 *)(p->notify_base
                                  + (u64)off * p->notify_mul);
        *notify = vq->index;
}

static void pci_ack_irq(struct virtio_device *vdev)
{
        struct virtio_pci_priv *p = vdev->priv;

        /* Reading ISR clears it (virtio-pci). */
        if (p->isr)
                (void)*p->isr;
}

static error_t pci_setup_vq(struct virtio_device *vdev, u16 index,
                            struct virtqueue **vq_out)
{
        struct virtio_pci_priv *p = vdev->priv;
        u16 qsz;
        struct virtqueue *vq;
        error_t err;
        paddr d, a, u;

        p->common->queue_select = index;
        qsz = p->common->queue_size;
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

        d = virtqueue_desc_phys(vq);
        a = virtqueue_avail_phys(vq);
        u = virtqueue_used_phys(vq);

        p->common->queue_select = index;
        p->common->queue_size = qsz;
        p->common->queue_desc_lo = (u32)d;
        p->common->queue_desc_hi = (u32)(d >> 32);
        p->common->queue_avail_lo = (u32)a;
        p->common->queue_avail_hi = (u32)(a >> 32);
        p->common->queue_used_lo = (u32)u;
        p->common->queue_used_hi = (u32)(u >> 32);
        virtio_wmb();
        p->common->queue_enable = 1;

        vq->notify = NULL; /* use ops->notify */
        *vq_out = vq;
        return REND_SUCCESS;
}

static void pci_del_vq(struct virtio_device *vdev, struct virtqueue *vq)
{
        struct virtio_pci_priv *p = vdev->priv;

        if (!vq)
                return;
        p->common->queue_select = vq->index;
        p->common->queue_enable = 0;
        virtqueue_destroy(vq);
}

static const struct virtio_config_ops virtio_pci_ops = {
        .read8 = pci_cfg_read8_dev,
        .read16 = pci_cfg_read16_dev,
        .read32 = pci_cfg_read32_dev,
        .read64 = pci_cfg_read64_dev,
        .write8 = pci_cfg_write8_dev,
        .write16 = pci_cfg_write16_dev,
        .write32 = pci_cfg_write32_dev,
        .get_status = pci_get_status,
        .set_status = pci_set_status,
        .reset = pci_reset,
        .get_features = pci_get_features,
        .set_features = pci_set_features,
        .setup_vq = pci_setup_vq,
        .del_vq = pci_del_vq,
        .notify = pci_notify,
        .ack_irq = pci_ack_irq,
};

error_t virtio_pci_probe_nth(u32 virtio_device_id, u32 nth,
                             struct virtio_device **vdev_out)
{
        struct device_match matches[3];
        u16 modern, trans;
        struct device_node *dev;
        struct pci_node *pdev;
        error_t err;
        u32 seen = 0;

        if (!vdev_out || nth >= VIRTIO_TRANSPORT_SLOT_MAX
            || !virtio_pci_ids_for(virtio_device_id, &modern, &trans))
                return -E_IN_PARAM;

        /* Fast path must confirm the bound slot is really this device type,
         * else a second driver probing the same nth grabs the wrong vdev. */
        if (g_pci_slot_used[nth]
            && g_pci_vdev[nth].device_id == virtio_device_id) {
                *vdev_out = &g_pci_vdev[nth];
                return REND_SUCCESS;
        }

        memset(matches, 0, sizeof(matches));
        matches[0].type = DEVICE_MATCH_PCI;
        matches[0].vendor = VIRTIO_PCI_VENDOR;
        matches[0].device = modern;
        matches[1].type = DEVICE_MATCH_PCI;
        matches[1].vendor = VIRTIO_PCI_VENDOR;
        matches[1].device = trans;
        matches[2].type = DEVICE_MATCH_END;

        pdev = NULL;
        for (dev = device_find_matching(NULL, matches, NULL); dev;
             dev = device_find_matching(dev, matches, NULL)) {
                if (seen == nth) {
                        pdev = device_to_pci(dev);
                        break;
                }
                seen++;
        }
        if (!pdev)
                return -E_RENDEZVOS;

        if (g_pci_slot_used[nth]) {
                /*
                 * Slot held by another device type (same-type re-probe was
                 * answered by the fast path). Refuse rather than memset a
                 * live vdev away under its driver.
                 */
                pr_error("[virtio-pci] slot %u held by id %u, cannot bind id %u\n",
                         nth,
                         g_pci_vdev[nth].device_id,
                         virtio_device_id);
                return -E_RENDEZVOS;
        }

        err = device_prepare(&pdev->dev_node, 0);
        if (err != REND_SUCCESS) {
                pr_error("[virtio-pci] device_prepare failed (%d)\n", (int)err);
                return err;
        }

        memset(&g_pci_priv[nth], 0, sizeof(g_pci_priv[nth]));
        memset(&g_pci_vdev[nth], 0, sizeof(g_pci_vdev[nth]));
        g_pci_priv[nth].pdev = pdev;
        g_pci_vdev[nth].priv = &g_pci_priv[nth];
        g_pci_vdev[nth].dev = &pdev->dev_node;
        g_pci_vdev[nth].ops = &virtio_pci_ops;
        g_pci_vdev[nth].device_id = virtio_device_id;
        g_pci_vdev[nth].vqs = g_pci_vqs[nth];
        g_pci_vdev[nth].num_vqs = 1;
        g_pci_vdev[nth].irq_local = IRQ_LOCAL_ID_INVALID;
        g_pci_vdev[nth].irq_cpu = CPU_ID_INVALID;

        err = virtio_pci_find_caps(&g_pci_priv[nth]);
        if (err != REND_SUCCESS) {
                pr_error("[virtio-pci] modern caps not found\n");
                (void)device_unprepare(&pdev->dev_node);
                return err;
        }

        g_pci_slot_used[nth] = true;
        *vdev_out = &g_pci_vdev[nth];
        return REND_SUCCESS;
}

error_t virtio_pci_probe(u32 virtio_device_id, struct virtio_device **vdev_out)
{
        return virtio_pci_probe_nth(virtio_device_id, 0, vdev_out);
}

#else /* !_X86_64_ */

error_t virtio_pci_probe_nth(u32 virtio_device_id, u32 nth,
                             struct virtio_device **vdev_out)
{
        (void)virtio_device_id;
        (void)nth;
        (void)vdev_out;
        return -E_RENDEZVOS;
}

error_t virtio_pci_probe(u32 virtio_device_id, struct virtio_device **vdev_out)
{
        return virtio_pci_probe_nth(virtio_device_id, 0, vdev_out);
}

#endif
