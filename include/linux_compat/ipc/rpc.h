#ifndef _LINUX_COMPAT_IPC_RPC_H_
#define _LINUX_COMPAT_IPC_RPC_H_

#include <common/dsa/list.h>
#include <common/stdarg.h>
#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/ipc/port_naming.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/task/thread.h>

/*
 * Compat RPC / server runtime on core IPC
 * (send/recv/try/transfer/system_deliver/kmsg/thread inbox).
 *
 * ========================================================================
 * MANDATORY: FSM (state-machine) kernel Server
 * Canonical write-up: doc/linux_compat/protocols/IPC_RPC_FRAMEWORK.md §顶栏
 * ========================================================================
 *
 * Call chain example: user thread → VFS → FS → block driver.
 * - User thread (sync syscall) MAY block waiting for a reply.
 * - Any Server that must wait for an event (callee reply, device I/O, …)
 *   MUST run as a state machine: control thread (callee registration) +
 *   data thread (single inbox loop). Caller requests and callee replies are
 *   equal inbox messages; discriminate by opcode/layout only. To wait, encode
 *   resume point + context into the outbound message, send without blocking,
 *   then handle the next inbox message. Pure in-memory paths (e.g. cpio) that
 *   never wait are exempt from the FSM wait discipline.
 * - Data thread must NOT block in recv_msg(reply) or unbounded device wait.
 * - Device leaf: IRQ → kmsg to data inbox (same dispatch as caller reqs).
 * - Design message meanings and payload layouts first; many send breakpoints
 *   ⇒ explicit FSM states. See fsm_server.h / protocols/FSM_SERVER.md.
 *
 * Transitional APIs (no per-message OS worker pool):
 *   ipc_server_coop_loop      — one-way listen
 *   ipc_rpc_coop_server_loop  — request–reply, single listen thread (leaf)
 *   ipc_rpc_cd_*              — request–reply, control listen + data inbox
 *
 * Nested (FSM): request = `ipc_system_deliver_to` callee **data thread**
 * (`ipc_rpc_nest_tx_start_thr`) after BIND/register; named listen try_send
 * remains for sync leaves without a data thread. Reply = nest token + transfer
 * to the nest-caller thread (data plane drains inbox).
 */

#define IPC_RPC_RESP_OPCODE_DEFAULT 0u
#define IPC_RPC_RESP_FMT_DEFAULT    "q"

/* Scan ipc_serial TLV payload for the last 't' (reply port name). */
const char* ipc_serial_payload_reply_port(const u8* payload, u32 len);

void ipc_rpc_drain_recv_queue(void);

/*
 * Format "<prefix><pid>" into buf (uses proc_format_pid). Returns total length
 * or 0 on error.
 */
size_t ipc_rpc_format_port_name(char* buf, size_t bufsize, const char* prefix,
                                pid_t pid);

/*
 * Lookup a named port, or create_named + register on global_port_table.
 * Drop with @c free_named_message_port_ref.
 */
Named_Message_Port_t* ipc_rpc_port_lookup_or_create(const char* port_name);

/*
 * Deliver @msg to @receiver with caller-held ownership.
 * Extra ref covers core deliver_to post-stage drop. SUCCESS consumes the
 * caller's ref. Failure leaves the caller holding the original ref.
 * Receiver-exit AGAIN is mapped to -E_RENDEZVOS (not retryable).
 */
error_t ipc_rpc_deliver_owned(Thread_Base* receiver, Message_t* msg,
                              bool use_system_proxy);

/*
 * Remove a globally registered RPC client port by name prefix + pid
 * (idempotent).
 */
void ipc_rpc_unregister_port_by_pid(const char* prefix, pid_t pid);

/* Remove one registered port by exact name (idempotent). */
void ipc_rpc_unregister_port_name(const char* port_name);

/*
 * Blocking RPC: variadic args match @req_fmt; reply port TLV 't' appended.
 * Response uses @resp_opcode + @resp_fmt (VFS passes KMSG_OP_VFS_RESP / "q").
 *
 * Interruptible: -EINTR only if a deliverable signal is pending *before*
 * send_msg(server). After the request is committed, the call always waits for
 * the reply (or reply-port close); IPC_RECV_INTERRUPT is drained, never used
 * to abandon recv (that wedges single-threaded send_msg(reply) servers).
 */
i64 ipc_rpc_call_va(Named_Message_Port_t* server_port,
                    Named_Message_Port_t* reply_port, u32 req_opcode,
                    const char* req_fmt, u32 resp_opcode, const char* resp_fmt,
                    va_list ap);

/*
 * Same post-commit wait as ipc_rpc_call_va, but never returns -EINTR even
 * before send (kernel-internal completion RPCs, e.g. VFS).
 */
