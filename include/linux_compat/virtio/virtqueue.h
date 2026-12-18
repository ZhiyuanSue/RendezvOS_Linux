#ifndef _LINUX_COMPAT_VIRTQUEUE_H_
#define _LINUX_COMPAT_VIRTQUEUE_H_

#include <common/stdbool.h>
#include <common/stddef.h>
#include <common/types.h>
#include <rendezvos/error.h>

struct virtio_device;

#define VIRTQ_DESC_F_NEXT  1u
#define VIRTQ_DESC_F_WRITE 2u

/* avail->flags: device must not interrupt on used (poll-friendly). */
#define VIRTQ_AVAIL_F_NO_INTERRUPT 1u

struct virtq_desc {
        u64 addr;
        u32 len;
        u16 flags;
        u16 next;
} __attribute__((packed));

struct virtq_avail {
        u16 flags;
        u16 idx;
        u16 ring[];
} __attribute__((packed));

struct virtq_used_elem {
        u32 id;
        u32 len;
} __attribute__((packed));

struct virtq_used {
        u16 flags;
        u16 idx;
        struct virtq_used_elem ring[];
} __attribute__((packed));

struct virtqueue {
        struct virtio_device *vdev;
        u16 index;
        u16 num;
        u16 free_head;
        u16 num_free;
        u16 avail_idx_shadow;
        u16 last_used_idx;
        void (*notify)(struct virtqueue *vq);

        struct virtq_desc *desc;
        struct virtq_avail *avail;
        struct virtq_used *used;

        void **data; /* cookie per head desc index */
        void *queue_mem; /* page-aligned ring base (DMA) */
        void *queue_mem_raw; /* allocator cookie (may precede align pad) */
        size_t queue_mem_size;
        paddr queue_mem_phys; /* page-aligned; required for mmio legacy PFN */
};

error_t virtqueue_create(struct virtio_device *vdev, u16 index, u16 num,
                         struct virtqueue **vq_out);
void virtqueue_destroy(struct virtqueue *vq);

/**
 * @brief Chain @p n sg buffers; returns head index or negative errno-style.
 *
 * @p out_num leading buffers are device-readable; the rest device-writable.
 * @p data is returned by @c virtqueue_get_buf when the head completes.
 */
i32 virtqueue_add(struct virtqueue *vq, void *const *addrs, const u32 *lengths,
                  unsigned out_num, unsigned in_num, void *data);

void virtqueue_kick(struct virtqueue *vq);

/**
 * @brief Poll used ring; returns cookie or NULL if empty.
 */
void *virtqueue_get_buf(struct virtqueue *vq, u32 *len_out);

paddr virtqueue_desc_phys(struct virtqueue *vq);
paddr virtqueue_avail_phys(struct virtqueue *vq);
paddr virtqueue_used_phys(struct virtqueue *vq);

#endif
