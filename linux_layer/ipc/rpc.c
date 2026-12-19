/* Compat IPC RPC / server runtime (client RPC + coop / cd server loops). */

#include <common/atomic.h>
#include <common/dsa/list.h>
#include <common/dsa/ms_queue.h>
#include <common/refcount.h>
#include <common/stddef.h>
#include <common/string.h>
#include <common/taggedptr.h>
#include <linux_compat/errno.h>
#include <linux_compat/ipc/block_wake.h>
#include <linux_compat/ipc/port_naming.h>
#include <linux_compat/ipc/rpc.h>
#include <linux_compat/proc_registry.h>
#include <linux_compat/signal/signal_deliver.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/ipc.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/sync/cas_lock.h>
#include <rendezvos/task/thread.h>

extern struct Port_Table* global_port_table;

error_t ipc_rpc_deliver_owned(Thread_Base* receiver, Message_t* msg,
                              bool use_system_proxy)
{
        error_t e;
        bool pre_stage;

        if (!receiver || !msg)
                return -E_IN_PARAM;
        if (!ref_get_not_zero(&msg->ms_queue_node.refcount))
                return -E_REND_RC_UNEQUAL;

        e = ipc_system_deliver_to(receiver, msg, use_system_proxy);
        if (e == REND_SUCCESS) {
                /* Staging extra consumed; drop the caller's original ref. */
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return REND_SUCCESS;
        }

        /*
         * Pre-stage: IN_PARAM / RC_UNEQUAL, or AGAIN while the receiver is
         * still live (slot busy / no sender persona). Post-stage transfer
         * failure already dropped the extra ref.
         */
        pre_stage = (e == -E_IN_PARAM || e == -E_REND_RC_UNEQUAL
                     || (e == -E_REND_AGAIN
                         && thread_get_status(receiver) != thread_status_exit));
        if (pre_stage)
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);

        if (e == -E_REND_AGAIN
            && thread_get_status(receiver) == thread_status_exit)
                return -E_RENDEZVOS;
        return e;
}

static size_t ipc_port_name_copy_service(char* buf, size_t bufsize,
                                         const char* service)
{
        size_t n = 0;

        if (!buf || bufsize == 0 || !service || !service[0]) {
                if (buf && bufsize)
                        buf[0] = '\0';
                return 0;
        }
        while (service[n] && n + 1 < bufsize) {
                buf[n] = service[n];
                n++;
        }
        if (service[n]) {
                buf[0] = '\0';
                return 0;
        }
        buf[n] = '\0';
        return n;
}

size_t ipc_port_name_cli(char* buf, size_t bufsize, const char* service,
                         pid_t caller_id)
{
        size_t n = ipc_port_name_copy_service(buf, bufsize, service);
        const char* mid = "_cli_";
        size_t i;

        if (!n)
                return 0;
        for (i = 0; mid[i]; i++) {
                if (n + 1 >= bufsize) {
                        buf[0] = '\0';
                        return 0;
                }
                buf[n++] = mid[i];
        }
        buf[n] = '\0';
        if (proc_format_pid(buf + n, bufsize - n, caller_id) == 0) {
                buf[0] = '\0';
                return 0;
        }
        return strlen(buf);
}

size_t ipc_port_name_listen_cpu(char* buf, size_t bufsize, const char* service,
                                cpu_id_t cpu)
{
        size_t n = ipc_port_name_copy_service(buf, bufsize, service);
        const char* mid = "_c";
        size_t i;

        if (!n)
                return 0;
        for (i = 0; mid[i]; i++) {
                if (n + 1 >= bufsize) {
                        buf[0] = '\0';
                        return 0;
                }
                buf[n++] = mid[i];
        }
        buf[n] = '\0';
        /* Decimal cpu id; same digit helper as pid strings. */
        if (proc_format_pid(buf + n, bufsize - n, (pid_t)cpu) == 0) {
                buf[0] = '\0';
                return 0;
        }
        return strlen(buf);
}

const char* ipc_serial_payload_reply_port(const u8* payload, u32 len)
{
        u32 nparam;
        u32 off;
        u32 i;
        const char* last = NULL;

        if (!payload || len < 4u) {
                return NULL;
        }

        memcpy(&nparam, payload, sizeof(nparam));
        off = 4u;
        for (i = 0; i < nparam; i++) {
                u8 tag;
                u32 vlen;

                if (off + 1u + 4u > len) {
                        return last;
                }
                tag = payload[off++];
                memcpy(&vlen, payload + off, sizeof(vlen));
                off += 4u;
                if (off + vlen > len) {
                        return last;
                }
                if (tag == (u8)'t' && vlen > 0u) {
                        last = (const char*)(payload + off);
                }
                off += vlen;
        }
        return last;
}

void ipc_rpc_drain_recv_queue(void)
{
        Thread_Base* self = get_cpu_current_thread();
        Message_t* stale;

        if (self
            && atomic64_load(
                       (volatile const u64*)&self->recv_pending_cnt.counter)
                       == 0) {
                return;
        }

        while ((stale = dequeue_recv_msg()) != NULL) {
                ref_put(&stale->ms_queue_node.refcount, free_message_ref);
        }
}

size_t ipc_rpc_format_port_name(char* buf, size_t bufsize, const char* prefix,
                                pid_t pid)
{
        size_t i;
        size_t plen;

        if (!buf || bufsize == 0 || !prefix) {
                return 0;
        }

        plen = strlen(prefix);
        if (plen >= bufsize) {
                buf[0] = '\0';
                return 0;
        }

        memcpy(buf, prefix, plen);
        i = plen;

        if (proc_format_pid(buf + i, bufsize - i, pid) == 0) {
                buf[0] = '\0';
                return 0;
        }

        return strlen(buf);
}

Named_Message_Port_t* ipc_rpc_port_lookup_or_create(const char* port_name)
{
        Named_Message_Port_t* named;

        if (!port_name || !port_name[0] || !global_port_table) {
                return NULL;
        }

        named = thread_lookup_port(port_name);
        if (named) {
                return named;
        }

        named = create_named_message_port(port_name, NULL, NULL);
        if (!named) {
                return NULL;
        }

        if (register_named_port(global_port_table, named) != REND_SUCCESS) {
                ref_put(&named->refcount, free_named_message_port_ref);
                return NULL;
        }

        return named;
}

void ipc_rpc_unregister_port_by_pid(const char* prefix, pid_t pid)
{
        char port_name[PORT_NAME_LEN_MAX];

        if (!global_port_table || !prefix || pid <= 0) {
                return;
        }
        if (ipc_rpc_format_port_name(port_name, sizeof(port_name), prefix, pid)
            == 0) {
                return;
        }
        (void)unregister_named_port(global_port_table, port_name);
}

void ipc_rpc_unregister_port_name(const char* port_name)
{
        if (!global_port_table || !port_name || !port_name[0]) {
                return;
        }
        (void)unregister_named_port(global_port_table, port_name);
}

static bool ipc_rpc_recv_is_interrupt(Named_Message_Port_t* reply_port,
                                      Message_t* msg)
{
        const kmsg_t* km;

        if (!reply_port || !msg) {
                return false;
        }

        km = kmsg_from_msg(msg);
        if (!km || km->hdr.module != reply_port->service_id) {
                return false;
        }
        return km->hdr.opcode == KMSG_OP_IPC_RECV_INTERRUPT;
}

static error_t ipc_payload_append_reply_port(u8* payload, u32 cap,
                                             u32* inout_len,
                                             const char* reply_port)
{
        u32 off;
        u32 slen;
        u32* nparam;

        if (!payload || !inout_len || !reply_port) {
                return -E_IN_PARAM;
        }

        off = *inout_len;
        slen = (u32)strlen(reply_port) + 1u;
        if (off + 1u + 4u + slen > cap) {
                return -E_IN_PARAM;
        }

        nparam = (u32*)payload;
        (*nparam)++;

        payload[off++] = (u8)'t';
        memcpy(payload + off, &slen, sizeof(slen));
        off += 4u;
        memcpy(payload + off, reply_port, slen);
        off += slen;

        *inout_len = off;
        return REND_SUCCESS;
}

