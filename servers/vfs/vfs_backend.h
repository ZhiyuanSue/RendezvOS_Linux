#ifndef _VFS_BACKEND_H_
#define _VFS_BACKEND_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/task/thread.h>

#include "vfs_backend_ops.h"

#include "vfs_kstat.h"

/*
 * Backend I/O — VFS middle layer only knows IPC port names and capability
 * bits returned from LOOKUP. Backends register with vfs_server via IPC;
 * vfs_server maintains the registry used for routing.
 */

#define VFS_BACKEND_PORT_CPIO   "vfs_cpio_backend_port"
#define VFS_BACKEND_PORT_RAMFS  "vfs_ramfs_backend_port"
/* Per-device listens: blk_vdN_listen / fat_vdN_listen (PORT_NAMING §4b). */
#define VFS_DISK_MAX            2u
#define VFS_BACKEND_PORT_BLKDEV "blk_vd0_listen"
#define VFS_BACKEND_PORT_FAT32  "fat_vd0_listen"

#define VFS_BACKEND_REGISTRY_SOFT_MAX 32u
#define VFS_BACKEND_FSTYPE_MAX        16u

/* Registry is growable (vfs_slice_table); soft max
 * VFS_BACKEND_REGISTRY_SOFT_MAX. */

#define VFS_BACKEND_FSTYPE_CPIO   "cpio"
#define VFS_BACKEND_FSTYPE_RAMFS  "ramfs"
#define VFS_BACKEND_FSTYPE_BLKDEV "blkdev"
#define VFS_BACKEND_FSTYPE_VFAT   "vfat"

/* Registration flags kept for wire compatibility; routing uses the mount table. */
#define VFS_BACKEND_REG_ROOT    (1u << 0)
#define VFS_BACKEND_REG_OVERLAY (1u << 1)
/*
 * With BACKEND_REGISTER, drop the entry and release its cached data-thread
 * ref. The registry belongs to the VFS data thread: any other context
 * (fat32 reaper / start path) must request removal via this RPC. The VFS
 * data thread itself calls vfs_backend_unregister() locally — a sync RPC
 * to its own listen would never complete.
 */
#define VFS_BACKEND_REG_UNREGISTER (1u << 2)

typedef enum vfs_backend_op {
        VFS_BACKEND_OP_LOOKUP = 0,
        VFS_BACKEND_OP_READ,
        VFS_BACKEND_OP_WRITE,
        VFS_BACKEND_OP_TRUNCATE,
        VFS_BACKEND_OP_FLUSH,
        VFS_BACKEND_OP_READDIR,
        VFS_BACKEND_OP_READLINK,
        VFS_BACKEND_OP_MKDIR,
        VFS_BACKEND_OP_CREATE,
        VFS_BACKEND_OP_UNLINK,
        VFS_BACKEND_OP_RENAME,
        VFS_BACKEND_OP_LINK,
} vfs_backend_op_t;

#define VFS_BACKEND_CAP_READ_SOURCE  (1u << 0)
#define VFS_BACKEND_CAP_WRITE_SOURCE (1u << 1)
#define VFS_BACKEND_CAP_WRITE_CACHE  (1u << 2)
#define VFS_BACKEND_CAP_FLUSH_DROP   (1u << 3)

typedef struct vfs_backend_req {
        const char *port;
        vfs_backend_op_t op;
        const char *path;
        const char *path2;
        vfs_inode_t *ino;
        vfs_inode_t *ino_out;
        u64 offset;
        u64 len;
        void *buf;
        const void *wbuf;
        u64 size_arg;
        u32 mode_arg;
        u64 dir_index;
        vfs_dirent_t *dirent_out;
        char *readlink_buf;
        u64 readlink_cap;
        i64 result;
} vfs_backend_req_t;

typedef i64 (*vfs_backend_service_fn)(vfs_backend_req_t *req);

/*
 * Called from vfs_server RPC handler when a backend registers over IPC.
 * Returns 0 or negative Linux errno.
 */
i64 vfs_backend_register(const char *port_name, const char *fstype, u32 caps,
                         u32 reg_flags, Thread_Base *data_thr);
i64 vfs_backend_unregister(const char *port_name);

u32 vfs_backend_caps_for_port(const char *port_name);

/* FSM callee data thread, or NULL for named-listen leaves. */
Thread_Base *vfs_backend_data_thr(const char *port_name);

/* Named listen service_id for nest kmsg.hdr.module; 0 if unknown. */
u32 vfs_backend_service_id(const char *port_name);

const char *vfs_backend_port_for_fstype(const char *fstype);

/*
 * Select a backend instance for mount(source, fstype).
 * Nodev fstypes ignore source. vfat requires a known device name.
 */
const char *vfs_backend_port_for_mount(const char *source, const char *fstype);

/* source → disk index; <0 if unknown. vd0 aliases keep test_mount working. */
int vfs_disk_index_from_source(const char *source);
const char *vfs_disk_blk_listen(u32 idx);
const char *vfs_disk_fat_listen(u32 idx);

const char *vfs_backend_overlay_port(void);

/*
 * Resolve backend port for metadata writes: writable covering mount, else overlay.
 */
const char *vfs_backend_port_for_path(const char *path);

bool vfs_backend_port_known(const char *port_name);

bool vfs_backend_boot_io_ready(void);

void vfs_backend_mark_online(u32 reg_flags);

/*
 * Blk FSM data plane is in ipc_fsm_data_loop (post boot_io_done gate).
 * FAT polls this with schedule — never blocking IPC ping from data thread.
 */
bool vfs_blkdev_serving(void);
bool vfs_blkdev_serving_dev(u32 dev);

i64 vfs_backend_dispatch(vfs_backend_req_t *req);

bool vfs_backend_lookup(const char *port, const char *path, vfs_inode_t *out);

i64 vfs_backend_mkdir(const char *port, const char *path, u32 mode);
i64 vfs_backend_unlink(const char *port, const char *path);

#endif /* _VFS_BACKEND_H_ */
