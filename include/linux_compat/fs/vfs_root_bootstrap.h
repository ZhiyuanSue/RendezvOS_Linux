#ifndef _LINUX_COMPAT_FS_VFS_ROOT_BOOTSTRAP_H_
#define _LINUX_COMPAT_FS_VFS_ROOT_BOOTSTRAP_H_

#include <common/types.h>
#include <rendezvos/error.h>

/*
 * Ensure initramfs (cpio) is parsed before kernel-side VFS reads.
 * Idempotent; safe on BSP when vfs_server init ran on another CPU.
 */
error_t linux_vfs_root_ensure_init(void);

/* Block until root + overlay backend threads are registered and serving. */
void linux_vfs_wait_backends_ready(void);

/**
 * If a vfat backend registered (FAT image on virtio-blk), mount it at /disk.
 * No-op when there is no disk / non-FAT image. Best-effort; logs on failure.
 */
void linux_vfs_try_mount_disk(void);

#endif /* _LINUX_COMPAT_FS_VFS_ROOT_BOOTSTRAP_H_ */