static Msg_Data_t* ipc_kmsg_create_request(u32 module, u32 opcode,
                                           const char* fmt,
                                           const char* reply_port, va_list ap)
{
        struct allocator* alloc = percpu(kallocator);
        u32 len_fmt;
        u32 payload_len;
        va_list ap_copy;
        kmsg_t* km;
        const size_t km_hdr_sz = offsetof(kmsg_t, payload);
        size_t km_size;
        u32 t_tlv;

        if (!alloc || !fmt || !reply_port) {
                return NULL;
        }

        va_copy(ap_copy, ap);
        if (ipc_serial_measure_va(fmt, ap_copy, &len_fmt) != REND_SUCCESS) {
                va_end(ap_copy);
                return NULL;
        }
        va_end(ap_copy);

        t_tlv = 1u + 4u + (u32)strlen(reply_port) + 1u;
        if (len_fmt > KMSG_MAX_PAYLOAD - t_tlv) {
                return NULL;
        }
        payload_len = len_fmt + t_tlv;

        if (payload_len > KMSG_MAX_PAYLOAD
            || payload_len > (u32)(SIZE_MAX - km_hdr_sz)) {
                return NULL;
        }

        km_size = km_hdr_sz + (size_t)payload_len;
        km = (kmsg_t*)alloc->m_alloc(alloc, km_size);
        if (!km) {
                return NULL;
        }
        memset(km, 0, km_size);

        km->hdr.magic = KMSG_MAGIC;
        km->hdr.module = module;
        km->hdr.opcode = opcode;

        va_copy(ap_copy, ap);
        if (ipc_serial_encode_into_va(km->payload, len_fmt, fmt, ap_copy)
            != REND_SUCCESS) {
                va_end(ap_copy);
                alloc->m_free(alloc, km);
                return NULL;
        }
        va_end(ap_copy);

        payload_len = len_fmt;
        if (ipc_payload_append_reply_port(
                    km->payload, len_fmt + t_tlv, &payload_len, reply_port)
            != REND_SUCCESS) {
                alloc->m_free(alloc, km);
                return NULL;
        }
        km->hdr.payload_len = payload_len;

        {
                void* data = (void*)km;
                return create_message_data(MSG_DATA_TAG_KMSG,
                                           (u64)km_size,
                                           &data,
                                           free_msgdata_ref_default);
        }
}

static i64 ipc_rpc_call_va_flags(Named_Message_Port_t* server_port,
                                 Named_Message_Port_t* reply_port,
                                 u32 req_opcode, const char* req_fmt,
                                 u32 resp_opcode, const char* resp_fmt,
                                 bool interruptible, va_list ap)
{
        Msg_Data_t* msg_data;
        Message_t* msg;
        error_t err;
        i64 result = 0;
        u32 module;
        const char* rfmt = resp_fmt ? resp_fmt : IPC_RPC_RESP_FMT_DEFAULT;

        if (!server_port || !reply_port) {
                return -LINUX_EINVAL;
        }

        /*
         * Interruptible only before the request is committed. After send_msg
         * succeeds, the server (often single-threaded) may already hold work
         * and will block in named_port_send_msg(reply); abandoning recv wedges
         * listen.
         */
        if (interruptible && linux_signal_has_deliverable_pending()) {
                return -LINUX_EINTR;
        }

        module = server_port->service_id;
        ipc_rpc_drain_recv_queue();

        /* reply_port is a named port viewed as anon (COMMON first). */
        msg_data = ipc_kmsg_create_request(
                module, req_opcode, req_fmt, reply_port->name, ap);
        if (!msg_data) {
                return -LINUX_EINVAL;
        }

        msg = create_message_with_msg(msg_data);
        /* Drop creator ref; message holds its own (see
         * create_message_with_msg). */
        ref_put(&msg_data->refcount, free_msgdata_ref_default);
        if (!msg) {
                return -LINUX_ENOMEM;
        }

        err = enqueue_msg_for_send(msg);
        if (err != REND_SUCCESS) {
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return -LINUX_EIO;
        }

        err = named_port_send_msg(server_port);
        if (err != REND_SUCCESS) {
                /* Includes -E_REND_PORT_CLOSED if listen/reply port was closed.
                 */
                return -LINUX_EIO;
        }

        /*
         * Committed: reply is owed. Stay in blocking recv_msg until a reply
         * or port close. Do not bare schedule() on errors (no port wait
         * identity → EBR spin). Re-enter recv_msg for non-fatal returns.
         */
        for (;;) {
                err = named_port_recv_msg(reply_port);
                if (err == -E_REND_PORT_CLOSED) {
                        ipc_rpc_drain_recv_queue();
                        return -LINUX_EIO;
                }
                if (err != REND_SUCCESS) {
                        /*
                         * Transfer/rendezvous hiccup: core may surface an
                         * error after waking us; reply can still arrive.
                         * Block again in recv_msg — never yield-spin.
                         */
                        continue;
                }

                msg = dequeue_recv_msg();
                if (!msg) {
                        continue;
                }

                if (ipc_rpc_recv_is_interrupt(reply_port, msg)) {
                        /* Signal wake only; reply still owed after commit. */
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        continue;
                }

                if (linux_ipc_kmsg_is_port_closed(reply_port->service_id,
                                                  msg)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        return -LINUX_EIO;
                }

                {
                        const kmsg_t* resp_kmsg = kmsg_from_msg(msg);
                        if (!resp_kmsg || resp_kmsg->hdr.module != module
                            || resp_kmsg->hdr.opcode != resp_opcode) {
                                /* Stale/unexpected; keep waiting for reply. */
                                ref_put(&msg->ms_queue_node.refcount,
                                        free_message_ref);
                                continue;
                        }

                        err = ipc_serial_decode(resp_kmsg->payload,
                                                resp_kmsg->hdr.payload_len,
                                                rfmt,
                                                &result);
                        if (err != REND_SUCCESS) {
                                ref_put(&msg->ms_queue_node.refcount,
                                        free_message_ref);
                                return -LINUX_EIO;
                        }
                }

                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return result;
        }
}

i64 ipc_rpc_call_va(Named_Message_Port_t* server_port,
                    Named_Message_Port_t* reply_port, u32 req_opcode,
                    const char* req_fmt, u32 resp_opcode, const char* resp_fmt,
                    va_list ap)
{
        return ipc_rpc_call_va_flags(server_port,
                                     reply_port,
                                     req_opcode,
                                     req_fmt,
                                     resp_opcode,
                                     resp_fmt,
                                     true,
                                     ap);
}

i64 ipc_rpc_call_va_uninterruptible(Named_Message_Port_t* server_port,
                                    Named_Message_Port_t* reply_port,
                                    u32 req_opcode, const char* req_fmt,
                                    u32 resp_opcode, const char* resp_fmt,
                                    va_list ap)
{
        return ipc_rpc_call_va_flags(server_port,
                                     reply_port,
                                     req_opcode,
                                     req_fmt,
                                     resp_opcode,
                                     resp_fmt,
                                     false,
                                     ap);
}

i64 ipc_rpc_call(Named_Message_Port_t* server_port,
                 Named_Message_Port_t* reply_port, u32 req_opcode,
                 const char* req_fmt, ...)
{
        va_list ap;
        i64 ret;

        va_start(ap, req_fmt);
        ret = ipc_rpc_call_va(server_port,
                              reply_port,
                              req_opcode,
                              req_fmt,
                              IPC_RPC_RESP_OPCODE_DEFAULT,
                              IPC_RPC_RESP_FMT_DEFAULT,
                              ap);
        va_end(ap);
        return ret;
}

i64 ipc_rpc_call_named_va(const char* server_port_name,
                          Named_Message_Port_t* reply_port, u32 req_opcode,
                          const char* req_fmt, u32 resp_opcode,
                          const char* resp_fmt, va_list ap)
{
        Named_Message_Port_t* server_port;
        i64 ret;

        if (!server_port_name || !reply_port) {
                return -LINUX_EINVAL;
        }

        server_port = thread_lookup_port(server_port_name);
        if (!server_port) {
                return -LINUX_ENOSYS;
        }

        ret = ipc_rpc_call_va(server_port,
                              reply_port,
                              req_opcode,
                              req_fmt,
                              resp_opcode,
                              resp_fmt,
                              ap);
        ref_put(&server_port->refcount, free_named_message_port_ref);
        return ret;
}

