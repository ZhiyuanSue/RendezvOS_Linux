#ifndef _VFS_FSM_INTERNAL_H_
#define _VFS_FSM_INTERNAL_H_

/* VFS data-plane job — doc/linux_compat/protocols/VFS_FSM.md */

#include "vfs_backend.h"
#include "vfs_backend_ops.h"
#include "vfs_kstat.h"

#include <linux_compat/fs/vfs_fsm.h>
#include <linux_compat/fs/vfs_path.h>
#include <linux_compat/ipc/fsm_hang_timeout.h>
#include <linux_compat/ipc/port_naming.h>
#include <linux_compat/ipc/rpc.h>
#include <rendezvos/task/thread.h>

typedef struct vfs_fsm_job {
        struct vfs_fsm_job *next;
        vfs_fsm_state_t state;
        char reply[PORT_NAME_LEN_MAX];
        ipc_rpc_nest_tx_t nest;
        fsm_hang_timeout_t hang;

        vfs_fsm_kind_t kind;
        vfs_fsm_step_t step;
        pid_t pid;
        u32 uid;
        u32 gid;
        u32 handle;
        u64 user_buf;
        u64 count;
        u64 total;
        u64 remaining;
        u64 chunk_len;
        u8 *chunk;
        u64 dir_index;
        vfs_dirent_t dent;
        char path[VFS_PATH_MAX];
        char path2[VFS_PATH_MAX];
        char source[VFS_PATH_MAX];
        char port[PORT_NAME_LEN_MAX];
        i32 flags;
        u32 mode;
        u32 at_flags;
        bool follow_symlink;
        bool need_commit;
        vfs_inode_t ino;
} vfs_fsm_job_t;

typedef enum {
        VFS_FSM_DONE = 0,
        VFS_FSM_PARKED = 1,
} vfs_fsm_disp_t;

extern vfs_fsm_job_t *vfs_fsm_running;
extern u32 vfs_fsm_service_id;

void vfs_fsm_set_data_thread(Thread_Base *thr);
bool vfs_fsm_handle_hang_timer(const kmsg_t *km);

vfs_fsm_job_t *vfs_fsm_job_alloc(void);
void vfs_fsm_job_free(vfs_fsm_job_t *j);
void vfs_fsm_jobs_add(vfs_fsm_job_t *j);
vfs_fsm_job_t *vfs_fsm_job_by_cookie(u64 cookie);

void vfs_fsm_apply_cred(const vfs_fsm_job_t *j);
bool vfs_fsm_fill_cred(vfs_fsm_job_t *j, pid_t pid);
void vfs_fsm_finish(vfs_fsm_job_t *j, i64 result);
void vfs_fsm_job_set_port(vfs_fsm_job_t *j, const char *port);

error_t vfs_fsm_issue_be(vfs_fsm_job_t *j, vfs_backend_op_t op,
                         vfs_fsm_step_t step);
error_t vfs_fsm_issue_rw(vfs_fsm_job_t *j, vfs_inode_t *ino, u64 offset);
vfs_fsm_disp_t vfs_fsm_park_or_eio(vfs_fsm_job_t *j, vfs_backend_op_t op,
                                   vfs_fsm_step_t step);
bool vfs_fsm_retry_send(void);
void vfs_fsm_resume(vfs_fsm_job_t *j, i64 nested_result);

vfs_fsm_disp_t vfs_fsm_start_path(vfs_fsm_job_t *j);
void vfs_fsm_resume_path(vfs_fsm_job_t *j, i64 nested_result);
vfs_fsm_disp_t vfs_fsm_start_getdents(vfs_fsm_job_t *j);
void vfs_fsm_resume_getdents(vfs_fsm_job_t *j, i64 nested_result);
vfs_fsm_disp_t vfs_fsm_start_rw(vfs_fsm_job_t *j);
void vfs_fsm_resume_rw(vfs_fsm_job_t *j, i64 nested_result);

void vfs_fsm_on_client_msg(const kmsg_t *km);

#endif /* _VFS_FSM_INTERNAL_H_ */
