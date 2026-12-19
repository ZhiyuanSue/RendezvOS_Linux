/* FSM Server runtime — see include/linux_compat/ipc/fsm_server.h */

#include <linux_compat/ipc/fsm_server.h>
#include <linux_compat/ipc/rpc.h>

#include <common/refcount.h>
#include <common/stddef.h>
#include <modules/log/log.h>
#include <rendezvos/ipc/ipc.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

void ipc_fsm_server_init(ipc_fsm_server_t *srv, u32 service_id)
{
        if (!srv)
                return;
        memset(srv, 0, sizeof(*srv));
        srv->service_id = service_id;
}

void ipc_fsm_data_loop(ipc_fsm_server_t *srv, ipc_fsm_dispatch_fn dispatch,
                       void *ctx, ipc_fsm_idle_fn idle)
{
        if (!srv || !dispatch)
                return;

        pr_info("[FSM] data loop service_id=%u data_tid=%d\n",
                srv->service_id,
                srv->data_thr ? (int)srv->data_thr->tid : -1);

        for (;;) {
                Message_t *msg;

                if (srv->stop)
                        return;

                msg = dequeue_recv_msg();

                if (!msg) {
                        if (idle && idle(srv, ctx))
                                continue;
                        schedule(percpu(core_tm));
                        continue;
                }

                dispatch(srv, ctx, msg, kmsg_from_msg(msg));
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        }
}

static bool ipc_fsm_control_bind_reply(ipc_fsm_server_t *srv, const kmsg_t *km)
{
        const char *rp;
        Named_Message_Port_t *reply_port;
        Msg_Data_t *resp_data;
        Message_t *resp_msg;
        error_t send_err;

        if (!km)
                return false;
        rp = ipc_serial_payload_reply_port(km->payload, km->hdr.payload_len);
        if (!rp || !rp[0])
                return false;

        if (!srv->data_thr)
                return false;

        if (!ref_get_not_zero(&srv->data_thr->refcount))
                return false;

        reply_port = thread_lookup_port(rp);
        if (!reply_port) {
                ref_put(&srv->data_thr->refcount, free_thread_ref);
                return true;
        }

        resp_data = kmsg_create(srv->service_id,
                                IPC_RPC_RESP_OPCODE_DEFAULT,
                                "pu",
                                srv->data_thr,
                                srv->service_id);
        if (!resp_data) {
                ref_put(&reply_port->refcount, free_named_message_port_ref);
                ref_put(&srv->data_thr->refcount, free_thread_ref);
                return false;
        }
        resp_msg = create_message_with_msg(resp_data);
        ref_put(&resp_data->refcount, resp_data->free_data);
        if (!resp_msg) {
                ref_put(&reply_port->refcount, free_named_message_port_ref);
                ref_put(&srv->data_thr->refcount, free_thread_ref);
                return false;
        }
        send_err = enqueue_msg_for_send(resp_msg);
        if (send_err != REND_SUCCESS) {
                ref_put(&resp_msg->ms_queue_node.refcount, free_message_ref);
                ref_put(&reply_port->refcount, free_named_message_port_ref);
                ref_put(&srv->data_thr->refcount, free_thread_ref);
                return false;
        }
        send_err = named_port_send_msg(reply_port);
        ref_put(&reply_port->refcount, free_named_message_port_ref);
        /* Pointer in the reply is not a lasting ref; caller ref_gets. */
        ref_put(&srv->data_thr->refcount, free_thread_ref);
        return send_err == REND_SUCCESS;
}

void ipc_fsm_control_forward_loop(const char *listen_name,
                                  ipc_fsm_server_t *srv)
{
        Named_Message_Port_t *port;

        if (!listen_name || !srv || !srv->data_thr)
                return;

        port = thread_lookup_port(listen_name);
        if (!port) {
                pr_error("[FSM] control: listen '%s' missing\n", listen_name);
                return;
        }

        pr_info("[FSM] control on '%s' → data tid=%d\n",
                listen_name,
                (int)srv->data_thr->tid);

        for (;;) {
                error_t e;
                Message_t *msg;
                const kmsg_t *km;

                if (srv->stop) {
                        ref_put(&port->refcount, free_named_message_port_ref);
                        return;
                }

                e = named_port_recv_msg(port);
                if (e == -E_REND_PORT_CLOSED) {
                        ref_put(&port->refcount, free_named_message_port_ref);
                        port = thread_lookup_port(listen_name);
                        if (!port)
                                return;
                        continue;
                }
                if (e != REND_SUCCESS)
                        continue;

                msg = dequeue_recv_msg();
                if (!msg)
                        continue;

                km = kmsg_from_msg(msg);
                if (km && km->hdr.opcode == IPC_FSM_OP_BIND) {
                        (void)ipc_fsm_control_bind_reply(srv, km);
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        continue;
                }

                for (;;) {
                        e = ipc_rpc_deliver_owned(srv->data_thr, msg, false);
                        if (e == REND_SUCCESS)
                                break;
                        if (e == -E_REND_AGAIN) {
                                /*
                                 * Honor stop even mid-forward: a wedged data
                                 * thread must not pin the control thread here
                                 * past shutdown (msg is ours; drop it).
                                 */
                                if (srv->stop) {
                                        ref_put(&msg->ms_queue_node.refcount,
                                                free_message_ref);
                                        ref_put(&port->refcount,
                                                free_named_message_port_ref);
                                        return;
                                }
                                schedule(percpu(core_tm));
                                continue;
                        }
                        pr_error("[FSM] control deliver failed err=%d\n",
                                 (int)e);
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        break;
                }
        }
}