i64 ipc_rpc_call_named(const char* server_port_name,
                       Named_Message_Port_t* reply_port, u32 req_opcode,
                       const char* req_fmt, ...)
{
        va_list ap;
        i64 ret;

        va_start(ap, req_fmt);
        ret = ipc_rpc_call_named_va(server_port_name,
                                    reply_port,
                                    req_opcode,
                                    req_fmt,
                                    IPC_RPC_RESP_OPCODE_DEFAULT,
                                    IPC_RPC_RESP_FMT_DEFAULT,
                                    ap);
        va_end(ap);
        return ret;
}

i64 ipc_rpc_call_named_uninterruptible(const char* server_port_name,
                                       Named_Message_Port_t* reply_port,
                                       u32 req_opcode, const char* req_fmt, ...)
{
        Named_Message_Port_t* server_port;
        va_list ap;
        i64 ret;

        if (!server_port_name || !reply_port) {
                return -LINUX_EINVAL;
        }

        server_port = thread_lookup_port(server_port_name);
        if (!server_port) {
                return -LINUX_ENOSYS;
        }

        va_start(ap, req_fmt);
        ret = ipc_rpc_call_va_uninterruptible(server_port,
                                              reply_port,
                                              req_opcode,
                                              req_fmt,
                                              IPC_RPC_RESP_OPCODE_DEFAULT,
                                              IPC_RPC_RESP_FMT_DEFAULT,
                                              ap);
        va_end(ap);
        ref_put(&server_port->refcount, free_named_message_port_ref);
        return ret;
}

/*
 * Blocking rendezvous reply. Live clients block in ipc_rpc_call* recv.
 * Abandoned clients: unregister → PORT_CLOSED; treat as handled.
 * Do not use try_send — races server-before-client-recv.
 *
 * Pre-send alloc/enqueue may yield+retry (client still waiting).
 * After enqueue+send_msg: SUCCESS / PORT_CLOSED are terminal.
 * -E_REND_NO_MSG / -E_REND_AGAIN: payload was not delivered — rebuild and
 * retry (not a duplicate). Other post-send errors: fail (listen continues).
 */
bool ipc_rpc_send_reply(u32 module, u32 resp_opcode, const char* resp_fmt,
                        const char* reply_port_name, i64 result)
{
        Named_Message_Port_t* reply_port;
        Msg_Data_t* resp_data;
        Message_t* resp_msg;
        error_t send_err;
        const char* rfmt = resp_fmt ? resp_fmt : IPC_RPC_RESP_FMT_DEFAULT;

        if (!reply_port_name || !reply_port_name[0]) {
                return false;
        }

        for (;;) {
                reply_port = thread_lookup_port(reply_port_name);
                if (!reply_port) {
                        return true;
                }

                resp_data = kmsg_create(module, resp_opcode, rfmt, result);
                if (!resp_data) {
                        ref_put(&reply_port->refcount,
                                free_named_message_port_ref);
                        schedule(percpu(core_tm));
                        continue;
                }

                resp_msg = create_message_with_msg(resp_data);
                ref_put(&resp_data->refcount, resp_data->free_data);
                if (!resp_msg) {
                        ref_put(&reply_port->refcount,
                                free_named_message_port_ref);
                        schedule(percpu(core_tm));
                        continue;
                }

                send_err = enqueue_msg_for_send(resp_msg);
                if (send_err != REND_SUCCESS) {
                        ref_put(&resp_msg->ms_queue_node.refcount,
                                free_message_ref);
                        ref_put(&reply_port->refcount,
                                free_named_message_port_ref);
                        schedule(percpu(core_tm));
                        continue;
                }

                /*
                 * Payload is on this thread's send slot — send_msg blocks
                 * until rendezvous. PORT_CLOSED: client tore down; core
                 * dropped the orphan — treat as handled.
                 */
                send_err = named_port_send_msg(reply_port);
                ref_put(&reply_port->refcount, free_named_message_port_ref);
                if (send_err == REND_SUCCESS
                    || send_err == -E_REND_PORT_CLOSED) {
                        return true;
                }
                /*
                 * NO_MSG: transfer abandoned / empty payload path — not
                 * delivered, safe to rebuild. AGAIN: rare surface from
                 * send_msg; same recovery (core usually loops internally).
                 */
                if (send_err == -E_REND_NO_MSG || send_err == -E_REND_AGAIN) {
                        schedule(percpu(core_tm));
                        continue;
                }
                pr_error("[IPC-RPC] reply send failed port='%s' err=%d "
                         "result=%ld (client may still be in recv)\n",
                         reply_port_name,
                         (int)send_err,
                         result);
                return false;
        }
}

void ipc_rpc_reply(const kmsg_t* km, const char* reply_port_name, u32 module,
                   u32 resp_opcode, const char* resp_fmt, i64 result)
{
        char reply_copy[PORT_NAME_LEN_MAX];
        const char* reply = reply_port_name;

        if ((!reply || !reply[0]) && km) {
                reply = ipc_serial_payload_reply_port(km->payload,
                                                      km->hdr.payload_len);
        }

        if (!reply || !reply[0]) {
                pr_error("[IPC-RPC] no reply port (result=%ld)\n", result);
                return;
        }

        strncpy(reply_copy, reply, sizeof(reply_copy) - 1u);
        reply_copy[sizeof(reply_copy) - 1u] = '\0';

        if (!ipc_rpc_send_reply(
                    module, resp_opcode, resp_fmt, reply_copy, result)) {
                /*
                 * Post-send failure only (pre-send retries until port gone).
                 * Still return to server_loop so listen is not wedged.
                 */
                pr_error("[IPC-RPC] reply incomplete port='%s' result=%ld\n",
                         reply_copy,
                         result);
        }
}

static Named_Message_Port_t*
ipc_server_coop_lookup(const char* listen_port_name)
{
        Named_Message_Port_t* port = NULL;

        while (!port) {
                port = thread_lookup_port(listen_port_name);
                if (!port) {
                        schedule(percpu(core_tm));
                }
        }
        return port;
}

static void ipc_server_coop_drain(Named_Message_Port_t** port_io,
                                  const char* listen_port_name,
                                  ipc_server_message_fn_t on_message)
{
        Named_Message_Port_t* port = *port_io;

        while (1) {
                Message_t* msg = dequeue_recv_msg();

                if (!msg) {
                        break;
                }
                if (linux_ipc_kmsg_is_port_closed(port->service_id, msg)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        ref_put(&port->refcount, free_named_message_port_ref);
                        *port_io = ipc_server_coop_lookup(listen_port_name);
                        break;
                }
                on_message(msg, port->service_id);
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        }
}

void ipc_server_coop_loop(const char* listen_port_name,
                          ipc_server_message_fn_t on_message,
                          ipc_server_poll_fn_t poll_pending, void* poll_ctx)
{
        Named_Message_Port_t* port;

        if (!listen_port_name || !on_message) {
                return;
        }

        port = ipc_server_coop_lookup(listen_port_name);

        /*
         * Poll parked work, then try_recv. Block in recv_msg only when there
         * is no parked outbound work; otherwise schedule once so the peer
         * (e.g. parent wait4) can progress, then re-poll try_send.
         */
        while (1) {
                error_t ret;
                bool parked_pending = false;

                if (poll_pending)
                        parked_pending = poll_pending(poll_ctx);

                ret = named_port_try_recv_msg(port);
                if (ret == REND_SUCCESS) {
                        ipc_server_coop_drain(
                                &port, listen_port_name, on_message);
                        continue;
                }

                if (ret == -E_REND_PORT_CLOSED) {
                        ref_put(&port->refcount, free_named_message_port_ref);
                        port = ipc_server_coop_lookup(listen_port_name);
                        continue;
                }

                if (parked_pending) {
                        schedule(percpu(core_tm));
                        continue;
                }

                ret = named_port_recv_msg(port);
                if (ret != REND_SUCCESS) {
                        if (ret == -E_REND_PORT_CLOSED) {
                                ref_put(&port->refcount,
                                        free_named_message_port_ref);
                                port = ipc_server_coop_lookup(listen_port_name);
                        }
                        continue;
                }

                ipc_server_coop_drain(&port, listen_port_name, on_message);
        }
}

