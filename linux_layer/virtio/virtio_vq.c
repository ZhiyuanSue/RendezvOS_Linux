#include <linux_compat/virtio/virtqueue.h>
#include <linux_compat/virtio/virtio.h>
#include <linux_compat/virtio/virtio_mb.h>

#include <common/align.h>
#include <common/mm.h>
#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/mm/vmm.h>
#include <rendezvos/smp/percpu.h>

static size_t vring_size_bytes(u16 num)
{
        size_t desc = sizeof(struct virtq_desc) * num;
        size_t avail = sizeof(u16) * (3 + num);
        size_t used = sizeof(u16) * 3 + sizeof(struct virtq_used_elem) * num;
        size_t align = 4096;

        /* desc + avail, then used aligned to page (modern split ok on one alloc). */
        return ((desc + avail + align - 1) & ~(align - 1)) + used;
}

error_t virtqueue_create(struct virtio_device *vdev, u16 index, u16 num,
                         struct virtqueue **vq_out)
{
        struct allocator *alloc;
        struct virtqueue *vq;
        size_t mem_sz;
        size_t desc_sz;
        size_t avail_sz;
        void *mem_raw;
        void *mem;
        u16 i;

        if (!vdev || !vq_out || num < 2 || (num & (num - 1)))
                return -E_IN_PARAM;

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc)
                return -E_REND_NO_MEM;

        vq = alloc->m_alloc(alloc, sizeof(*vq));
        if (!vq)
                return -E_REND_NO_MEM;
        memset(vq, 0, sizeof(*vq));

        vq->data = alloc->m_alloc(alloc, sizeof(void *) * num);
        if (!vq->data) {
                alloc->m_free(alloc, vq);
                return -E_REND_NO_MEM;
        }
        memset(vq->data, 0, sizeof(void *) * num);

        mem_sz = vring_size_bytes(num);
        /* Page-round size; allocate +PAGE_SIZE so we can align the base
         * (legacy mmio QueuePFN = phys / PAGE_SIZE requires page-aligned PA). */
        mem_sz = (size_t)ROUND_UP(mem_sz, PAGE_SIZE);
        mem_raw = alloc->m_alloc(alloc, mem_sz + (size_t)PAGE_SIZE);
        if (!mem_raw) {
                alloc->m_free(alloc, vq->data);
                alloc->m_free(alloc, vq);
                return -E_REND_NO_MEM;
        }
        mem = (void *)(vaddr)ROUND_UP((vaddr)mem_raw, PAGE_SIZE);
        memset(mem, 0, mem_sz);

        desc_sz = sizeof(struct virtq_desc) * num;
        avail_sz = sizeof(u16) * (3 + num);

        vq->vdev = vdev;
        vq->index = index;
        vq->num = num;
        vq->queue_mem = mem;
        vq->queue_mem_raw = mem_raw;
        vq->queue_mem_size = mem_sz;
        vq->queue_mem_phys = (paddr)KERNEL_VIRT_TO_PHY((vaddr)mem);
        vq->desc = (struct virtq_desc *)mem;
        vq->avail = (struct virtq_avail *)((u8 *)mem + desc_sz);
        vq->used = (struct virtq_used *)((u8 *)mem
                                         + ((desc_sz + avail_sz + PAGE_SIZE - 1)
                                            & ~(size_t)(PAGE_SIZE - 1)));

        vq->num_free = num;
        vq->free_head = 0;
        for (i = 0; i < num - 1; i++)
                vq->desc[i].next = i + 1;
        vq->desc[num - 1].next = 0xffff;

        /*
         * Bring-up completes via poll (virtqueue_get_buf). Suppress used
         * interrupts so an unbound / ack-only IRQ line cannot storm.
         */
        vq->avail->flags = VIRTQ_AVAIL_F_NO_INTERRUPT;

        *vq_out = vq;
        return REND_SUCCESS;
}

void virtqueue_destroy(struct virtqueue *vq)
{
        struct allocator *alloc;

        if (!vq)
                return;
        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_free)
                return;
        if (vq->queue_mem_raw)
                alloc->m_free(alloc, vq->queue_mem_raw);
        if (vq->data)
                alloc->m_free(alloc, vq->data);
        alloc->m_free(alloc, vq);
}

