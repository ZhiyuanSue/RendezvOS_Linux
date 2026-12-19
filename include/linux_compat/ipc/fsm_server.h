#ifndef _LINUX_COMPAT_IPC_FSM_SERVER_H_
#define _LINUX_COMPAT_IPC_FSM_SERVER_H_

/*
 * FSM kernel Server runtime (mandatory waiters).
 * Spec: doc/linux_compat/protocols/FSM_SERVER.md
 *        doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md (FSM section)
 *
 * Built on core: dequeue_recv_msg, schedule, ipc_system_deliver_to,
 * kmsg_create / create_message_with_msg. No business opcodes here.
 *
 * Data thread has no port. Named listen is rendezvous only (discovery,
 * BIND, public clients). BIND/register exchanges data Thread_Base *.
 */

#include <common/stdarg.h>
#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/task/thread.h>

/* Control-plane BIND: caller asks for the callee data-thread capability. */
#define IPC_FSM_OP_BIND ((u32)(KMSG_OP_SYSTEM_END + 0x3cu))

typedef struct ipc_fsm_server {
        Thread_Base *data_thr;
        u32 service_id; /* kmsg.hdr.module for posts to this server */
        volatile bool stop; /* cooperative exit for umount/teardown */
} ipc_fsm_server_t;

/*
 * Per-message dispatch. @km may be NULL if carrier is not kmsg.
 * Handler owns @msg ref until it ref_put's it (or framework does after
 * return — see ipc_fsm_data_loop: framework always ref_put after dispatch).
 */
typedef void (*ipc_fsm_dispatch_fn)(ipc_fsm_server_t *srv, void *ctx,
                                    Message_t *msg, const kmsg_t *km);

void ipc_fsm_server_init(ipc_fsm_server_t *srv, u32 service_id);

/*
 * Optional idle hook: empty inbox, before schedule. Return true if the
 * server made progress (e.g. polled a completed virtqueue) so the loop
 * should retry without yielding. Device leaves use this when an IRQ may
 * have been missed; pass NULL when unused.
 */
typedef bool (*ipc_fsm_idle_fn)(ipc_fsm_server_t *srv, void *ctx);

/* Data plane: empty inbox → idle (optional) → schedule. Returns when stop. */
void ipc_fsm_data_loop(ipc_fsm_server_t *srv, ipc_fsm_dispatch_fn dispatch,
                       void *ctx, ipc_fsm_idle_fn idle);

/*
 * Control plane: blocking recv on named @listen_name.
 * BIND replies with "pu" (srv->data_thr, service_id); other messages are
 * forwarded with ipc_rpc_deliver_owned(srv->data_thr) so named public clients
 * still work. Caller must have started data thread and filled srv->data_thr
 * first.
 */
void ipc_fsm_control_forward_loop(const char *listen_name,
                                  ipc_fsm_server_t *srv);

/*
 * Blocking BIND to a callee named listen. Returns the callee data thread
 * with an extra ref (drop with free_thread_ref). Optional @service_id_out
 * receives the callee listen service_id for nest kmsg.hdr.module.
 * Pre-loop / control only — data thread must not call this from the inbox loop.
 */
Thread_Base *ipc_fsm_bind_named(const char *listen_name, u32 *service_id_out);

/*
 * Post a kmsg to the data thread inbox (ISR-safe with use_system_proxy).
 * On failure returns error and does not consume caller-owned buffers inside
 * fmt args; message alloc failures return -E_REND_NO_MEM / AGAIN.
 */
error_t ipc_fsm_post_to_data(ipc_fsm_server_t *srv, u32 opcode, const char *fmt,
                             ...);
error_t ipc_fsm_post_to_data_va(ipc_fsm_server_t *srv, u32 opcode,
                                const char *fmt, va_list ap);

/* Deliver an already-built Message_t to data (ownership transferred on OK). */
error_t ipc_fsm_deliver_msg_to_data(ipc_fsm_server_t *srv, Message_t *msg);

#endif /* _LINUX_COMPAT_IPC_FSM_SERVER_H_ */