/* ========================================================================
 * Request–reply cooperative server
 * ======================================================================== */

static void ipc_rpc_abandon_current_send_payload(void)
{
        Thread_Base* self = get_cpu_current_thread();
        Message_t* pending;
        tagged_ptr_t dq;

        if (!self)
                return;

        pending = (Message_t*)atomic64_exchange(
                (volatile u64*)&self->send_pending_msg, (u64)NULL);
        if (pending) {
                ref_put(&pending->ms_queue_node.refcount, free_message_ref);
                return;
        }

        dq = msq_dequeue(&self->send_msg_queue, free_message_ref);
        if (!tp_is_none(dq)) {
                Message_t* msg =
                        container_of(tp_get_ptr(dq), Message_t, ms_queue_node);
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        }
}

static void ipc_rpc_coop_clear_send_owner(ipc_rpc_coop_queue_t* q,
                                          ipc_rpc_coop_job_t* job)
{
        if (!q || !job)
                return;
        if (q->send_owner == job) {
                if (job->reply_payload_queued) {
                        ipc_rpc_abandon_current_send_payload();
                        job->reply_payload_queued = false;
                }
                q->send_owner = NULL;
        }
}

/*
 * Nest reply peer table: leaf→leaf (and VFS→leaf) nest replies transfer to
 * the thread that issued nested_call (not a hardcoded VFS data thread).
 * cas_lock: short CS only (06-03); no schedule while held.
 */
#define IPC_RPC_NEST_PEER_SLOTS 64u
static cas_lock_t ipc_rpc_nest_peer_lock;
static atomic64_t ipc_rpc_nest_cookie_seq;
static struct {
        u64 cookie;
        Thread_Base* peer;
} ipc_rpc_nest_peers[IPC_RPC_NEST_PEER_SLOTS];

/*
 * Register nest reply peer. Fails if the table is full — never steals an
 * in-use slot (silent overwrite → wrong peer → unreachable nest reply).
 */
static bool ipc_rpc_nest_peer_register(u64 cookie, Thread_Base* peer)
{
        u32 i;

        if (!cookie || !peer)
                return false;
        lock_cas(&ipc_rpc_nest_peer_lock);
        for (i = 0; i < IPC_RPC_NEST_PEER_SLOTS; i++) {
                if (ipc_rpc_nest_peers[i].cookie == 0
                    || ipc_rpc_nest_peers[i].cookie == cookie) {
                        ipc_rpc_nest_peers[i].cookie = cookie;
                        ipc_rpc_nest_peers[i].peer = peer;
                        unlock_cas(&ipc_rpc_nest_peer_lock);
                        return true;
                }
        }
        unlock_cas(&ipc_rpc_nest_peer_lock);
        return false;
}

static void ipc_rpc_nest_peer_clear(u64 cookie)
{
        u32 i;

        if (!cookie)
                return;
        lock_cas(&ipc_rpc_nest_peer_lock);
        for (i = 0; i < IPC_RPC_NEST_PEER_SLOTS; i++) {
                if (ipc_rpc_nest_peers[i].cookie == cookie) {
                        ipc_rpc_nest_peers[i].cookie = 0;
                        ipc_rpc_nest_peers[i].peer = NULL;
                        unlock_cas(&ipc_rpc_nest_peer_lock);
                        return;
                }
        }
        unlock_cas(&ipc_rpc_nest_peer_lock);
}

Thread_Base* ipc_rpc_nest_peer_lookup(u64 cookie)
{
        u32 i;
        Thread_Base* peer = NULL;

        if (!cookie)
                return NULL;
        lock_cas(&ipc_rpc_nest_peer_lock);
        for (i = 0; i < IPC_RPC_NEST_PEER_SLOTS; i++) {
                if (ipc_rpc_nest_peers[i].cookie == cookie) {
                        peer = ipc_rpc_nest_peers[i].peer;
                        break;
                }
        }
        unlock_cas(&ipc_rpc_nest_peer_lock);
        return peer;
}

static void ipc_rpc_coop_nested_clear(ipc_rpc_coop_job_t* job)
{
        if (!job)
                return;
        if (job->nest_cookie)
                ipc_rpc_nest_peer_clear(job->nest_cookie);
        job->nest_cookie = 0;
        job->nest_token[0] = '\0';
        job->nested_server[0] = '\0';
}

bool ipc_rpc_is_nest_token(const char* name)
{
        size_t i;

        if (!name || name[0] != '@' || name[1] != 'n' || !name[2])
                return false;
        for (i = 2; name[i]; i++) {
                if (name[i] < '0' || name[i] > '9')
                        return false;
        }
        return true;
}

u64 ipc_rpc_nest_token_cookie(const char* name)
{
        u64 v = 0;
        size_t i;

        if (!ipc_rpc_is_nest_token(name))
                return 0;
        for (i = 2; name[i]; i++)
                v = v * 10u + (u64)(name[i] - '0');
        return v;
}

static bool ipc_rpc_format_nest_token(char* buf, size_t bufsize, u64 cookie)
{
        char digits[24];
        u32 nd = 0;
        u64 tmp = cookie;
        u32 i;
        size_t n;

        if (!buf || bufsize < 4)
                return false;
        if (tmp == 0) {
                digits[nd++] = '0';
        } else {
                while (tmp && nd < sizeof(digits)) {
                        digits[nd++] = (char)('0' + (tmp % 10u));
                        tmp /= 10u;
                }
        }
        if (2u + nd >= bufsize)
                return false;
        buf[0] = '@';
        buf[1] = 'n';
        n = 2;
        for (i = 0; i < nd; i++)
                buf[n++] = digits[nd - 1u - i];
        buf[n] = '\0';
        return true;
}

bool ipc_rpc_reply_to_caller(u32 module, u32 resp_opcode, const char* resp_fmt,
                             const char* reply, i64 result)
{
        if (!reply || !reply[0])
                return false;
        if (ipc_rpc_is_nest_token(reply)) {
                u64 cookie = ipc_rpc_nest_token_cookie(reply);
                Thread_Base* peer = ipc_rpc_nest_peer_lookup(cookie);

                if (!peer)
                        return false;
                return ipc_rpc_nest_reply_transfer(peer, cookie, result);
        }
        return ipc_rpc_send_reply(module, resp_opcode, resp_fmt, reply, result);
}

bool ipc_rpc_nest_reply_transfer(Thread_Base* peer, u64 cookie, i64 result)
{
        Thread_Base* self = get_cpu_current_thread();
        Msg_Data_t* md;
        Message_t* msg;
        error_t e = REND_SUCCESS;
        bool enqueued = false;
        unsigned spins = 0;
        /* Bound retries: unbounded schedule here wedges the leaf coop thread
         * (FAT/blk), so every client waiting on that leaf hangs forever. */
        const unsigned spin_limit = 20000u;

        if (!peer || !self)
                return false;

        for (;;) {
                if (thread_get_status(peer) == thread_status_exit) {
                        pr_error("[IPC-RPC] nest reply peer exited "
                                 "cookie=%llu\n",
                                 (unsigned long long)cookie);
                        ipc_rpc_nest_peer_clear(cookie);
                        return false;
                }
                if (++spins > spin_limit) {
                        pr_error("[IPC-RPC] nest reply transfer timeout "
                                 "cookie=%llu peer_tid=%d last_err=%d\n",
                                 (unsigned long long)cookie,
                                 (int)peer->tid,
                                 (int)e);
                        ipc_rpc_nest_peer_clear(cookie);
                        return false;
                }

                if (!enqueued) {
                        md = kmsg_create(0,
                                         IPC_RPC_NEST_RESP_OPCODE,
                                         IPC_RPC_NEST_RESP_FMT,
                                         (i64)cookie,
                                         result);
                        if (!md) {
                                schedule(percpu(core_tm));
                                continue;
                        }
                        msg = create_message_with_msg(md);
                        ref_put(&md->refcount, md->free_data);
                        if (!msg) {
                                schedule(percpu(core_tm));
                                continue;
                        }
                        e = enqueue_msg_for_send(msg);
                        if (e != REND_SUCCESS) {
                                ref_put(&msg->ms_queue_node.refcount,
                                        free_message_ref);
                                schedule(percpu(core_tm));
                                continue;
                        }
                        enqueued = true;
                }

                e = ipc_transfer_message(self, peer);
                if (e == REND_SUCCESS)
                        return true;
                if (e == -E_REND_AGAIN || e == -E_REND_NO_MSG) {
                        /*
                         * AGAIN: peer not ready / exiting — msg in
                         * send_pending. NO_MSG: pending cleared oddly;
                         * re-enqueue next loop.
                         */
                        if (e == -E_REND_NO_MSG)
                                enqueued = false;
                        schedule(percpu(core_tm));
                        continue;
                }
                enqueued = false;
                schedule(percpu(core_tm));
        }
}

