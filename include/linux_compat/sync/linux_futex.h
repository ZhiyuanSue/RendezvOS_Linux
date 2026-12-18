#ifndef _LINUX_COMPAT_SYNC_LINUX_FUTEX_H_
#define _LINUX_COMPAT_SYNC_LINUX_FUTEX_H_

#include <common/types.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <rendezvos/mm/vmm.h>

/* Linux futex op bits (uapi). */
#define LINUX_FUTEX_WAIT 0
#define LINUX_FUTEX_WAKE 1
#define LINUX_FUTEX_PRIVATE_FLAG  128
#define LINUX_FUTEX_CLOCK_REALTIME 256
#define LINUX_FUTEX_CMD_MASK \
        ~(LINUX_FUTEX_PRIVATE_FLAG | LINUX_FUTEX_CLOCK_REALTIME)

/*
 * kmsg on an embedded futex wait port (module = port->service_id).
 * Distinct from timer CANCEL / WAIT_INTERRUPT by service_id.
 */
#define LINUX_FUTEX_PORT_SERVICE_ID ((u32)0x46555831u) /* 'FUX1' */
#define KMSG_OP_LINUX_FUTEX_WAKE    (KMSG_OP_SYSTEM_END + 1u)
#define LINUX_KMSG_FMT_FUTEX_WAKE   "q"

i64 sys_futex(u64 user_uaddr, i32 futex_op, u32 val, u64 user_timeout,
              u64 user_uaddr2, u32 val3);

/** After clear_tid store-0: wake waiters on @p user_uaddr (PRIVATE key). */
i32 linux_futex_wake(VSpace *vs, u64 user_uaddr, i32 nr_wake);

#endif
