#ifndef _LINUX_COMPAT_VIRTIO_H_
#define _LINUX_COMPAT_VIRTIO_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/smp/cpu_id.h>
#include <rendezvos/trap/irq_space_common.h>

struct virtqueue;
struct virtio_device;
struct device_node;
struct trap_frame;

/* Virtio device IDs (spec). */
#define VIRTIO_ID_NET   1u
#define VIRTIO_ID_BLOCK 2u
#define VIRTIO_ID_CONSOLE 3u

/* Device status bits (virtio 1.x). */
#define VIRTIO_STATUS_ACKNOWLEDGE 1u
#define VIRTIO_STATUS_DRIVER      2u
#define VIRTIO_STATUS_DRIVER_OK   4u
#define VIRTIO_STATUS_FEATURES_OK 8u
#define VIRTIO_STATUS_FAILED      128u

#define VIRTIO_F_VERSION_1 32u

struct virtio_config_ops {
        u8 (*read8)(struct virtio_device *vdev, u64 offset);
        u16 (*read16)(struct virtio_device *vdev, u64 offset);
        u32 (*read32)(struct virtio_device *vdev, u64 offset);
        u64 (*read64)(struct virtio_device *vdev, u64 offset);
        void (*write8)(struct virtio_device *vdev, u64 offset, u8 val);
        void (*write16)(struct virtio_device *vdev, u64 offset, u16 val);
        void (*write32)(struct virtio_device *vdev, u64 offset, u32 val);
        u8 (*get_status)(struct virtio_device *vdev);
        void (*set_status)(struct virtio_device *vdev, u8 status);
        void (*reset)(struct virtio_device *vdev);
        u64 (*get_features)(struct virtio_device *vdev);
        void (*set_features)(struct virtio_device *vdev, u64 features);
        error_t (*setup_vq)(struct virtio_device *vdev, u16 index,
                             struct virtqueue **vq_out);
        void (*del_vq)(struct virtio_device *vdev, struct virtqueue *vq);
        void (*notify)(struct virtqueue *vq);
        void (*ack_irq)(struct virtio_device *vdev);
};

struct virtio_device {
        const struct virtio_config_ops *ops;
        void *priv;
        struct device_node *dev;
        u64 features;
        u32 device_id;
        struct virtqueue **vqs;
        u16 num_vqs;
        local_irq_id_t irq_local;
        cpu_id_t irq_cpu;
        bool irq_bound;
};

/**
 * Per-device completion waiter (timer model): thread @c recv_msg, ISR only
 * acks + @c ipc_system_try_deliver. Shared by blk today; reusable by net/…
 */
struct virtio_vq_waiter {
        Message_Port_t port;
        bool port_ready;
        bool irq_mode;
};

error_t virtio_finalize_features(struct virtio_device *vdev, u64 wanted);
error_t virtio_add_status(struct virtio_device *vdev, u8 status);
void virtio_device_reset(struct virtio_device *vdev);

error_t virtio_request_irq(struct virtio_device *vdev,
                           void (*handler)(struct trap_frame *tf));
error_t virtio_release_irq(struct virtio_device *vdev);

error_t virtio_vq_waiter_init(struct virtio_vq_waiter *w, u32 service_id);
/** After successful @c virtio_request_irq: clear NO_INTERRUPT, enable irq wait. */
void virtio_vq_waiter_arm_irq(struct virtio_vq_waiter *w, struct virtqueue *vq);
void virtio_vq_isr_ack_wake(struct virtio_device *vdev,
                            struct virtio_vq_waiter *w);
error_t virtio_vq_wait_buf(struct virtqueue *vq, struct virtio_vq_waiter *w,
                           void **cookie_out, u32 *len_out);

#define VIRTIO_TRANSPORT_SLOT_MAX 2u

/**
 * Transport probes by virtio device id (e.g. @c VIRTIO_ID_BLOCK).
 * Fills @p vdev_out with a static transport-owned device (prepare done).
 * @c virtio_*_probe is slot 0; @c virtio_*_probe_nth binds the Nth match.
 */
error_t virtio_pci_probe(u32 virtio_device_id, struct virtio_device **vdev_out);
error_t virtio_mmio_probe(u32 virtio_device_id, struct virtio_device **vdev_out);
error_t virtio_pci_probe_nth(u32 virtio_device_id, u32 nth,
                             struct virtio_device **vdev_out);
error_t virtio_mmio_probe_nth(u32 virtio_device_id, u32 nth,
                              struct virtio_device **vdev_out);

#endif
