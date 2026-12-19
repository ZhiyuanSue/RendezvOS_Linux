/* VFS FSM job list / nest issue / finish — VFS_FSM.md */

#include "vfs_fsm_internal.h"

#include "vfs_backend_ipc.h"
#include "vfs_perm.h"

#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/ipc/fsm_hang_timeout.h>
#include <linux_compat/ipc/fsm_trace.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

vfs_fsm_job_t *vfs_fsm_running;
u32 vfs_fsm_service_id;

static vfs_fsm_job_t *vfs_fsm_jobs;
static vfs_fsm_job_t *vfs_fsm_send_owner;
static Thread_Base *vfs_fsm_data_thr;

void vfs_fsm_set_data_thread(Thread_Base *thr)
{
        vfs_fsm_data_thr = thr;
}

static void vfs_fsm_arm_wait_hang(vfs_fsm_job_t *j, const char *tag)
{
        Thread_Base *data = vfs_fsm_data_thr;

        if (!j)
                return;
        if (!data)
                data = get_cpu_current_thread();
        (void)fsm_hang_timeout_arm(&j->hang, data, tag, 0);
}

bool vfs_fsm_handle_hang_timer(const kmsg_t *km)
{
        vfs_fsm_job_t *j;

        if (!km || !fsm_hang_timeout_is_timer_opcode(km->hdr.opcode))
                return false;
        for (j = vfs_fsm_jobs; j; j = j->next) {
                if (fsm_hang_timeout_handle_kmsg(&j->hang, km))
                        return true;
        }
        return true; /* drain unmatched TIMER_* */
}

vfs_fsm_job_t *vfs_fsm_job_alloc(void)
{
        struct allocator *a = percpu(kallocator);
        vfs_fsm_job_t *j;

        if (!a || !a->m_alloc)
                return NULL;
        j = a->m_alloc(a, sizeof(*j));
        if (!j)
                return NULL;
        memset(j, 0, sizeof(*j));
        return j;
}

void vfs_fsm_job_free(vfs_fsm_job_t *j)
{
        struct allocator *a = percpu(kallocator);

        if (!j)
                return;
        fsm_hang_timeout_cancel(&j->hang);
        ipc_rpc_nest_tx_clear(&j->nest);
        if (j->chunk && a && a->m_free)
                a->m_free(a, j->chunk);
        if (a && a->m_free)
                a->m_free(a, j);
}

void vfs_fsm_jobs_add(vfs_fsm_job_t *j)
{
        j->next = vfs_fsm_jobs;
        vfs_fsm_jobs = j;
}

static void vfs_fsm_jobs_del(vfs_fsm_job_t *j)
{
        vfs_fsm_job_t **pp = &vfs_fsm_jobs;

        while (*pp) {
                if (*pp == j) {
                        *pp = j->next;
                        j->next = NULL;
                        return;
                }
                pp = &(*pp)->next;
        }
}

vfs_fsm_job_t *vfs_fsm_job_by_cookie(u64 cookie)
{
        vfs_fsm_job_t *j;

        for (j = vfs_fsm_jobs; j; j = j->next) {
                if (j->nest.cookie == cookie)
                        return j;
        }
        return NULL;
}

void vfs_fsm_apply_cred(const vfs_fsm_job_t *j)
{
        if (!j) {
                vfs_perm_set_request(0, 0);
                return;
        }
        vfs_perm_set_request(j->uid, j->gid);
}

bool vfs_fsm_fill_cred(vfs_fsm_job_t *j, pid_t pid)
{
        u32 uid = 0;
        u32 gid = 0;

        if (!j)
                return false;
        j->pid = pid;
        if (vfs_perm_task_cred(pid, &uid, &gid)) {
                j->uid = uid;
                j->gid = gid;
        } else {
                j->uid = 0;
                j->gid = 0;
        }
        vfs_fsm_apply_cred(j);
        return true;
}

void vfs_fsm_job_set_port(vfs_fsm_job_t *j, const char *port)
{
        if (!j || !port)
                return;
        strncpy(j->port, port, sizeof(j->port) - 1);
        j->port[sizeof(j->port) - 1] = '\0';
}

void vfs_fsm_finish(vfs_fsm_job_t *j, i64 result)
{
        char reply[PORT_NAME_LEN_MAX];

        if (!j)
                return;

        strncpy(reply, j->reply, sizeof(reply) - 1u);
        reply[sizeof(reply) - 1u] = '\0';

        if (vfs_fsm_running == j)
                vfs_fsm_running = NULL;
        if (vfs_fsm_send_owner == j)
                vfs_fsm_send_owner = NULL;

        j->state = VFS_ST_REPLY;
        vfs_fsm_jobs_del(j);
        vfs_fsm_job_free(j);

        if (!ipc_rpc_reply_to_caller(vfs_fsm_service_id,
                                     KMSG_OP_VFS_RESP,
                                     VFS_KMSG_FMT_RESP,
                                     reply,
                                     result)) {
                pr_error("[VFS] client reply failed port='%s' result=%lld\n",
                         reply[0] ? reply : "(empty)",
                         (long long)result);
        }
}