void ipc_rpc_coop_queue_init(ipc_rpc_coop_queue_t* q)
{
        if (!q)
                return;
        INIT_LIST_HEAD(&q->jobs);
        q->inited = true;
        q->send_owner = NULL;
        q->resume_fn = NULL;
        q->resume_ctx = NULL;
}

void ipc_rpc_coop_queue_set_resume(ipc_rpc_coop_queue_t* q,
                                   void (*resume_fn)(ipc_rpc_coop_job_t* job,
                                                     i64 nested_result,
                                                     void* ctx),
                                   void* resume_ctx)
{
        if (!q)
                return;
        q->resume_fn = resume_fn;
        q->resume_ctx = resume_ctx;
}

ipc_rpc_coop_job_t* ipc_rpc_coop_job_create(ipc_rpc_coop_queue_t* q,
                                            const char* reply_port)
{
        struct allocator* alloc = percpu(kallocator);
        ipc_rpc_coop_job_t* job;

        if (!q || !q->inited || !reply_port || !reply_port[0] || !alloc
            || !alloc->m_alloc)
                return NULL;

        job = (ipc_rpc_coop_job_t*)alloc->m_alloc(alloc, sizeof(*job));
        if (!job)
                return NULL;
        memset(job, 0, sizeof(*job));
        INIT_LIST_HEAD(&job->node);
        job->q = q;
        job->state = IPC_RPC_COOP_ST_NONE;
        strncpy(job->reply_port, reply_port, sizeof(job->reply_port) - 1u);
        job->reply_port[sizeof(job->reply_port) - 1u] = '\0';
        list_add_tail(&job->node, &q->jobs);
        return job;
}

void ipc_rpc_coop_job_set_result(ipc_rpc_coop_job_t* job, i64 result)
{
        if (!job)
                return;
        ipc_rpc_coop_clear_send_owner(job->q, job);
        ipc_rpc_coop_nested_clear(job);
        job->result = result;
        job->state = IPC_RPC_COOP_ST_NEED_REPLY;
}

/*
 * Finish a coop job that was itself started under an outer @n nest (leaf→leaf).
 * Must not use set_result — reply_port is a nest token, not a named port;
 * try_client_reply would treat lookup miss as "client gone" and drop the
 * reply, wedging the real nest waiter.
 */
static void ipc_rpc_coop_job_finish_or_nest(ipc_rpc_coop_job_t* job, i64 result)
{
        if (!job)
                return;
        if (ipc_rpc_is_nest_token(job->reply_port)) {
                u64 cookie = ipc_rpc_nest_token_cookie(job->reply_port);
                Thread_Base* peer = ipc_rpc_nest_peer_lookup(cookie);

                if (!peer
                    || !ipc_rpc_nest_reply_transfer(peer, cookie, result)) {
                        pr_error("[IPC-RPC] nest-outer finish failed "
                                 "cookie=%llu peer=%p result=%ld\n",
                                 (unsigned long long)cookie,
                                 peer,
                                 result);
                }
                ipc_rpc_coop_job_release(job);
                return;
        }
        ipc_rpc_coop_job_set_result(job, result);
}

void ipc_rpc_coop_job_release(ipc_rpc_coop_job_t* job)
{
        struct allocator* alloc = percpu(kallocator);

        if (!job)
                return;
        ipc_rpc_coop_clear_send_owner(job->q, job);
        ipc_rpc_coop_nested_clear(job);
        list_del_init(&job->node);
        if (alloc && alloc->m_free)
                alloc->m_free(alloc, job);
}

static error_t ipc_rpc_coop_enqueue_kmsg(Msg_Data_t* md)
{
        Message_t* msg;
        error_t e;

        if (!md)
                return -E_RENDEZVOS;
        msg = create_message_with_msg(md);
        ref_put(&md->refcount, md->free_data);
        if (!msg)
                return -E_RENDEZVOS;
        e = enqueue_msg_for_send(msg);
        if (e != REND_SUCCESS) {
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return e;
        }
        return REND_SUCCESS;
}

static error_t ipc_rpc_nest_tx_try_send_queued(ipc_rpc_nest_tx_t* tx)
{
        Named_Message_Port_t* server;
        error_t e;

        if (!tx)
                return -E_IN_PARAM;
        if (!tx->server[0])
                return -E_IN_PARAM;
        server = thread_lookup_port(tx->server);
        if (!server)
                return -E_RENDEZVOS;
        e = named_port_try_send_msg(server);
        ref_put(&server->refcount, free_named_message_port_ref);
        return e;
}

static error_t ipc_rpc_nest_tx_deliver_pending(ipc_rpc_nest_tx_t* tx)
{
        error_t e;

        if (!tx || !tx->pending_msg || !tx->callee_thr)
                return -E_IN_PARAM;

        e = ipc_rpc_deliver_owned(tx->callee_thr, tx->pending_msg, false);
        if (e == REND_SUCCESS) {
                tx->pending_msg = NULL;
                tx->queued = false;
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN)
                return -E_REND_AGAIN;
        ref_put(&tx->pending_msg->ms_queue_node.refcount, free_message_ref);
        tx->pending_msg = NULL;
        return e;
}

void ipc_rpc_nest_tx_clear(ipc_rpc_nest_tx_t* tx)
{
        if (!tx)
                return;
        if (tx->cookie)
                ipc_rpc_nest_peer_clear(tx->cookie);
        if (tx->pending_msg) {
                ref_put(&tx->pending_msg->ms_queue_node.refcount,
                        free_message_ref);
                tx->pending_msg = NULL;
        }
        if (tx->callee_thr) {
                ref_put(&tx->callee_thr->refcount, free_thread_ref);
                tx->callee_thr = NULL;
        }
        memset(tx, 0, sizeof(*tx));
}

bool ipc_rpc_nest_resp_decode(const kmsg_t* km, u64* cookie_out,
                              i64* result_out)
{
        i64 cookie_i = 0;
        i64 result = 0;

        if (!km || km->hdr.opcode != IPC_RPC_NEST_RESP_OPCODE)
                return false;
        if (ipc_serial_decode(km->payload,
                              km->hdr.payload_len,
                              IPC_RPC_NEST_RESP_FMT,
                              &cookie_i,
                              &result)
            != REND_SUCCESS)
                return false;
        if (cookie_out)
                *cookie_out = (u64)cookie_i;
        if (result_out)
                *result_out = result;
        return true;
}

error_t ipc_rpc_nest_tx_retry_send(ipc_rpc_nest_tx_t* tx)
{
        error_t e;

        if (!tx || !tx->queued)
                return -E_IN_PARAM;
        if (!tx->callee_thr && !tx->server[0])
                return -E_IN_PARAM;

        e = tx->callee_thr ? ipc_rpc_nest_tx_deliver_pending(tx) :
                             ipc_rpc_nest_tx_try_send_queued(tx);
        if (e == REND_SUCCESS) {
                tx->queued = false;
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN)
                return -E_REND_AGAIN;
        ipc_rpc_nest_tx_clear(tx);
        return e;
}

