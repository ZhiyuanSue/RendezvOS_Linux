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
#include "vfs_root.h"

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
        while (per_cpu(CPU_STATE, VFS_SERVICE_CPU_ID) != cpu_enable) {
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
static i64 linux_vfs_kern_mount(const char *target, const char *fstype, u64 flags)
{
        Named_Message_Port_t *reply;
        char name[PORT_NAME_LEN_MAX];
        i64 ret;
        size_t i = 0;
        const char *pfx = VFS_CLIENT_PORT_PREFIX;
        const char *tag = "mnt_disk";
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
                                                 target,
                                                 fstype,
                                                 flags);
        ref_put(&reply->refcount, free_named_message_port_ref);
        return ret;
}

void linux_vfs_try_mount_disk(void)
{
        i64 ret;

        /* FAT: open+register done; blk serving; data loop entered. */
        while (!vfs_fat32_boot_ready())
                schedule(percpu(core_tm));

        ret = linux_vfs_kern_mount("/disk", VFS_BACKEND_FSTYPE_VFAT, 0);
        if (ret < 0) {
                pr_error("[VFS] boot mount /disk failed: %lld\n",
                         (long long)ret);
        } else {
                pr_info("[VFS] boot mount /disk ok\n");
        }
}