i64 ipc_rpc_call_va_uninterruptible(Named_Message_Port_t* server_port,
                                    Named_Message_Port_t* reply_port,
                                    u32 req_opcode, const char* req_fmt,
                                    u32 resp_opcode, const char* resp_fmt,
                                    va_list ap);

/* Convenience: response opcode 0, format "q". */
i64 ipc_rpc_call(Named_Message_Port_t* server_port,
                 Named_Message_Port_t* reply_port, u32 req_opcode,
                 const char* req_fmt, ...);

i64 ipc_rpc_call_named_va(const char* server_port_name,
                          Named_Message_Port_t* reply_port, u32 req_opcode,
                          const char* req_fmt, u32 resp_opcode,
                          const char* resp_fmt, va_list ap);

i64 ipc_rpc_call_named(const char* server_port_name,
                       Named_Message_Port_t* reply_port, u32 req_opcode,
                       const char* req_fmt, ...);

i64 ipc_rpc_call_named_uninterruptible(const char* server_port_name,
                                       Named_Message_Port_t* reply_port,
                                       u32 req_opcode, const char* req_fmt,
                                       ...);

/* Blocking rendezvous reply (default for all live request–reply servers). */
bool ipc_rpc_send_reply(u32 module, u32 resp_opcode, const char* resp_fmt,
                        const char* reply_port_name, i64 result);

void ipc_rpc_reply(const kmsg_t* km, const char* reply_port_name, u32 module,
                   u32 resp_opcode, const char* resp_fmt, i64 result);

typedef void (*ipc_server_message_fn_t)(Message_t* msg, u32 service_id);

/*
 * Advance parked work between accepts (EXIT_NOTIFY try_send, etc.).
 * Return true if parked work remains that may need a yield (peer progress)
 * before the next recv — coop_loop then schedule() instead of blocking
 * recv_msg. Must not busy-spin without schedule.
 */
typedef bool (*ipc_server_poll_fn_t)(void* ctx);

/*
 * Cooperative one-way listen (clean_server reference). Not a worker pool.
 */
void ipc_server_coop_loop(const char* listen_port_name,
                          ipc_server_message_fn_t on_message,
                          ipc_server_poll_fn_t poll_pending, void* poll_ctx);

/* ========================================================================
 * Request–reply engine (shared by leaf listen and cd data plane)
 *
 * send_msg_queue / send_pending is one slot: send_owner serializes in-flight
 * nest send. Nested FSM request = deliver_to callee data thread; named listen
 * try_send remains for sync leaves. Nested reply = @n cookie + transfer to the
 * nest-caller thread (must be draining inbox, not blocking recv_msg).
 * ======================================================================== */

#define IPC_RPC_NEST_RESP_OPCODE 0xFFFDu
#define IPC_RPC_NEST_RESP_FMT    "qq" /* cookie, result */
#define IPC_RPC_NEST_TOKEN_PFX   "@n"

typedef enum {
        IPC_RPC_COOP_ST_NONE = 0,
        IPC_RPC_COOP_ST_NEED_REPLY,
        IPC_RPC_COOP_ST_NESTED_SEND,
        IPC_RPC_COOP_ST_NESTED_RECV,
} ipc_rpc_coop_job_state_t;

typedef enum {
        IPC_RPC_COOP_HANDLED = 0, /* framework replies with *result_out */
        IPC_RPC_COOP_PARKED = 1, /* nested / cookie; no auto-reply */
        IPC_RPC_COOP_REPLIED = 2, /* handler already replied; release only */
} ipc_rpc_coop_disp_t;

struct ipc_rpc_coop_queue;
struct ipc_rpc_coop_job;

typedef struct ipc_rpc_coop_job {
        struct list_entry node;
        struct ipc_rpc_coop_queue* q;
        ipc_rpc_coop_job_state_t state;
        char reply_port[PORT_NAME_LEN_MAX];
        i64 result;
        void* cookie;
        char nested_server[PORT_NAME_LEN_MAX];
        u64 nest_cookie;
        char nest_token[PORT_NAME_LEN_MAX];
        i64 nested_result;
        bool reply_payload_queued;
} ipc_rpc_coop_job_t;

typedef struct ipc_rpc_coop_queue {
        struct list_entry jobs;
        bool inited;
        ipc_rpc_coop_job_t* send_owner;
        void (*resume_fn)(ipc_rpc_coop_job_t* job, i64 nested_result,
                          void* ctx);
        void* resume_ctx;
} ipc_rpc_coop_queue_t;

typedef ipc_rpc_coop_disp_t (*ipc_rpc_coop_handler_t)(ipc_rpc_coop_job_t* job,
                                                      u32 opcode,
                                                      const kmsg_t* km,
                                                      i64* result_out);

void ipc_rpc_coop_queue_init(ipc_rpc_coop_queue_t* q);
void ipc_rpc_coop_queue_set_resume(ipc_rpc_coop_queue_t* q,
                                   void (*resume_fn)(ipc_rpc_coop_job_t* job,
                                                     i64 nested_result,
                                                     void* ctx),
                                   void* resume_ctx);
