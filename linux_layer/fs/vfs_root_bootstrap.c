#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_root_bootstrap.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/initcall.h>
#include <linux_compat/ipc/port_naming.h>
#include <linux_compat/ipc/rpc.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/smp/smp.h>
#include <rendezvos/task/thread.h>

#include "fat32_rofs.h"
#include "vfs_backend.h"
#include "vfs_mount.h"
#include "vfs_root.h"
#include <linux_compat/fs/vfs_kern_load.h>
#include <linux_compat/virtio/virtio_blk.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/mm/page_slice.h>

extern char rootfs_cpio_start[];
extern char rootfs_cpio_end[];
extern volatile u64 CPU_STATE;

error_t linux_vfs_root_ensure_init(void)
{
        u64 len = (u64)(rootfs_cpio_end - rootfs_cpio_start);

        if (len == 0) {
                return -E_IN_PARAM;
        }

        return vfs_root_init(rootfs_cpio_start, len);
}

void linux_vfs_wait_backends_ready(void)
{
        while (!cpu_is_online(VFS_SERVICE_CPU_ID)) {
                schedule(percpu(core_tm));
        }

        while (!vfs_backend_boot_io_ready()) {
                schedule(percpu(core_tm));
        }
}

/*
 * Boot thread is allowed to block on VFS reply (not a Server data plane).
 * Mount table mutations stay on VFS data via KMSG_OP_VFS_MOUNT.
 */
static i64 linux_vfs_kern_mount(const char *source, const char *target,
                                const char *fstype, u64 flags, const char *tag)
{
        Named_Message_Port_t *reply;
        char name[PORT_NAME_LEN_MAX];
        i64 ret;
        size_t i = 0;
        const char *pfx = VFS_CLIENT_PORT_PREFIX;
        size_t j;

        while (pfx[i] && i + 1 < sizeof(name)) {
                name[i] = pfx[i];
                i++;
        }
        if (i + 2 >= sizeof(name))
                return -LINUX_ENOMEM;
        name[i++] = 'k';
        name[i++] = '_';
        for (j = 0; tag[j] && i + 1 < sizeof(name); j++)
                name[i++] = tag[j];
        name[i] = '\0';

        reply = ipc_rpc_port_lookup_or_create(name);
        if (!reply)
                return -LINUX_ENOMEM;

        ret = ipc_rpc_call_named_uninterruptible(VFS_SERVER_PORT_NAME,
                                                 reply,
                                                 KMSG_OP_VFS_MOUNT,
                                                 VFS_KMSG_FMT_MOUNT,
                                                 source,
                                                 target,
                                                 fstype,
                                                 flags);
        ref_put(&reply->refcount, free_named_message_port_ref);
        return ret;
}

void linux_vfs_try_mount_disk(void)
{
        i64 ret;

        ret = linux_vfs_kern_mount("", "/", VFS_BACKEND_FSTYPE_CPIO, 0,
                                   "mnt_root");
        if (ret < 0) {
                pr_error("[VFS] boot mount / failed: %lld\n", (long long)ret);
        } else {
                pr_info("[VFS] boot mount / ok\n");
        }

        ret = linux_vfs_kern_mount("",
                                   "/",
                                   VFS_BACKEND_FSTYPE_RAMFS,
                                   VFS_MOUNT_OVERLAY,
                                   "mnt_ovl");
        if (ret < 0) {
                pr_error("[VFS] boot overlay mount failed: %lld\n",
                         (long long)ret);
        } else {
                pr_info("[VFS] boot overlay mount ok\n");
        }

        /* Mount establishes the FAT instance; boot may block until it serves. */
        if (vfs_fat32_wait_ready_dev(0) != REND_SUCCESS) {
                pr_error("[VFS] boot vd0 not ready, skip /disk\n");
                return;
        }

        ret = linux_vfs_kern_mount("vd0", "/disk", VFS_BACKEND_FSTYPE_VFAT, 0,
                                   "mnt_disk");
        if (ret < 0) {
                pr_error("[VFS] boot mount /disk failed: %lld\n",
                         (long long)ret);
        } else {
                pr_info("[VFS] boot mount /disk ok\n");
        }

        if (virtio_blk_count() > 1) {
                if (vfs_fat32_wait_ready_dev(1) != REND_SUCCESS) {
                        pr_error("[VFS] boot vd1 not ready, skip /disk2\n");
                        return;
                }
                ret = linux_vfs_kern_mount("vd1",
                                           "/disk2",
                                           VFS_BACKEND_FSTYPE_VFAT,
                                           0,
                                           "mnt_dk2");
                if (ret < 0) {
                        pr_error("[VFS] boot mount /disk2 failed: %lld\n",
                                 (long long)ret);
                } else {
                        struct allocator *alloc = percpu(kallocator);
                        struct page_slice *slice = NULL;
                        i64 n;

                        pr_info("[VFS] boot mount /disk2 ok\n");
                        n = vfs_kern_read_file_slice("/disk2/whoami",
                                                     alloc,
                                                     &slice);
                        if (n != 0 || !slice) {
                                pr_error("[VFS] /disk2/whoami read failed: %lld\n",
                                         (long long)n);
                        } else {
                                pr_info("[VFS] /disk2/whoami ok\n");
                                page_slice_destroy(&slice);
                        }
                }
        }
}