static error_t vfs_fsm_nest_with_req(vfs_fsm_job_t *j, vfs_backend_req_t *req,
                                     vfs_fsm_step_t step)
{
        error_t e;

        if (vfs_fsm_send_owner && vfs_fsm_send_owner != j)
                return -E_REND_AGAIN;

        j->step = step;
        vfs_fsm_running = j;
        e = vfs_backend_ipc_nest_tx(&j->nest, req);
        if (e == REND_SUCCESS) {
                vfs_fsm_send_owner = NULL;
                j->state = VFS_ST_WAIT_BE;
                vfs_fsm_arm_wait_hang(j, "vfs WAIT_BE");
                fsm_tr("vfs WAIT_BE kind=%d step=%d port=%s cookie=%llu\n",
                       (int)j->kind,
                       (int)step,
                       j->port,
                       (unsigned long long)j->nest.cookie);
                return REND_SUCCESS;
        }
        if (e == -E_REND_AGAIN) {
                vfs_fsm_send_owner = j;
                j->state = VFS_ST_WAIT_BE_SEND;
                vfs_fsm_arm_wait_hang(j, "vfs WAIT_BE_SEND");
                fsm_tr("vfs WAIT_BE_SEND kind=%d step=%d\n",
                       (int)j->kind,
                       (int)step);
                return -E_REND_AGAIN;
        }
        fsm_tr("vfs nest fail e=%d kind=%d step=%d\n",
               (int)e,
               (int)j->kind,
               (int)step);
        return e;
}

error_t vfs_fsm_issue_be(vfs_fsm_job_t *j, vfs_backend_op_t op,
                         vfs_fsm_step_t step)
{
        vfs_backend_req_t req;

        if (!j)
                return -E_IN_PARAM;

        memset(&req, 0, sizeof(req));
        req.port = j->port;
        req.op = op;
        req.mode_arg = j->mode;
        switch (op) {
        case VFS_BACKEND_OP_LOOKUP:
                req.path = j->path2[0] ? j->path2 : j->path;
                req.ino_out = &j->ino;
                break;
        case VFS_BACKEND_OP_RENAME:
        case VFS_BACKEND_OP_LINK:
                req.path = j->path;
                req.path2 = j->path2;
                break;
        case VFS_BACKEND_OP_READDIR:
                req.path = j->path2[0] ? j->path2 : j->path;
                req.dir_index = j->dir_index;
                req.dirent_out = &j->dent;
                break;
        case VFS_BACKEND_OP_TRUNCATE:
                req.path = j->path;
                req.ino = &j->ino;
                req.size_arg = 0;
                break;
        case VFS_BACKEND_OP_READLINK:
                req.path = j->path;
                req.readlink_buf = j->path2;
                req.readlink_cap = sizeof(j->path2);
                break;
        default:
                req.path = j->path2[0] ? j->path2 : j->path;
                break;
        }
        return vfs_fsm_nest_with_req(j, &req, step);
}

error_t vfs_fsm_issue_rw(vfs_fsm_job_t *j, vfs_inode_t *ino, u64 offset)
{
        vfs_backend_req_t req;

        if (!j || !ino || !ino->backend_port)
                return -E_IN_PARAM;

        memset(&req, 0, sizeof(req));
        req.port = ino->backend_port;
        req.ino = ino;
        req.offset = offset;
        req.len = j->chunk_len;
        if (j->kind == VFS_KIND_READ) {
                req.op = VFS_BACKEND_OP_READ;
                req.buf = j->chunk;
        } else {
                req.op = VFS_BACKEND_OP_WRITE;
                req.wbuf = j->chunk;
        }
        vfs_fsm_job_set_port(j, ino->backend_port);
        return vfs_fsm_nest_with_req(j, &req, VFS_STEP_IO_RW);
}

vfs_fsm_disp_t vfs_fsm_park_or_eio(vfs_fsm_job_t *j, vfs_backend_op_t op,
                                   vfs_fsm_step_t step)
{
        error_t e = vfs_fsm_issue_be(j, op, step);

        if (e == REND_SUCCESS || e == -E_REND_AGAIN)
                return VFS_FSM_PARKED;
        vfs_fsm_finish(j, -LINUX_EIO);
        return VFS_FSM_DONE;
}

bool vfs_fsm_retry_send(void)
{
        vfs_fsm_job_t *j = vfs_fsm_send_owner;
        error_t e;

        if (!j || j->state != VFS_ST_WAIT_BE_SEND)
                return false;
        e = ipc_rpc_nest_tx_retry_send(&j->nest);
        if (e == REND_SUCCESS) {
                vfs_fsm_send_owner = NULL;
                j->state = VFS_ST_WAIT_BE;
                vfs_fsm_arm_wait_hang(j, "vfs WAIT_BE");
                return true;
        }
        return false;
}

void vfs_fsm_resume(vfs_fsm_job_t *j, i64 nested_result)
{
        if (!j)
                return;
        fsm_hang_timeout_cancel(&j->hang);
        fsm_tr("vfs BE_DONE kind=%d step=%d res=%lld\n",
               (int)j->kind,
               (int)j->step,
               (long long)nested_result);
        ipc_rpc_nest_tx_clear(&j->nest);
        j->state = VFS_ST_RUN;

        if (j->kind == VFS_KIND_READ || j->kind == VFS_KIND_WRITE) {
                vfs_fsm_resume_rw(j, nested_result);
                return;
        }
        if (j->kind == VFS_KIND_GETDENTS) {
                vfs_fsm_resume_getdents(j, nested_result);
                return;
        }
        vfs_fsm_resume_path(j, nested_result);
}
