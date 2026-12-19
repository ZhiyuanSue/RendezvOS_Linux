#include "vfs_rpc.h"

#include <common/string.h>
#include <linux_compat/ipc/port_naming.h>
#include <linux_compat/linux_mm_radix.h>
#include <linux_compat/proc_registry.h>
#include <rendezvos/mm/vmm.h>
#include <rendezvos/task/thread.h>

bool vfs_rpc_client_pid(const char *reply_port_name, pid_t *pid_out)
{
        const char *pfx = VFS_CLIENT_PORT_PREFIX;
        u64 pfx_len;
        u64 i;
        pid_t pid = 0;

        if (!reply_port_name || !pid_out) {
                return false;
        }

        pfx_len = strlen(pfx);
        for (i = 0; i < pfx_len; i++) {
                if (reply_port_name[i] != pfx[i]) {
                        return false;
                }
        }

        for (i = pfx_len; reply_port_name[i] != '\0'; i++) {
                char c = reply_port_name[i];

                if (c < '0' || c > '9') {
                        return false;
                }
                pid = pid * 10 + (pid_t)(c - '0');
        }

        if (pid <= 0) {
                return false;
        }

        *pid_out = pid;
        return true;
}

bool vfs_rpc_is_kern_client(const char *reply_port_name)
{
        const char *pfx = VFS_CLIENT_PORT_PREFIX;
        u64 pfx_len;
        u64 i;

        if (!reply_port_name)
                return false;
        pfx_len = strlen(pfx);
        for (i = 0; i < pfx_len; i++) {
                if (reply_port_name[i] != pfx[i])
                        return false;
        }
        /* vfs_cli_k_<tag> or SERVER_UT vfs_cli_ut_<tid>_<seq> */
        if (reply_port_name[pfx_len] == 'k'
            && reply_port_name[pfx_len + 1] == '_') {
                return true;
        }
        return reply_port_name[pfx_len] == 'u'
               && reply_port_name[pfx_len + 1] == 't'
               && reply_port_name[pfx_len + 2] == '_';
}

linux_proc_resource_t *vfs_task_user_for_pid(pid_t pid)
{
        linux_proc_resource_t *task = find_proc_by_pid(pid);

        if (!task || !task->vs || !linux_vspace_is_user_table(task->vs)) {
                return NULL;
        }
        return task;
}
