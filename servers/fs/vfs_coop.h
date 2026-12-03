#ifndef _VFS_COOP_H_
#define _VFS_COOP_H_

#include <linux_compat/ipc/rpc.h>
#include <rendezvos/ipc/kmsg.h>

/* VFS data-plane handlers (ipc_rpc_cd_data_loop). Control only forwards. */

void vfs_coop_queue_prepare(ipc_rpc_coop_queue_t *q);

ipc_rpc_coop_disp_t vfs_coop_handler(ipc_rpc_coop_job_t *job, u32 opcode,
                                     const kmsg_t *km, i64 *result_out);

#endif /* _VFS_COOP_H_ */
