#ifndef _LINUX_COMPAT_VIRTIO_BLK_H_
#define _LINUX_COMPAT_VIRTIO_BLK_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/virtio/virtio.h>
#include <rendezvos/error.h>

#define VIRTIO_BLK_T_IN  0u
#define VIRTIO_BLK_T_OUT 1u

#define VIRTIO_BLK_S_OK    0u
#define VIRTIO_BLK_S_IOERR 1u

#define VIRTIO_BLK_SECTOR_SIZE 512u

struct virtio_blk_req_hdr {
        u32 type;
        u32 reserved;
        u64 sector;
} __attribute__((packed));

#define VIRTIO_BLK_DEV_MAX 2u

/** Probe pci then mmio; bind every block device up to VIRTIO_BLK_DEV_MAX. */
error_t virtio_blk_probe(void);

u32 virtio_blk_count(void);
bool virtio_blk_present(void);
bool virtio_blk_present_dev(u32 dev);
u64 virtio_blk_capacity_sectors(void);
u64 virtio_blk_capacity_sectors_dev(u32 dev);

/**
 * Sector I/O (512-byte units). @p buf must be DMA-reachable (kmalloc), not
 * stack. Sync helpers poll get_buf (boot/smoke); runtime I/O uses submit +
 * IRQ→notify + try_complete (blkdev FSM).
 */
error_t virtio_blk_read_sectors(u64 sector, void *buf, u32 nsectors);
error_t virtio_blk_write_sectors(u64 sector, const void *buf, u32 nsectors);
error_t virtio_blk_read_sectors_dev(u32 dev, u64 sector, void *buf,
                                    u32 nsectors);
error_t virtio_blk_write_sectors_dev(u32 dev, u64 sector, const void *buf,
                                     u32 nsectors);

/**
 * Async: allocate DMA header + virtqueue_add. Does NOT kick. @p cookie_out is
 * opaque until virtio_blk_finish. Only one in-flight request per device: a
 * second submit before the try_complete that harvests the first returns
 * -E_RENDEZVOS.
 *
 * Ordering contract (IRQ mode): submit → publish your "waiting for IRQ"
 * state → virtio_blk_kick_dev(). Kicking before the state is published lets
 * the completion interrupt race ahead and get dropped.
 */
error_t virtio_blk_submit(u32 type, u64 sector, void *buf, u32 nsectors,
                          void **cookie_out);
error_t virtio_blk_submit_dev(u32 dev, u32 type, u64 sector, void *buf,
                              u32 nsectors, void **cookie_out);

/** Notify the device after submit + state publish (see ordering contract). */
void virtio_blk_kick_dev(u32 dev);

/** Non-blocking harvest. -E_REND_AGAIN if used ring empty. */
error_t virtio_blk_try_complete(void **cookie_out, u32 *len_out);
error_t virtio_blk_try_complete_dev(u32 dev, void **cookie_out, u32 *len_out);

/**
 * Check device status byte and free the submit cookie. Returns REND_SUCCESS
 * or -E_RENDEZVOS / -E_IN_PARAM.
 */
error_t virtio_blk_finish(void *cookie);

/**
 * ISR path: ack device then call @p fn(@p arg). When set, replaces the
 * legacy waiter-port wake. Blkdev posts BLK_MSG_IRQ_DONE from @p fn.
 */
void virtio_blk_set_completion_notify(void (*fn)(void *arg), void *arg);
void virtio_blk_set_completion_notify_dev(u32 dev, void (*fn)(void *arg),
                                          void *arg);

/** Clear NO_INTERRUPT and arm irq_mode after notify is registered. */
void virtio_blk_enable_irq_completion(void);
void virtio_blk_enable_irq_completion_dev(u32 dev);

#endif
