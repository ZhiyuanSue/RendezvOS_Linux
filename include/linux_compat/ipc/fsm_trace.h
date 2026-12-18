#ifndef _LINUX_COMPAT_IPC_FSM_TRACE_H_
#define _LINUX_COMPAT_IPC_FSM_TRACE_H_

/*
 * Temporary hang / intermittent tracers for FSM servers (aarch64 /disk).
 * Set FSM_TRACE=1 to enable; leave 0 for normal builds.
 */
#ifndef FSM_TRACE
#define FSM_TRACE 0
#endif

#if FSM_TRACE
#include <modules/log/log.h>
#define fsm_tr(fmt, ...) pr_info("[fsm] " fmt, ##__VA_ARGS__)
#else
#define fsm_tr(fmt, ...) ((void)0)
#endif

#endif /* _LINUX_COMPAT_IPC_FSM_TRACE_H_ */