Thread_Base *ipc_fsm_bind_named(const char *listen_name, u32 *service_id_out)
{
        Named_Message_Port_t *server;
        Named_Message_Port_t *reply;
        Msg_Data_t *md;
        Message_t *msg;
        char reply_name[PORT_NAME_LEN_MAX];
        Thread_Base *self;
        error_t e;
        Thread_Base *data_thr = NULL;
        u32 sid = 0;

        if (!listen_name || !listen_name[0])
                return NULL;
        self = get_cpu_current_thread();
        if (!self)
                return NULL;

        server = thread_lookup_port(listen_name);
        if (!server)
                return NULL;

        reply_name[0] = '\0';
        {
                /* fsm_cli_k_<tid>: one BIND reply port per caller thread. */
                u32 n = 0;
                const char *pfx = "fsm_cli_k_";
                u32 tid = (u32)self->tid;
                char digits[12];
                u32 nd = 0;

                while (pfx[n] && n + 1 < sizeof(reply_name)) {
                        reply_name[n] = pfx[n];
                        n++;
                }
                if (tid == 0) {
                        digits[nd++] = '0';
                } else {
                        while (tid && nd < sizeof(digits)) {
                                digits[nd++] = (char)('0' + (tid % 10u));
                                tid /= 10u;
                        }
                }
                while (nd && n + 1 < sizeof(reply_name))
                        reply_name[n++] = digits[--nd];
                reply_name[n] = '\0';
        }

        reply = ipc_rpc_port_lookup_or_create(reply_name);
        if (!reply) {
                ref_put(&server->refcount, free_named_message_port_ref);
                return NULL;
        }

        md = kmsg_create(server->service_id, IPC_FSM_OP_BIND, "t", reply_name);
        if (!md)
                goto out;
        msg = create_message_with_msg(md);
        ref_put(&md->refcount, md->free_data);
        if (!msg)
                goto out;
        e = enqueue_msg_for_send(msg);
        if (e != REND_SUCCESS) {
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                goto out;
        }
        e = named_port_send_msg(server);
        if (e != REND_SUCCESS)
                goto out;

        for (;;) {
                const kmsg_t *km;

                e = named_port_recv_msg(reply);
                if (e == -E_REND_PORT_CLOSED)
                        break;
                if (e != REND_SUCCESS)
                        continue;
                msg = dequeue_recv_msg();
                if (!msg)
                        continue;
                km = kmsg_from_msg(msg);
                if (km
                    && ipc_serial_decode(km->payload,
                                         km->hdr.payload_len,
                                         "pu",
                                         &data_thr,
                                         &sid)
                               == REND_SUCCESS
                    && data_thr && ref_get_not_zero(&data_thr->refcount)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        break;
                }
                data_thr = NULL;
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        }

out:
        ref_put(&reply->refcount, free_named_message_port_ref);
        ref_put(&server->refcount, free_named_message_port_ref);
        if (data_thr && service_id_out)
                *service_id_out = sid;
        return data_thr;
}

error_t ipc_fsm_post_to_data_va(ipc_fsm_server_t *srv, u32 opcode,
                                const char *fmt, va_list ap)
{
        va_list aq;
        u32 payload_len;
        size_t km_hdr_sz;
        struct allocator *alloc;
        kmsg_t *km;
        void *data;
        Msg_Data_t *md;
        Message_t *msg;
        error_t e;

        if (!srv || !srv->data_thr || !fmt)
                return -E_IN_PARAM;

        va_copy(aq, ap);
        if (ipc_serial_measure_va(fmt, aq, &payload_len) != REND_SUCCESS) {
                va_end(aq);
                return -E_IN_PARAM;
        }
        va_end(aq);

        if (payload_len > KMSG_MAX_PAYLOAD)
                return -E_IN_PARAM;

        km_hdr_sz = offsetof(kmsg_t, payload);
        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc || !alloc->m_free)
                return -E_REND_NO_MEM;

        km = (kmsg_t *)alloc->m_alloc(alloc, km_hdr_sz + (size_t)payload_len);
        if (!km)
                return -E_REND_NO_MEM;
        memset(km, 0, km_hdr_sz + (size_t)payload_len);
        km->hdr.magic = KMSG_MAGIC;
        km->hdr.module = srv->service_id;
        km->hdr.opcode = opcode;
        km->hdr.payload_len = payload_len;

        va_copy(aq, ap);
        if (ipc_serial_encode_into_va(km->payload, payload_len, fmt, aq)
            != REND_SUCCESS) {
                va_end(aq);
                alloc->m_free(alloc, km);
                return -E_RENDEZVOS;
        }
        va_end(aq);

        data = (void *)km;
        md = create_message_data(MSG_DATA_TAG_KMSG,
                                 (u64)(km_hdr_sz + payload_len),
                                 &data,
                                 free_msgdata_ref_default);
        if (!md) {
                alloc->m_free(alloc, km);
                return -E_REND_NO_MEM;
        }

        msg = create_message_with_msg(md);
        ref_put(&md->refcount, free_msgdata_ref_default);
        if (!msg)
                return -E_REND_NO_MEM;

        e = ipc_rpc_deliver_owned(srv->data_thr, msg, true);
        if (e != REND_SUCCESS)
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        return e;
}

error_t ipc_fsm_post_to_data(ipc_fsm_server_t *srv, u32 opcode, const char *fmt,
                             ...)
{
        va_list ap;
        error_t e;

        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(srv, opcode, fmt, ap);
        va_end(ap);
        return e;
}
