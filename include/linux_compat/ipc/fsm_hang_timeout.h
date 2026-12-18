#ifndef _LINUX_COMPAT_IPC_FSM_HANG_TIMEOUT_H_
#define _LINUX_COMPAT_IPC_FSM_HANG_TIMEOUT_H_

/*
 * FSM WAIT_* hang probe: one-shot core timer → data-thread inbox
 * (wait_thread / ipc_system_deliver_to).
 *
 * enter WAIT_* → arm; real reply → cancel; EXPIRE while still armed →
 * pr_error + rendezvos_request_poweroff().
 */

#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/time.h>

#ifndef FSM_HANG_TIMEOUT_MS
#define FSM_HANG_TIMEOUT_MS 15000ull
#endif

typedef struct fsm_hang_timeout {
        rendezvos_timer_event event;
        u64 token;
        bool armed;
        const char *tag;
} fsm_hang_timeout_t;

void fsm_hang_timeout_cancel(fsm_hang_timeout_t *ht);

/**
 * Arm (or re-arm) @p ht for @p data_thread. @p tag is printed on fire.
 * @p timeout_ms 0 → FSM_HANG_TIMEOUT_MS.
 */
error_t fsm_hang_timeout_arm(fsm_hang_timeout_t *ht, Thread_Base *data_thread,
                             const char *tag, u64 timeout_ms);

/** True if @p opcode is TIMER_EXPIRE or TIMER_CANCEL. */
bool fsm_hang_timeout_is_timer_opcode(u32 opcode);

/**
 * Handle TIMER_* for this slot only (token must match).
 * @return true if consumed (matched token, or matched+stale).
 * Caller should try each armed slot, then drain leftover timer kmsgs.
 */
bool fsm_hang_timeout_handle_kmsg(fsm_hang_timeout_t *ht, const kmsg_t *km);

#endif /* _LINUX_COMPAT_IPC_FSM_HANG_TIMEOUT_H_ */