static error_t ipc_rpc_nest_tx_arm(ipc_rpc_nest_tx_t* tx, u32 service_id,
                                   u32 opcode, const char* fmt, va_list ap,
                                   Msg_Data_t** md_out)
{
        Msg_Data_t* md;
        i64 seq;

        if (tx->cookie || tx->queued)
                return -E_REND_AGAIN;

        memset(tx, 0, sizeof(*tx));
        seq = atomic64_fetch_inc(&ipc_rpc_nest_cookie_seq);
        tx->cookie = (u64)seq + 1u;
        if (!tx->cookie) {
                seq = atomic64_fetch_inc(&ipc_rpc_nest_cookie_seq);
                tx->cookie = (u64)seq + 1u;
        }
        if (!ipc_rpc_format_nest_token(
                    tx->token, sizeof(tx->token), tx->cookie)) {
                ipc_rpc_nest_tx_clear(tx);
                return -E_RENDEZVOS;
        }

        if (!ipc_rpc_nest_peer_register(tx->cookie, get_cpu_current_thread())) {
                pr_error("[IPC-RPC] nest_tx peer table full cookie=%llu\n",
                         (unsigned long long)tx->cookie);
                ipc_rpc_nest_tx_clear(tx);
                return -E_RENDEZVOS;
        }

        md = ipc_kmsg_create_request(service_id, opcode, fmt, tx->token, ap);
        if (!md) {
                ipc_rpc_nest_tx_clear(tx);
                return -E_RENDEZVOS;
        }
        *md_out = md;
        return REND_SUCCESS;
}

static error_t ipc_rpc_nest_tx_prepare(ipc_rpc_nest_tx_t* tx, u32 service_id,
                                       u32 opcode, const char* fmt, va_list ap)
{
        Msg_Data_t* md = NULL;
        error_t e;

        e = ipc_rpc_nest_tx_arm(tx, service_id, opcode, fmt, ap, &md);
        if (e != REND_SUCCESS)
                return e;

        e = ipc_rpc_coop_enqueue_kmsg(md);
        if (e != REND_SUCCESS) {
                ipc_rpc_nest_tx_clear(tx);
                return e;
        }
        tx->queued = true;
        return REND_SUCCESS;
}

static error_t ipc_rpc_nest_tx_finish_send(ipc_rpc_nest_tx_t* tx)
{
        error_t e = tx->callee_thr ? ipc_rpc_nest_tx_deliver_pending(tx) :
                                     ipc_rpc_nest_tx_try_send_queued(tx);

        if (e == REND_SUCCESS) {
                tx->queued = false;
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN)
                return -E_REND_AGAIN;
        ipc_rpc_nest_tx_clear(tx);
        return e;
}

error_t ipc_rpc_nest_tx_start(ipc_rpc_nest_tx_t* tx, const char* server_port,
                              u32 opcode, const char* fmt, ...)
{
        Named_Message_Port_t* server;
        va_list ap;
        error_t e;

        if (!tx || !server_port || !fmt)
                return -E_IN_PARAM;

        server = thread_lookup_port(server_port);
        if (!server)
                return -E_RENDEZVOS;

        va_start(ap, fmt);
        e = ipc_rpc_nest_tx_prepare(tx, server->service_id, opcode, fmt, ap);
        va_end(ap);
        ref_put(&server->refcount, free_named_message_port_ref);
        if (e != REND_SUCCESS)
                return e;

        strncpy(tx->server, server_port, sizeof(tx->server) - 1u);
        tx->server[sizeof(tx->server) - 1u] = '\0';
        return ipc_rpc_nest_tx_finish_send(tx);
}

static error_t ipc_rpc_nest_tx_prepare_thr(ipc_rpc_nest_tx_t* tx,
                                           u32 service_id, u32 opcode,
                                           const char* fmt, va_list ap)
{
        Msg_Data_t* md = NULL;
        Message_t* msg;
        error_t e;

        e = ipc_rpc_nest_tx_arm(tx, service_id, opcode, fmt, ap, &md);
        if (e != REND_SUCCESS)
                return e;

        /* deliver_to stages send_pending_msg; do not enqueue_msg_for_send. */
        msg = create_message_with_msg(md);
        ref_put(&md->refcount, md->free_data);
        if (!msg) {
                ipc_rpc_nest_tx_clear(tx);
                return -E_RENDEZVOS;
        }
        tx->pending_msg = msg;
        tx->queued = true;
        return REND_SUCCESS;
}

error_t ipc_rpc_nest_tx_start_thr(ipc_rpc_nest_tx_t* tx,
                                  Thread_Base* callee_thr, u32 service_id,
                                  u32 opcode, const char* fmt, ...)
{
        va_list ap;
        error_t e;

        if (!tx || !callee_thr || !fmt)
                return -E_IN_PARAM;
        if (!ref_get_not_zero(&callee_thr->refcount))
                return -E_RENDEZVOS;

        va_start(ap, fmt);
        e = ipc_rpc_nest_tx_prepare_thr(tx, service_id, opcode, fmt, ap);
        va_end(ap);
        if (e != REND_SUCCESS) {
                ref_put(&callee_thr->refcount, free_thread_ref);
                return e;
        }

        tx->callee_thr = callee_thr;
        return ipc_rpc_nest_tx_finish_send(tx);
}

error_t ipc_rpc_coop_nested_call_va(ipc_rpc_coop_job_t* job,
                                    const char* server_port_name,
                                    u32 req_opcode, const char* req_fmt,
                                    va_list ap)
{
        Named_Message_Port_t* server;
        Msg_Data_t* md;
        error_t e;

        if (!job || !job->q || !server_port_name || !req_fmt)
                return -E_IN_PARAM;

        if (job->q->send_owner && job->q->send_owner != job)
                return -E_REND_AGAIN;

        if (job->state == IPC_RPC_COOP_ST_NESTED_SEND
            && job->reply_payload_queued && job->q->send_owner == job) {
                server = thread_lookup_port(job->nested_server);
                if (!server)
                        return -E_RENDEZVOS;
                e = named_port_try_send_msg(server);
                ref_put(&server->refcount, free_named_message_port_ref);
                if (e == REND_SUCCESS) {
                        job->reply_payload_queued = false;
                        job->q->send_owner = NULL;
                        job->state = IPC_RPC_COOP_ST_NESTED_RECV;
                        return REND_SUCCESS;
                }
                if (e == -E_REND_AGAIN)
                        return -E_REND_AGAIN;
                ipc_rpc_coop_clear_send_owner(job->q, job);
                return e;
        }

        if (job->state != IPC_RPC_COOP_ST_NONE)
                return -E_REND_AGAIN;

        /*
         * Cookie must be unique across CPUs: VFS data and leaf (FAT→blk)
         * allocate concurrently. Non-atomic ++ duplicated cookies, stole
         * peer slots, and wedged nest replies (unreachable IPC).
         */
        {
                i64 seq = atomic64_fetch_inc(&ipc_rpc_nest_cookie_seq);

                job->nest_cookie = (u64)seq + 1u;
                if (!job->nest_cookie) {
                        seq = atomic64_fetch_inc(&ipc_rpc_nest_cookie_seq);
                        job->nest_cookie = (u64)seq + 1u;
                }
        }
        if (!ipc_rpc_format_nest_token(job->nest_token,
                                       sizeof(job->nest_token),
                                       job->nest_cookie)) {
                ipc_rpc_coop_nested_clear(job);
                return -E_RENDEZVOS;
        }

        server = thread_lookup_port(server_port_name);
        if (!server) {
                ipc_rpc_coop_nested_clear(job);
                return -E_RENDEZVOS;
        }

        /* Peer before enqueue so a fast nest reply cannot miss the table. */
        if (!ipc_rpc_nest_peer_register(job->nest_cookie,
                                        get_cpu_current_thread())) {
                pr_error("[IPC-RPC] nest peer table full cookie=%llu\n",
                         (unsigned long long)job->nest_cookie);
                ref_put(&server->refcount, free_named_message_port_ref);
                ipc_rpc_coop_nested_clear(job);
                return -E_RENDEZVOS;
        }

        md = ipc_kmsg_create_request(
                server->service_id, req_opcode, req_fmt, job->nest_token, ap);
        if (!md) {
                ref_put(&server->refcount, free_named_message_port_ref);
                ipc_rpc_coop_nested_clear(job);
                return -E_RENDEZVOS;
        }

        e = ipc_rpc_coop_enqueue_kmsg(md);
        if (e != REND_SUCCESS) {
                ref_put(&server->refcount, free_named_message_port_ref);
                ipc_rpc_coop_nested_clear(job);
                return e;
        }

        strncpy(job->nested_server,
                server_port_name,
                sizeof(job->nested_server) - 1u);
        job->nested_server[sizeof(job->nested_server) - 1u] = '\0';
        job->reply_payload_queued = true;
        job->q->send_owner = job;
        job->state = IPC_RPC_COOP_ST_NESTED_SEND;

        e = named_port_try_send_msg(server);
        ref_put(&server->refcount, free_named_message_port_ref);
        if (e == REND_SUCCESS) {
                job->reply_payload_queued = false;
                job->q->send_owner = NULL;
                job->state = IPC_RPC_COOP_ST_NESTED_RECV;
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN)
                return -E_REND_AGAIN;

        ipc_rpc_coop_clear_send_owner(job->q, job);
        ipc_rpc_coop_nested_clear(job);
        job->state = IPC_RPC_COOP_ST_NONE;
        return e;
}

