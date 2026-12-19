#ifndef _VFS_RPC_H_
#define _VFS_RPC_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/proc_compat.h>
#include <rendezvos/task/id.h>

bool vfs_rpc_client_pid(const char *reply_port_name, pid_t *pid_out);

/* vfs_cli_k_* / vfs_cli_ut_* — kernel-side client (no numeric pid). */
bool vfs_rpc_is_kern_client(const char *reply_port_name);

/* User task with a user vspace, or NULL. */
linux_proc_resource_t *vfs_task_user_for_pid(pid_t pid);

#endif /* _VFS_RPC_H_ */