ipc_rpc_coop_job_t* ipc_rpc_coop_job_create(ipc_rpc_coop_queue_t* q,
                                            const char* reply_port);
void ipc_rpc_coop_job_set_result(ipc_rpc_coop_job_t* job, i64 result);
void ipc_rpc_coop_job_release(ipc_rpc_coop_job_t* job);

bool ipc_rpc_is_nest_token(const char* name);
u64 ipc_rpc_nest_token_cookie(const char* name);

/* Leaf → nest caller: enqueue + ipc_transfer_message (peer drains inbox). */
bool ipc_rpc_nest_reply_transfer(Thread_Base* peer, u64 cookie, i64 result);

/*
 * Finish a leaf/FSM job toward its caller: @reply is either @n<cookie> (nest
 * transfer) or a named reply port (ipc_rpc_send_reply). Returns false only on
 * hard failure (missing reply / nest transfer fail / send_reply fail).
 */
bool ipc_rpc_reply_to_caller(u32 module, u32 resp_opcode, const char* resp_fmt,
                             const char* reply, i64 result);

/* Peer that issued nested_call for @cookie (registered at nest send). */
Thread_Base* ipc_rpc_nest_peer_lookup(u64 cookie);

/*
 * FSM nested call (no coop job). Caller thread is the nest peer; completion
 * arrives as IPC_RPC_NEST_RESP_OPCODE on the caller's inbox.
 * - start: allocate cookie, register peer, enqueue + named try_send
 * - start_thr: cookie + peer, then ipc_rpc_deliver_owned(callee data thread)
 * - retry_send: finish a queued send / deliver after AGAIN
 * - clear: drop peer registration / abandon
 */
typedef struct ipc_rpc_nest_tx {
        u64 cookie;
        char token[PORT_NAME_LEN_MAX];
        char server[PORT_NAME_LEN_MAX];
        Thread_Base* callee_thr; /* FSM callee data thread; else named */
        Message_t* pending_msg; /* thread path: not on the send queue */
        bool queued; /* payload waiting on try_send / deliver_to */
} ipc_rpc_nest_tx_t;

error_t ipc_rpc_nest_tx_start(ipc_rpc_nest_tx_t* tx, const char* server_port,
                              u32 opcode, const char* fmt, ...);
error_t ipc_rpc_nest_tx_start_thr(ipc_rpc_nest_tx_t* tx,
                                  Thread_Base* callee_thr, u32 service_id,
                                  u32 opcode, const char* fmt, ...);
error_t ipc_rpc_nest_tx_retry_send(ipc_rpc_nest_tx_t* tx);
void ipc_rpc_nest_tx_clear(ipc_rpc_nest_tx_t* tx);
bool ipc_rpc_nest_resp_decode(const kmsg_t* km, u64* cookie_out,
                              i64* result_out);

error_t ipc_rpc_coop_nested_call_va(ipc_rpc_coop_job_t* job,
                                    const char* server_port_name,
                                    u32 req_opcode, const char* req_fmt,
                                    va_list ap);
error_t ipc_rpc_coop_nested_call(ipc_rpc_coop_job_t* job,
                                 const char* server_port_name, u32 req_opcode,
                                 const char* req_fmt, ...);

void ipc_rpc_coop_queue_poll(ipc_rpc_coop_queue_t* q, u32 module,
                             u32 resp_opcode, const char* resp_fmt);
bool ipc_rpc_coop_try_apply_nest_resp(ipc_rpc_coop_queue_t* q, Message_t* msg);

/* Leaf: one thread listens + runs the engine (backends). */
void ipc_rpc_coop_server_loop(const char* listen_port_name, u32 service_id,
                              u32 resp_opcode, const char* resp_fmt,
                              ipc_rpc_coop_handler_t handler,
                              ipc_rpc_coop_queue_t* q,
                              ipc_server_poll_fn_t poll_extra,
                              void* poll_extra_ctx);

/*
 * Control + data: control blocking-recvs listen and
 * ipc_system_deliver_to(data); data runs the same engine on its inbox only
 * (schedule when empty). Caller typically: control thread gen_thread(data) then
 * cd_control_loop.
 */
void ipc_rpc_cd_data_loop(u32 service_id, u32 resp_opcode, const char* resp_fmt,
                          ipc_rpc_coop_handler_t handler,
                          ipc_rpc_coop_queue_t* q,
                          ipc_server_poll_fn_t poll_extra, void* poll_extra_ctx,
                          Thread_Base** data_thread_slot);
void ipc_rpc_cd_control_loop(const char* listen_port_name,
                             Thread_Base** data_thread_slot);

#endif /* _LINUX_COMPAT_IPC_RPC_H_ */
