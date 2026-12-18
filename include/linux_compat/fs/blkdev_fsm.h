#ifndef _LINUX_COMPAT_FS_BLKDEV_FSM_H_
#define _LINUX_COMPAT_FS_BLKDEV_FSM_H_

/*
 * Blkdev FSM external protocol — doc/linux_compat/protocols/BLKDEV_FSM.md
 *
 * READ/WRITE numeric values match VFS_BACKEND_IPC_OPC_* so FAT can keep
 * sending the same opcodes during migration. IRQ_DONE is new.
 */

#include <common/types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/kmsg_system.h>

#define IPC_FSM_BLK_OPC_BASE (KMSG_OP_SYSTEM_END + 1u)

/* +0..+4 match VFS_BACKEND_IPC_OPC_*; IRQ_DONE is outside that band. */
#define BLK_MSG_LOOKUP   ((u32)(IPC_FSM_BLK_OPC_BASE + 0u)) /* unused; -ENOSYS */
#define BLK_MSG_READ     ((u32)(IPC_FSM_BLK_OPC_BASE + 1u))
#define BLK_MSG_WRITE    ((u32)(IPC_FSM_BLK_OPC_BASE + 2u))
#define BLK_MSG_TRUNC    ((u32)(IPC_FSM_BLK_OPC_BASE + 3u)) /* unused */
#define BLK_MSG_FLUSH    ((u32)(IPC_FSM_BLK_OPC_BASE + 4u))
#define BLK_MSG_IRQ_DONE ((u32)(IPC_FSM_BLK_OPC_BASE + 20u))

/* Unit-test hooks (servers/ut/blkdev) — post to data inbox like ISR. */
error_t vfs_blkdev_ut_inject(u32 opcode, const char *fmt, ...);
int vfs_blkdev_ut_state(void);
unsigned vfs_blkdev_ut_irq_dropped(void);

typedef enum blk_fsm_state {
        BLK_ST_IDLE = 0,
        BLK_ST_RW_PROG,
        BLK_ST_RW_WAIT_IRQ,
        BLK_ST_REPLY,
} blk_fsm_state_t;

#endif /* _LINUX_COMPAT_FS_BLKDEV_FSM_H_ */