paddr virtqueue_desc_phys(struct virtqueue *vq)
{
        return vq ? vq->queue_mem_phys : 0;
}

paddr virtqueue_avail_phys(struct virtqueue *vq)
{
        if (!vq)
                return 0;
        return vq->queue_mem_phys
               + (paddr)((u8 *)vq->avail - (u8 *)vq->queue_mem);
}

paddr virtqueue_used_phys(struct virtqueue *vq)
{
        if (!vq)
                return 0;
        return vq->queue_mem_phys
               + (paddr)((u8 *)vq->used - (u8 *)vq->queue_mem);
}

i32 virtqueue_add(struct virtqueue *vq, void *const *addrs, const u32 *lengths,
                  unsigned out_num, unsigned in_num, void *data)
{
        unsigned total = out_num + in_num;
        u16 head;
        u16 prev = 0xffff;
        unsigned i;

        if (!vq || !addrs || !lengths || total == 0)
                return -E_IN_PARAM;
        if (vq->num_free < total)
                return -E_REND_NO_MEM;

        head = vq->free_head;
        for (i = 0; i < total; i++) {
                u16 idx = (i == 0) ? head : vq->desc[prev].next;
                u16 flags = 0;

                if (i < total - 1)
                        flags |= VIRTQ_DESC_F_NEXT;
                if (i >= out_num)
                        flags |= VIRTQ_DESC_F_WRITE;

                vq->desc[idx].addr =
                        (u64)KERNEL_VIRT_TO_PHY((vaddr)addrs[i]);
                vq->desc[idx].len = lengths[i];
                vq->desc[idx].flags = flags;
                prev = idx;
        }

        vq->free_head = vq->desc[prev].next;
        vq->num_free = (u16)(vq->num_free - total);
        vq->data[head] = data;

        vq->avail->ring[vq->avail_idx_shadow % vq->num] = head;
        virtio_wmb();
        vq->avail_idx_shadow++;
        vq->avail->idx = vq->avail_idx_shadow;
        virtio_wmb();
        return (i32)head;
}

void virtqueue_kick(struct virtqueue *vq)
{
        if (!vq)
                return;
        if (vq->notify)
                vq->notify(vq);
        else if (vq->vdev && vq->vdev->ops && vq->vdev->ops->notify)
                vq->vdev->ops->notify(vq);
}

void *virtqueue_get_buf(struct virtqueue *vq, u32 *len_out)
{
        u16 last;
        u16 used_idx;
        struct virtq_used_elem *ue;
        u16 head;
        u16 id;
        void *data;
        u16 next;
        unsigned freed = 0;

        if (!vq)
                return NULL;

        used_idx = vq->used->idx;
        if (used_idx == vq->last_used_idx)
                return NULL;

        /*
         * The device writes used->ring[i] *before* bumping used->idx; on
         * weakly-ordered CPUs (aarch64) the ring slot must not be consumed
         * ahead of the idx load, so the read barrier sits *between* them
         * (Linux virtio_has_used + virtio_rmb pattern).
         */
        virtio_rmb();

        last = vq->last_used_idx % vq->num;
        ue = &vq->used->ring[last];
        id = (u16)ue->id;
        if (len_out)
                *len_out = ue->len;

        if (id >= vq->num) {
                /* Bogus id from the device: skip the slot, never index data[]. */
                vq->last_used_idx++;
                return NULL;
        }

        head = id;
        data = vq->data[head];
        vq->data[head] = NULL;

        /* Recycle chain. */
        next = head;
        for (;;) {
                u16 f = vq->desc[next].flags;
                u16 n = vq->desc[next].next;

                freed++;
                if (!(f & VIRTQ_DESC_F_NEXT)) {
                        vq->desc[next].next = vq->free_head;
                        vq->free_head = head;
                        break;
                }
                next = n;
        }
        vq->num_free = (u16)(vq->num_free + freed);
        vq->last_used_idx++;
        return data;
}