error_t ipc_rpc_coop_nested_call(ipc_rpc_coop_job_t* job,
                                 const char* server_port_name, u32 req_opcode,
                                 const char* req_fmt, ...)
{
        va_list ap;
        error_t e;

        va_start(ap, req_fmt);
        e = ipc_rpc_coop_nested_call_va(
                job, server_port_name, req_opcode, req_fmt, ap);
        va_end(ap);
        return e;
}

static error_t ipc_rpc_coop_try_client_reply(ipc_rpc_coop_job_t* job,
                                             u32 module, u32 resp_opcode,
                                             const char* resp_fmt)
{
        Named_Message_Port_t* reply_port;
        Msg_Data_t* md;
        error_t e;
        const char* rfmt = resp_fmt ? resp_fmt : IPC_RPC_RESP_FMT_DEFAULT;

        if (!job || job->state != IPC_RPC_COOP_ST_NEED_REPLY || !job->q)
                return -E_IN_PARAM;

        if (job->q->send_owner && job->q->send_owner != job)
                return -E_REND_AGAIN;

        if (!job->reply_payload_queued) {
                reply_port = thread_lookup_port(job->reply_port);
                if (!reply_port) {
                        /* Client gone — drop job. */
                        return REND_SUCCESS;
                }
                ref_put(&reply_port->refcount, free_named_message_port_ref);

                md = kmsg_create(module, resp_opcode, rfmt, job->result);
                if (!md)
                        return -E_RENDEZVOS;
                e = ipc_rpc_coop_enqueue_kmsg(md);
                if (e != REND_SUCCESS)
                        return e;
                job->reply_payload_queued = true;
                job->q->send_owner = job;
        }

        reply_port = thread_lookup_port(job->reply_port);
        if (!reply_port) {
                ipc_rpc_coop_clear_send_owner(job->q, job);
                return REND_SUCCESS;
        }

        e = named_port_try_send_msg(reply_port);
        ref_put(&reply_port->refcount, free_named_message_port_ref);
        if (e == REND_SUCCESS || e == -E_REND_PORT_CLOSED) {
                job->reply_payload_queued = false;
                job->q->send_owner = NULL;
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN)
                return -E_REND_AGAIN;
        if (e == -E_REND_NO_MSG) {
                ipc_rpc_coop_clear_send_owner(job->q, job);
                return -E_REND_NO_MSG;
        }
        ipc_rpc_coop_clear_send_owner(job->q, job);
        return e;
}

bool ipc_rpc_coop_try_apply_nest_resp(ipc_rpc_coop_queue_t* q, Message_t* msg)
{
        const kmsg_t* km;
        i64 cookie_i = 0;
        i64 nested_result = 0;
        u64 cookie;
        struct list_entry* pos;
        struct list_entry* n;

        if (!q || !msg)
                return false;

        km = kmsg_from_msg(msg);
        if (!km || km->hdr.opcode != IPC_RPC_NEST_RESP_OPCODE)
                return false;

        if (ipc_serial_decode(km->payload,
                              km->hdr.payload_len,
                              IPC_RPC_NEST_RESP_FMT,
                              &cookie_i,
                              &nested_result)
            != REND_SUCCESS) {
                return true; /* consume corrupt nest reply */
        }

        cookie = (u64)cookie_i;
        list_for_each_safe(pos, n, &q->jobs)
        {
                ipc_rpc_coop_job_t* job =
                        list_entry(pos, ipc_rpc_coop_job_t, node);

                if (job->state != IPC_RPC_COOP_ST_NESTED_RECV
                    || job->nest_cookie != cookie)
                        continue;

                job->nested_result = nested_result;
                ipc_rpc_coop_nested_clear(job);
                job->state = IPC_RPC_COOP_ST_NONE;
                if (job->q && job->q->resume_fn)
                        job->q->resume_fn(
                                job, nested_result, job->q->resume_ctx);
                else
                        ipc_rpc_coop_job_finish_or_nest(job, nested_result);
                return true;
        }

        /*
         * Orphan nest reply (no matching job) — still drop the peer slot so
         * a lost/stolen cookie cannot permanently fill the 64-entry table
         * and block later nests (unreachable IPC under load).
         */
        ipc_rpc_nest_peer_clear(cookie);
        return true;
}

void ipc_rpc_coop_queue_poll(ipc_rpc_coop_queue_t* q, u32 module,
                             u32 resp_opcode, const char* resp_fmt)
{
        struct list_entry* pos;
        struct list_entry* n;

        if (!q || !q->inited)
                return;

        list_for_each_safe(pos, n, &q->jobs)
        {
                ipc_rpc_coop_job_t* job =
                        list_entry(pos, ipc_rpc_coop_job_t, node);
                error_t e;

                if (job->state == IPC_RPC_COOP_ST_NESTED_SEND) {
                        Named_Message_Port_t* server;

                        if (q->send_owner != job)
                                continue;
                        server = thread_lookup_port(job->nested_server);
                        if (!server) {
                                ipc_rpc_coop_clear_send_owner(q, job);
                                ipc_rpc_coop_nested_clear(job);
                                job->state = IPC_RPC_COOP_ST_NONE;
                                ipc_rpc_coop_job_finish_or_nest(job,
                                                                -LINUX_EIO);
                                continue;
                        }
                        e = named_port_try_send_msg(server);
                        ref_put(&server->refcount, free_named_message_port_ref);
                        if (e == REND_SUCCESS) {
                                job->reply_payload_queued = false;
                                q->send_owner = NULL;
                                job->state = IPC_RPC_COOP_ST_NESTED_RECV;
                        } else if (e != -E_REND_AGAIN) {
                                ipc_rpc_coop_clear_send_owner(q, job);
                                ipc_rpc_coop_nested_clear(job);
                                job->state = IPC_RPC_COOP_ST_NONE;
                                ipc_rpc_coop_job_finish_or_nest(job,
                                                                -LINUX_EIO);
                        }
                        continue;
                }

                if (job->state == IPC_RPC_COOP_ST_NESTED_RECV) {
                        /*
                         * Nest reply is transfer'd onto this thread's recv
                         * queue; coop_server_loop drains + try_apply_nest_resp.
                         */
                        continue;
                }

                if (job->state == IPC_RPC_COOP_ST_NEED_REPLY) {
                        e = ipc_rpc_coop_try_client_reply(
                                job, module, resp_opcode, resp_fmt);
                        if (e == REND_SUCCESS)
                                ipc_rpc_coop_job_release(job);
                        /* AGAIN / NO_MSG: keep for next poll */
                }
        }
}

/*
 * Accept one non-nest inbox message into a job.
 * @port_io non-NULL: listen drain — PORT_CLOSED refreshes listen and returns
 * true. NULL: data-plane inbox — drop PORT_CLOSED.
 */
