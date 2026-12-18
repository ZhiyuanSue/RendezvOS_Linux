#include <linux_compat/virtio/virtio.h>
#include <linux_compat/virtio/virtqueue.h>
#include <linux_compat/virtio/virtio_mb.h>

#include <modules/log/log.h>
#include <rendezvos/device/device.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/ipc.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/trap/trap.h>

#define KMSG_OP_VIRTIO_VQ_WAKE  (KMSG_OP_SYSTEM_END + 1u)
#define KMSG_FMT_VIRTIO_VQ_WAKE "q"

void virtio_device_reset(struct virtio_device *vdev)
{
        if (!vdev || !vdev->ops || !vdev->ops->reset)
                return;
        vdev->ops->reset(vdev);
}

error_t virtio_add_status(struct virtio_device *vdev, u8 status)
{
        u8 cur;

        if (!vdev || !vdev->ops || !vdev->ops->get_status
            || !vdev->ops->set_status)
                return -E_IN_PARAM;
        cur = vdev->ops->get_status(vdev);
        vdev->ops->set_status(vdev, (u8)(cur | status));
        return REND_SUCCESS;
}

error_t virtio_finalize_features(struct virtio_device *vdev, u64 wanted)
{
        u64 device_feat;
        u64 negotiated;
        u8 status;

        if (!vdev || !vdev->ops || !vdev->ops->get_features
            || !vdev->ops->set_features)
                return -E_IN_PARAM;

        device_feat = vdev->ops->get_features(vdev);
        negotiated = device_feat & wanted;
        /*
         * VERSION_1 preferred but optional (legacy mmio often lacks it).
         * FEATURES_OK only when VERSION_1 was negotiated.
         */
        vdev->ops->set_features(vdev, negotiated);
        if (negotiated & (1ull << VIRTIO_F_VERSION_1)) {
                if (virtio_add_status(vdev, VIRTIO_STATUS_FEATURES_OK)
                    != REND_SUCCESS)
                        return -E_RENDEZVOS;
                status = vdev->ops->get_status(vdev);
                if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
                        pr_error("[virtio] FEATURES_OK rejected\n");
                        return -E_RENDEZVOS;
                }
        }
        vdev->features = negotiated;
        return REND_SUCCESS;
}

error_t virtio_request_irq(struct virtio_device *vdev,
                           void (*handler)(struct trap_frame *tf))
{
        local_irq_id_t local;
        error_t err;

        if (!vdev || !handler || !vdev->dev)
                return -E_IN_PARAM;
        if (vdev->irq_bound)
                return REND_SUCCESS;

        err = device_request_irq(vdev->dev, handler, IRQ_NEED_EOI, &local);
        if (err != REND_SUCCESS)
                return err;

        vdev->irq_local = local;
        vdev->irq_cpu = percpu(cpu_number);
        vdev->irq_bound = true;
        return REND_SUCCESS;
}

error_t virtio_release_irq(struct virtio_device *vdev)
{
        error_t err;

        if (!vdev || !vdev->dev)
                return -E_IN_PARAM;
        if (!vdev->irq_bound)
                return REND_SUCCESS;

        err = device_release_irq(vdev->dev, vdev->irq_local);
        if (err != REND_SUCCESS)
                return err;

        vdev->irq_bound = false;
        vdev->irq_local = IRQ_LOCAL_ID_INVALID;
        vdev->irq_cpu = CPU_ID_INVALID;
        return REND_SUCCESS;
}

error_t virtio_vq_waiter_init(struct virtio_vq_waiter *w, u32 service_id)
{
        if (!w)
                return -E_IN_PARAM;
        if (w->port_ready)
                return REND_SUCCESS;
        if (message_port_init(&w->port, service_id) != REND_SUCCESS)
                return -E_RENDEZVOS;
        w->port_ready = true;
        w->irq_mode = false;
        return REND_SUCCESS;
}

void virtio_vq_waiter_arm_irq(struct virtio_vq_waiter *w, struct virtqueue *vq)
{
        if (!w || !w->port_ready || !vq)
                return;
        vq->avail->flags = 0;
        virtio_wmb();
        w->irq_mode = true;
}

static void virtio_vq_drain_port(void)
{
        Message_t *msg;

        while ((msg = dequeue_recv_msg()) != NULL)
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
}

void virtio_vq_isr_ack_wake(struct virtio_device *vdev,
                            struct virtio_vq_waiter *w)
{
        Msg_Data_t *md;
        Message_t *msg;

        if (vdev && vdev->ops && vdev->ops->ack_irq)
                vdev->ops->ack_irq(vdev);
        if (!w || !w->port_ready)
                return;

        md = kmsg_create(w->port.service_id, KMSG_OP_VIRTIO_VQ_WAKE,
                         KMSG_FMT_VIRTIO_VQ_WAKE, (i64)0);
        if (!md)
                return;
        msg = create_message_with_msg(md);
        ref_put(&md->refcount, free_msgdata_ref_default);
        if (!msg)
                return;
        (void)ipc_system_try_deliver(&w->port, msg, true);
}

error_t virtio_vq_wait_buf(struct virtqueue *vq, struct virtio_vq_waiter *w,
                           void **cookie_out, u32 *len_out)
{
        void *cookie;
        unsigned spins = 0;
        error_t err;
        const unsigned spin_limit = 10000000u;

        if (!vq || !cookie_out)
                return -E_IN_PARAM;

        for (;;) {
                cookie = virtqueue_get_buf(vq, len_out);
                if (cookie) {
                        *cookie_out = cookie;
                        return REND_SUCCESS;
                }

                if (++spins > spin_limit) {
                        pr_error("[virtio] wait_buf timeout (irq_mode=%d)\n",
                                 w && w->irq_mode ? 1 : 0);
                        return -E_RENDEZVOS;
                }

                /*
                 * Former irq path: blocking recv_msg, AGAIN with no spin
                 * bound — lost wake wedged blk leaf ⇒ FAT nest→blk never
                 * resumed (LOOKUP/READ hang mid run_all). Bound every path;
                 * irq_mode drains wake via try_recv and yields so get_buf
                 * polling still observes completion if the ISR was missed.
                 */
                if (w && w->irq_mode && w->port_ready) {
                        err = ipc_try_recv_msg(&w->port);
                        if (err == REND_SUCCESS)
                                virtio_vq_drain_port();
                        if ((spins & 0xffu) == 0u)
                                schedule(percpu(core_tm));
                }
        }
}
