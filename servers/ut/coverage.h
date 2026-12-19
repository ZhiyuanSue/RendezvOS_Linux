#ifndef _SERVERS_UT_COVERAGE_H_
#define _SERVERS_UT_COVERAGE_H_

/*
 * Inbound opcode inventories — keep in sync with protocols / headers.
 * Each X(name, opc) must have a test that exercises that message.
 */

#include <linux_compat/fs/blkdev_fsm.h>
#include <linux_compat/fs/fat32_fsm.h>
#include <linux_compat/fs/vfs_fsm.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/ipc/clean_protocol.h>
#include <linux_compat/ipc/rpc.h>
#include <rendezvos/ipc/kmsg_system.h>

/* Mirror servers/vfs/vfs_backend_ipc.h — keep numeric sync in review. */
#define SERVERS_UT_BE_OPC_FIRST (KMSG_OP_SYSTEM_END + 1u)
#define SERVERS_UT_BE_LOOKUP    (SERVERS_UT_BE_OPC_FIRST + 0u)
#define SERVERS_UT_BE_READ      (SERVERS_UT_BE_OPC_FIRST + 1u)
#define SERVERS_UT_BE_WRITE     (SERVERS_UT_BE_OPC_FIRST + 2u)
#define SERVERS_UT_BE_TRUNCATE  (SERVERS_UT_BE_OPC_FIRST + 3u)
#define SERVERS_UT_BE_FLUSH     (SERVERS_UT_BE_OPC_FIRST + 4u)
#define SERVERS_UT_BE_READDIR   (SERVERS_UT_BE_OPC_FIRST + 5u)
#define SERVERS_UT_BE_READLINK  (SERVERS_UT_BE_OPC_FIRST + 6u)
#define SERVERS_UT_BE_MKDIR     (SERVERS_UT_BE_OPC_FIRST + 7u)
#define SERVERS_UT_BE_CREATE    (SERVERS_UT_BE_OPC_FIRST + 8u)
#define SERVERS_UT_BE_UNLINK    (SERVERS_UT_BE_OPC_FIRST + 9u)
#define SERVERS_UT_BE_RENAME    (SERVERS_UT_BE_OPC_FIRST + 10u)
#define SERVERS_UT_BE_LINK      (SERVERS_UT_BE_OPC_FIRST + 11u)

/* ---- blkdev (BLKDEV_FSM.md) ---- */
#define SERVERS_UT_BLK_MSGS(X)                  \
        X(LOOKUP, BLK_MSG_LOOKUP)               \
        X(READ, BLK_MSG_READ)                   \
        X(WRITE, BLK_MSG_WRITE)                 \
        X(TRUNC, BLK_MSG_TRUNC)                 \
        X(FLUSH, BLK_MSG_FLUSH)                 \
        X(IRQ_DONE, BLK_MSG_IRQ_DONE)

/* ---- fat32 (FAT32_FSM.md) ---- */
#define SERVERS_UT_FAT_MSGS(X)                  \
        X(LOOKUP, FAT_MSG_LOOKUP)               \
        X(READ, FAT_MSG_READ)                   \
        X(WRITE, FAT_MSG_WRITE)                 \
        X(TRUNC, FAT_MSG_TRUNC)                 \
        X(FLUSH, FAT_MSG_FLUSH)                 \
        X(READDIR, FAT_MSG_READDIR)             \
        X(MKDIR, FAT_MSG_MKDIR)                 \
        X(CREATE, FAT_MSG_CREATE)               \
        X(UNLINK, FAT_MSG_UNLINK)               \
        X(BLK_DONE, FAT_MSG_BLK_DONE)

/* ---- vfs client + nest (VFS_FSM.md / vfs_protocol.h) ---- */
#define SERVERS_UT_VFS_MSGS(X)                          \
        X(OPEN, KMSG_OP_VFS_OPEN)                       \
        X(CLOSE, KMSG_OP_VFS_CLOSE)                     \
        X(READ, KMSG_OP_VFS_READ)                       \
        X(WRITE, KMSG_OP_VFS_WRITE)                     \
        X(FSTAT, KMSG_OP_VFS_FSTAT)                     \
        X(STAT, KMSG_OP_VFS_STAT)                       \
        X(LSEEK, KMSG_OP_VFS_LSEEK)                     \
        X(GETCWD, KMSG_OP_VFS_GETCWD)                   \
        X(CHDIR, KMSG_OP_VFS_CHDIR)                     \
        X(DUP3, KMSG_OP_VFS_DUP3)                       \
        X(PIPE2, KMSG_OP_VFS_PIPE2)                     \
        X(MKDIRAT, KMSG_OP_VFS_MKDIRAT)                 \
        X(UNLINKAT, KMSG_OP_VFS_UNLINKAT)               \
        X(NEWFSTATAT, KMSG_OP_VFS_NEWFSTATAT)           \
        X(GETDENTS64, KMSG_OP_VFS_GETDENTS64)           \
        X(HANDLE_RETAIN, KMSG_OP_VFS_HANDLE_RETAIN)     \
        X(VALIDATE_DIR, KMSG_OP_VFS_VALIDATE_DIR)       \
        X(MOUNT, KMSG_OP_VFS_MOUNT)                     \
        X(UMOUNT, KMSG_OP_VFS_UMOUNT)                   \
        X(RENAMEAT, KMSG_OP_VFS_RENAMEAT)               \
        X(LINKAT, KMSG_OP_VFS_LINKAT)                   \
        X(BACKEND_REGISTER, KMSG_OP_VFS_BACKEND_REGISTER)\
        X(READLINKAT, KMSG_OP_VFS_READLINKAT)           \
        X(FACCESSAT, KMSG_OP_VFS_FACCESSAT)             \
        X(BE_DONE, VFS_MSG_BE_DONE)

/* ---- leaf backend ops (cpio / ramfs share opcode band) ---- */
#define SERVERS_UT_BACKEND_MSGS(X)              \
        X(LOOKUP, SERVERS_UT_BE_LOOKUP)         \
        X(READ, SERVERS_UT_BE_READ)             \
        X(WRITE, SERVERS_UT_BE_WRITE)           \
        X(TRUNCATE, SERVERS_UT_BE_TRUNCATE)     \
        X(FLUSH, SERVERS_UT_BE_FLUSH)           \
        X(READDIR, SERVERS_UT_BE_READDIR)       \
        X(READLINK, SERVERS_UT_BE_READLINK)     \
        X(MKDIR, SERVERS_UT_BE_MKDIR)           \
        X(CREATE, SERVERS_UT_BE_CREATE)         \
        X(UNLINK, SERVERS_UT_BE_UNLINK)         \
        X(RENAME, SERVERS_UT_BE_RENAME)         \
        X(LINK, SERVERS_UT_BE_LINK)

/* ---- clean (EXIT_CLEAN) ---- */
#define SERVERS_UT_CLEAN_MSGS(X) \
        X(THREAD_REAP, KMSG_OP_CLEAN_THREAD_REAP)

#endif /* _SERVERS_UT_COVERAGE_H_ */
