#ifndef _LINUX_COMPAT_FS_FAT32_FSM_H_
#define _LINUX_COMPAT_FS_FAT32_FSM_H_

/*
 * FAT32 FSM external protocol — doc/linux_compat/protocols/FAT32_FSM.md
 * Caller opcodes match VFS_BACKEND_IPC_OPC_*. Blk completion = nest resp.
 */

#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <linux_compat/ipc/rpc.h>

#define IPC_FSM_FAT_OPC_BASE (KMSG_OP_SYSTEM_END + 1u)

#define FAT_MSG_LOOKUP  ((u32)(IPC_FSM_FAT_OPC_BASE + 0u))
#define FAT_MSG_READ    ((u32)(IPC_FSM_FAT_OPC_BASE + 1u))
#define FAT_MSG_WRITE   ((u32)(IPC_FSM_FAT_OPC_BASE + 2u))
#define FAT_MSG_TRUNC   ((u32)(IPC_FSM_FAT_OPC_BASE + 3u))
#define FAT_MSG_FLUSH   ((u32)(IPC_FSM_FAT_OPC_BASE + 4u))
#define FAT_MSG_READDIR ((u32)(IPC_FSM_FAT_OPC_BASE + 5u))
#define FAT_MSG_READLINK ((u32)(IPC_FSM_FAT_OPC_BASE + 6u))
#define FAT_MSG_MKDIR   ((u32)(IPC_FSM_FAT_OPC_BASE + 7u))
#define FAT_MSG_CREATE  ((u32)(IPC_FSM_FAT_OPC_BASE + 8u))
#define FAT_MSG_UNLINK  ((u32)(IPC_FSM_FAT_OPC_BASE + 9u))

/* Blk completion: same wire as ipc_rpc nest reply. */
#define FAT_MSG_BLK_DONE IPC_RPC_NEST_RESP_OPCODE

/* Unit-test hooks — forge nest/blk-done into FAT data inbox. */
error_t vfs_fat32_ut_inject(u32 opcode, const char *fmt, ...);

typedef enum fat_fsm_state {
        FAT_ST_IDLE = 0,
        FAT_ST_OP_PROG,
        FAT_ST_WAIT_BLK_SEND,
        FAT_ST_WAIT_BLK,
        FAT_ST_REPLY,
} fat_fsm_state_t;

#endif /* _LINUX_COMPAT_FS_FAT32_FSM_H_ */
