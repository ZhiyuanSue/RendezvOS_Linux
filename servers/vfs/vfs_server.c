/* VFS FSM: control listen → data inbox; nest resp advances WAIT_BE jobs. */

#include <modules/log/log.h>
#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_fsm.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/initcall.h>
#include <linux_compat/ipc/fsm_server.h>
#include <linux_compat/ipc/rpc.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/initcall.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/task/thread_loader.h>

#include "vfs_fsm_internal.h"
#include "vfs_handle.h"
#include "vfs_root.h"

extern char rootfs_cpio_start[];
extern char rootfs_cpio_end[];

static Thread_Base *vfs_server_thread_ptr = NULL;
static Thread_Base *vfs_control_thread_ptr = NULL;
static bool vfs_service_data_done;
static bool vfs_server_thread_done;

static char vfs_data_thread_name[] = "vfs_data_thread";
static char vfs_control_thread_name[] = "vfs_control_thread";

extern struct Port_Table *global_port_table;

static ipc_fsm_server_t vfs_fsm;

Thread_Base *vfs_server_thread_get(void)
{
        return vfs_server_thread_ptr;
}

static void vfs_fsm_dispatch(ipc_fsm_server_t *srv, void *ctx, Message_t *msg,
                             const kmsg_t *km)
{
        u64 cookie = 0;
        i64 nest_res = 0;
        vfs_fsm_job_t *j;

        (void)srv;
        (void)ctx;
        (void)msg;

        (void)vfs_fsm_retry_send();

        if (!km)
                return;

        if (vfs_fsm_handle_hang_timer(km))
                return;

        if (ipc_rpc_nest_resp_decode(km, &cookie, &nest_res)) {
                j = vfs_fsm_job_by_cookie(cookie);
                if (j
                    && (j->state == VFS_ST_WAIT_BE
                        || j->state == VFS_ST_WAIT_BE_SEND))
                        vfs_fsm_resume(j, nest_res);
                (void)vfs_fsm_retry_send();
                return;
        }

        if (km->hdr.module != vfs_fsm_service_id) {
                const char *rp = ipc_serial_payload_reply_port(
                        km->payload, km->hdr.payload_len);

                if (rp && rp[0])
                        (void)ipc_rpc_send_reply(vfs_fsm_service_id,
                                                 KMSG_OP_VFS_RESP,
                                                 VFS_KMSG_FMT_RESP,
                                                 rp,
                                                 -LINUX_EIO);
                return;
        }

        vfs_fsm_on_client_msg(km);
        (void)vfs_fsm_retry_send();
}

static bool vfs_fsm_idle(ipc_fsm_server_t *srv, void *ctx)
{
        (void)srv;
        (void)ctx;
        return vfs_fsm_retry_send();
}

static void vfs_data_thread_entry(void)
{
        vfs_fsm.data_thr = get_cpu_current_thread();
        vfs_server_thread_ptr = vfs_fsm.data_thr;
        vfs_fsm_set_data_thread(vfs_fsm.data_thr);

        pr_info("[VFS] FSM data loop service_id=%u\n", vfs_fsm_service_id);
        ipc_fsm_data_loop(&vfs_fsm, vfs_fsm_dispatch, NULL, vfs_fsm_idle);
}

static void vfs_control_thread_entry(void)
{
        error_t err;

        err = gen_thread_from_func(&vfs_server_thread_ptr,
                                   (kthread_func)vfs_data_thread_entry,
                                   vfs_data_thread_name,
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS] control failed to spawn data: %d\n", (int)err);
                return;
        }

        vfs_fsm.data_thr = vfs_server_thread_ptr;
        ipc_fsm_control_forward_loop(VFS_SERVER_PORT_NAME, &vfs_fsm);
}

static void vfs_service_data_init(void)
{
        error_t err;
        u64 cpio_len;

        if (!global_port_table) {
                pr_error("[VFS] global_port_table missing on CPU %llu\n",
                         (u64)percpu(cpu_number));
                return;
        }
        if (!linux_init_bsp_once(&vfs_service_data_done))
                return;

        pr_info("[VFS] data init on BSP CPU %llu\n", (u64)percpu(cpu_number));

        err = vfs_handle_init();
        if (err != REND_SUCCESS) {
                pr_error("[VFS] vfs_handle_init failed: %d\n", (int)err);
                return;
        }

        cpio_len = (u64)(rootfs_cpio_end - rootfs_cpio_start);
        err = vfs_root_init(rootfs_cpio_start, cpio_len);
        if (err != REND_SUCCESS) {
                pr_error("[VFS] vfs_root_init failed: %d (len=%llu)\n",
                         (int)err,
                         cpio_len);
                return;
        }

        linux_init_bsp_mark_done(&vfs_service_data_done);
}

DEFINE_INIT_LEVEL(vfs_service_data_init, 3);

static void vfs_server_init(void)
{
        Named_Message_Port_t *port;
        error_t err;

        if (!global_port_table) {
                pr_error("[VFS] global_port_table missing on CPU %llu\n",
                         (u64)percpu(cpu_number));
                return;
        }
        if (!linux_init_vfs_service_once(&vfs_server_thread_done))
                return;

        pr_info("[VFS] FSM control+data init on CPU %llu\n",
                (u64)percpu(cpu_number));

        port = create_named_message_port(VFS_SERVER_PORT_NAME, NULL, NULL);
        if (!port) {
                pr_error("[VFS] create_named_message_port failed\n");
                return;
        }

        vfs_fsm_service_id = port->service_id;
        ipc_fsm_server_init(&vfs_fsm, vfs_fsm_service_id);

        err = register_named_port(global_port_table, port);
        if (err != REND_SUCCESS) {
                named_message_port_put_owner_ref(port);
                pr_error("[VFS] register_port failed: %d\n", (int)err);
                return;
        }
        named_message_port_put_owner_ref(port);

        pr_info("[VFS] registered '%s' service_id=%u on CPU %llu\n",
                VFS_SERVER_PORT_NAME,
                vfs_fsm_service_id,
                (u64)percpu(cpu_number));

        err = gen_thread_from_func(&vfs_control_thread_ptr,
                                   (kthread_func)vfs_control_thread_entry,
                                   vfs_control_thread_name,
                                   percpu(core_tm),
                                   NULL);
        if (err != REND_SUCCESS) {
                pr_error("[VFS] gen control thread failed: %d\n", (int)err);
                return;
        }

        linux_init_vfs_service_mark_done(&vfs_server_thread_done);
}

error_t vfs_ut_inject(u32 opcode, const char *fmt, ...)
{
        va_list ap;
        error_t e;

        if (!fmt || !vfs_fsm.data_thr)
                return -E_IN_PARAM;
        va_start(ap, fmt);
        e = ipc_fsm_post_to_data_va(&vfs_fsm, opcode, fmt, ap);
        va_end(ap);
        return e;
}

DEFINE_INIT_LEVEL(vfs_server_init, 4);
