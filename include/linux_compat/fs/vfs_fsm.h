#ifndef _LINUX_COMPAT_FS_VFS_FSM_H_
#define _LINUX_COMPAT_FS_VFS_FSM_H_

/*
 * VFS FSM external protocol — doc/linux_compat/protocols/VFS_FSM.md
 * Client opcodes remain KMSG_OP_VFS_* (vfs_protocol.h).
 */

#include <common/types.h>
#include <rendezvos/error.h>
#include <linux_compat/ipc/rpc.h>

/** Backend completion (nest reply wire). */
#define VFS_MSG_BE_DONE IPC_RPC_NEST_RESP_OPCODE

/* Unit-test hooks — forge BE_DONE into VFS data inbox. */
error_t vfs_ut_inject(u32 opcode, const char *fmt, ...);

typedef enum vfs_fsm_state {
        VFS_ST_IDLE = 0,
        VFS_ST_RUN,
        VFS_ST_WAIT_BE_SEND,
        VFS_ST_WAIT_BE,
        VFS_ST_REPLY,
} vfs_fsm_state_t;

typedef enum vfs_fsm_kind {
        VFS_KIND_NONE = 0,
        VFS_KIND_READ,
        VFS_KIND_WRITE,
        VFS_KIND_OPEN,
        VFS_KIND_MKDIR,
        VFS_KIND_UNLINK,
        VFS_KIND_STAT,
        VFS_KIND_CHDIR,
        VFS_KIND_FACCESSAT,
        VFS_KIND_RENAME,
        VFS_KIND_LINK,
        VFS_KIND_GETDENTS,
        VFS_KIND_READLINK,
        VFS_KIND_MOUNT,
} vfs_fsm_kind_t;

typedef enum vfs_fsm_step {
        VFS_STEP_NONE = 0,
        VFS_STEP_LOOKUP,
        VFS_STEP_CREATE,
        VFS_STEP_CREATE_EXISTING,
        VFS_STEP_POST_CREATE_LOOKUP,
        VFS_STEP_MKDIR_BE,
        VFS_STEP_TRUNC,
        VFS_STEP_UNLINK_BE,
        VFS_STEP_RENAME_BE,
        VFS_STEP_LINK_BE,
        VFS_STEP_READDIR,
        VFS_STEP_READLINK,
        VFS_STEP_IO_RW,
} vfs_fsm_step_t;

#endif /* _LINUX_COMPAT_FS_VFS_FSM_H_ */
