/* FSM Server runtime — see include/linux_compat/ipc/fsm_server.h */

#include <linux_compat/ipc/fsm_server.h>

#include <common/stddef.h>
#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/ipc/ipc.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

void ipc_fsm_server_init(ipc_fsm_server_t *srv, u32 service_id)
{
        u32 i;

        if (!srv)
                return;
        memset(srv, 0, sizeof(*srv));
        srv->service_id = service_id;
        for (i = 0; i < IPC_FSM_CALLEE_SLOTS; i++)
                srv->callees[i].used = false;
}

void ipc_fsm_data_loop(ipc_fsm_server_t *srv, ipc_fsm_dispatch_fn dispatch,
                       void *ctx, ipc_fsm_idle_fn idle)
{
        if (!srv || !dispatch)
                return;

        pr_info("[FSM] data loop service_id=%u\n", srv->service_id);

        for (;;) {
                Message_t *msg = dequeue_recv_msg();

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

void ipc_fsm_control_forward_loop(const char *listen_name, ipc_fsm_server_t *srv)
{
        Named_Message_Port_t *port;

        if (!listen_name || !srv || !srv->data_thr)
                return;

        port = thread_lookup_port(listen_name);
        if (!port) {
                pr_error("[FSM] control: listen '%s' missing\n", listen_name);
                return;
        }

        pr_info("[FSM] control forward on '%s' → data tid=%d\n",
                listen_name,
                (int)srv->data_thr->tid);

        for (;;) {
                error_t e;
                Message_t *msg;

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

                for (;;) {
                        e = ipc_system_deliver_to(srv->data_thr, msg, false);
                        if (e == REND_SUCCESS)
                                break;
                        if (e == -E_REND_AGAIN) {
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

error_t ipc_fsm_callee_register(ipc_fsm_server_t *srv, const char *name,
                                Thread_Base *thr)
{
        u32 i;

        if (!srv || !name || !name[0] || !thr)
                return -E_IN_PARAM;

        for (i = 0; i < IPC_FSM_CALLEE_SLOTS; i++) {
                if (srv->callees[i].used
                    && strcmp_s(srv->callees[i].name,
                                name,
                                sizeof(srv->callees[i].name))
                               == 0) {
                        srv->callees[i].thr = thr;
                        return REND_SUCCESS;
                }
        }
        for (i = 0; i < IPC_FSM_CALLEE_SLOTS; i++) {
                if (!srv->callees[i].used) {
                        strncpy(srv->callees[i].name,
                                name,
                                sizeof(srv->callees[i].name) - 1u);
                        srv->callees[i].name[sizeof(srv->callees[i].name)
                                               - 1u] = '\0';
                        srv->callees[i].thr = thr;
                        srv->callees[i].used = true;
                        return REND_SUCCESS;
                }
        }
        return -E_RENDEZVOS;
}

Thread_Base *ipc_fsm_callee_lookup(ipc_fsm_server_t *srv, const char *name)
{
        u32 i;

        if (!srv || !name)
                return NULL;
        for (i = 0; i < IPC_FSM_CALLEE_SLOTS; i++) {
                if (srv->callees[i].used
                    && strcmp_s(srv->callees[i].name,
                                name,
                                sizeof(srv->callees[i].name))
                               == 0)
                        return srv->callees[i].thr;
        }
        return NULL;
}

error_t ipc_fsm_deliver_msg_to_data(ipc_fsm_server_t *srv, Message_t *msg)
{
        if (!srv || !srv->data_thr || !msg)
                return -E_IN_PARAM;
        return ipc_system_deliver_to(srv->data_thr, msg, true);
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

        e = ipc_system_deliver_to(srv->data_thr, msg, true);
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