static bool ipc_rpc_coop_accept_one(Named_Message_Port_t** port_io,
                                    const char* listen_port_name,
                                    u32 service_id, u32 resp_opcode,
                                    const char* resp_fmt,
                                    ipc_rpc_coop_handler_t handler,
                                    ipc_rpc_coop_queue_t* q, Message_t* msg)
{
        const kmsg_t* km;
        const char* reply_name;
        ipc_rpc_coop_job_t* job;
        i64 result = 0;
        ipc_rpc_coop_disp_t disp;

        if (linux_ipc_kmsg_is_port_closed(service_id, msg)) {
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                if (port_io && *port_io && listen_port_name) {
                        ref_put(&(*port_io)->refcount,
                                free_named_message_port_ref);
                        *port_io = ipc_server_coop_lookup(listen_port_name);
                        return true;
                }
                return false;
        }

        km = kmsg_from_msg(msg);
        if (!km || km->hdr.module != service_id) {
                ipc_rpc_reply(
                        km, NULL, service_id, resp_opcode, resp_fmt, -LINUX_EIO);
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return false;
        }

        reply_name =
                ipc_serial_payload_reply_port(km->payload, km->hdr.payload_len);
        job = ipc_rpc_coop_job_create(q, reply_name);
        if (!job) {
                ipc_rpc_reply(km,
                              reply_name,
                              service_id,
                              resp_opcode,
                              resp_fmt,
                              -LINUX_ENOMEM);
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return false;
        }

        disp = handler(job, km->hdr.opcode, km, &result);
        if (disp == IPC_RPC_COOP_REPLIED) {
                ipc_rpc_coop_job_release(job);
        } else if (disp == IPC_RPC_COOP_HANDLED) {
                if (job->state != IPC_RPC_COOP_ST_NEED_REPLY)
                        ipc_rpc_coop_job_set_result(job, result);
                ipc_rpc_coop_queue_poll(q, service_id, resp_opcode, resp_fmt);
        }

        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
        return false;
}

static void ipc_rpc_coop_drain_recv(Named_Message_Port_t** port_io,
                                    const char* listen_port_name,
                                    u32 service_id, u32 resp_opcode,
                                    const char* resp_fmt,
                                    ipc_rpc_coop_handler_t handler,
                                    ipc_rpc_coop_queue_t* q)
{
        while (1) {
                Message_t* msg = dequeue_recv_msg();

                if (!msg)
                        return;
                if (ipc_rpc_coop_try_apply_nest_resp(q, msg)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        continue;
                }
                if (ipc_rpc_coop_accept_one(port_io,
                                            listen_port_name,
                                            service_id,
                                            resp_opcode,
                                            resp_fmt,
                                            handler,
                                            q,
                                            msg))
                        return;
        }
}

/* Shared engine turn for leaf listen and cd data. Returns true if work parked.
 */
static bool ipc_rpc_coop_engine_step(
        Named_Message_Port_t** port_io, const char* listen_port_name,
        u32 service_id, u32 resp_opcode, const char* resp_fmt,
        ipc_rpc_coop_handler_t handler, ipc_rpc_coop_queue_t* q,
        ipc_server_poll_fn_t poll_extra, void* poll_extra_ctx)
{
        bool parked;

        ipc_rpc_coop_queue_poll(q, service_id, resp_opcode, resp_fmt);
        ipc_rpc_coop_drain_recv(port_io,
                                listen_port_name,
                                service_id,
                                resp_opcode,
                                resp_fmt,
                                handler,
                                q);
        ipc_rpc_coop_queue_poll(q, service_id, resp_opcode, resp_fmt);
        parked = !list_empty(&q->jobs);
        if (poll_extra)
                parked = poll_extra(poll_extra_ctx) || parked;
        return parked;
}

/*
 * Known-peer forward after dequeue_recv_msg: core ipc_system_deliver_to only
 * (18§1.5 / 20§7.3 — do not enqueue_msg_for_send a recv-dequeued Message_t).
 */
static void ipc_rpc_cd_forward_to_data(Thread_Base* data, Message_t* msg)
{
        error_t e;

        if (!data || !msg) {
                if (msg)
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                return;
        }

        for (;;) {
                e = ipc_system_deliver_to(data, msg, false);
                if (e == REND_SUCCESS)
                        return;
                if (e == -E_REND_AGAIN) {
                        schedule(percpu(core_tm));
                        continue;
                }
                pr_error("[IPC-RPC] cd forward failed err=%d\n", (int)e);
                return;
        }
}

void ipc_rpc_coop_server_loop(const char* listen_port_name, u32 service_id,
                              u32 resp_opcode, const char* resp_fmt,
                              ipc_rpc_coop_handler_t handler,
                              ipc_rpc_coop_queue_t* q,
                              ipc_server_poll_fn_t poll_extra,
                              void* poll_extra_ctx)
{
        Named_Message_Port_t* port;

        if (!listen_port_name || !handler || !q)
                return;

        if (!q->inited)
                ipc_rpc_coop_queue_init(q);

        port = ipc_server_coop_lookup(listen_port_name);
        pr_info("[IPC-RPC] coop server loop on '%s' service_id=%u\n",
                listen_port_name,
                service_id);

        while (1) {
                error_t ret;
                bool parked;

                parked = ipc_rpc_coop_engine_step(&port,
                                                  listen_port_name,
                                                  service_id,
                                                  resp_opcode,
                                                  resp_fmt,
                                                  handler,
                                                  q,
                                                  poll_extra,
                                                  poll_extra_ctx);

                ret = named_port_try_recv_msg(port);
                if (ret == -E_REND_PORT_CLOSED) {
                        ref_put(&port->refcount, free_named_message_port_ref);
                        port = ipc_server_coop_lookup(listen_port_name);
                        continue;
                }
                if (ret != REND_SUCCESS) {
                        if (parked) {
                                schedule(percpu(core_tm));
                                continue;
                        }
                        ret = named_port_recv_msg(port);
                        if (ret == -E_REND_PORT_CLOSED) {
                                ref_put(&port->refcount,
                                        free_named_message_port_ref);
                                port = ipc_server_coop_lookup(listen_port_name);
                                continue;
                        }
                        if (ret != REND_SUCCESS)
                                continue;
                }

                (void)ipc_rpc_coop_engine_step(&port,
                                               listen_port_name,
                                               service_id,
                                               resp_opcode,
                                               resp_fmt,
                                               handler,
                                               q,
                                               poll_extra,
                                               poll_extra_ctx);
        }
}

void ipc_rpc_cd_data_loop(u32 service_id, u32 resp_opcode, const char* resp_fmt,
                          ipc_rpc_coop_handler_t handler,
                          ipc_rpc_coop_queue_t* q,
                          ipc_server_poll_fn_t poll_extra, void* poll_extra_ctx,
                          Thread_Base** data_thread_slot)
{
        Thread_Base* self;

        if (!handler || !q)
                return;

        if (!q->inited)
                ipc_rpc_coop_queue_init(q);

        self = get_cpu_current_thread();
        if (data_thread_slot)
                *data_thread_slot = self;

        pr_info("[IPC-RPC] cd data loop service_id=%u\n", service_id);

        while (1) {
                bool inbox;

                (void)ipc_rpc_coop_engine_step(NULL,
                                               NULL,
                                               service_id,
                                               resp_opcode,
                                               resp_fmt,
                                               handler,
                                               q,
                                               poll_extra,
                                               poll_extra_ctx);

                inbox = self
                        && atomic64_load((volatile const u64*)&self
                                                 ->recv_pending_cnt.counter)
                                   != 0;
                if (inbox)
                        continue;
                schedule(percpu(core_tm));
        }
}

void ipc_rpc_cd_control_loop(const char* listen_port_name,
                             Thread_Base** data_thread_slot)
{
        Named_Message_Port_t* port;

        if (!listen_port_name || !data_thread_slot)
                return;

        port = ipc_server_coop_lookup(listen_port_name);
        pr_info("[IPC-RPC] cd control loop on '%s'\n", listen_port_name);

        while (1) {
                error_t ret;
                Message_t* msg;
                Thread_Base* data;

                data = *data_thread_slot;
                if (!data) {
                        schedule(percpu(core_tm));
                        continue;
                }

                ret = named_port_recv_msg(port);
                if (ret == -E_REND_PORT_CLOSED) {
                        ref_put(&port->refcount, free_named_message_port_ref);
                        port = ipc_server_coop_lookup(listen_port_name);
                        continue;
                }
                if (ret != REND_SUCCESS)
                        continue;

                while ((msg = dequeue_recv_msg()) != NULL) {
                        if (linux_ipc_kmsg_is_port_closed(port->service_id,
                                                          msg)) {
                                ref_put(&msg->ms_queue_node.refcount,
                                        free_message_ref);
                                ref_put(&port->refcount,
                                        free_named_message_port_ref);
                                port = ipc_server_coop_lookup(listen_port_name);
                                break;
                        }
                        ipc_rpc_cd_forward_to_data(data, msg);
                }
        }
}
