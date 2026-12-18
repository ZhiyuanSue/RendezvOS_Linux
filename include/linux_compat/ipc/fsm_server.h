#ifndef _LINUX_COMPAT_IPC_FSM_SERVER_H_
#define _LINUX_COMPAT_IPC_FSM_SERVER_H_

/*
 * FSM kernel Server runtime (mandatory waiters).
 * Spec: doc/linux_compat/protocols/FSM_SERVER.md
 *        doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md (FSM section)
 *
 * Built on core: dequeue_recv_msg, schedule, ipc_system_deliver_to,
 * kmsg_create / create_message_with_msg. No business opcodes here.
 */

#include <common/stdarg.h>
#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/task/thread.h>

#define IPC_FSM_CALLEE_SLOTS 16u

typedef struct ipc_fsm_callee {
        char name[64];
        Thread_Base *thr;
        bool used;
} ipc_fsm_callee_t;

typedef struct ipc_fsm_server {
        Thread_Base *data_thr;
        u32 service_id; /* kmsg.hdr.module for posts to this server */
        ipc_fsm_callee_t callees[IPC_FSM_CALLEE_SLOTS];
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

/* Data plane: never returns. Empty inbox → idle (optional) → schedule. */
void ipc_fsm_data_loop(ipc_fsm_server_t *srv, ipc_fsm_dispatch_fn dispatch,
                       void *ctx, ipc_fsm_idle_fn idle);

/*
 * Control plane: blocking recv on @listen_name; each accepted message
 * forwarded with ipc_system_deliver_to(srv->data_thr). Sets *data_slot when
 * non-NULL (same pointer srv->data_thr). Caller must have started data
 * thread and filled srv->data_thr first.
 */
void ipc_fsm_control_forward_loop(const char *listen_name,
                                  ipc_fsm_server_t *srv);

/* Register / lookup callee thread (control or early init). */
error_t ipc_fsm_callee_register(ipc_fsm_server_t *srv, const char *name,
                                Thread_Base *thr);
Thread_Base *ipc_fsm_callee_lookup(ipc_fsm_server_t *srv, const char *name);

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
