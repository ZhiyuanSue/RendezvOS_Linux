#include <linux_compat/proc_registry.h>
#include <rendezvos/ipc/named_port.h>
#include <linux_compat/errno.h>
#include <linux_compat/initcall.h>
#include <rendezvos/registry/name_index.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/task/initcall.h>
#include <rendezvos/sync/cas_lock.h>
#include <common/string.h>
#include <modules/log/log.h>

extern struct Port_Table* global_port_table;

size_t proc_format_pid(char* buf, size_t bufsize, pid_t pid)
{
        u64 v = (u64)pid;
        char rev[32];
        size_t n = 0;

        if (bufsize == 0) {
                return 0;
        }
        if (v == 0) {
                if (bufsize >= 2) {
                        buf[0] = '0';
                        buf[1] = '\0';
                        return 1;
                }
                buf[0] = '\0';
                return 0;
        }
        while (v > 0 && n < sizeof(rev)) {
                rev[n++] = (char)('0' + (v % 10U));
                v /= 10U;
        }
        if (n + 1 > bufsize) {
                buf[0] = '\0';
                return 0;
        }
        for (size_t i = 0; i < n; i++) {
                buf[i] = rev[n - 1 - i];
        }
        buf[n] = '\0';
        return n;
}

size_t proc_format_wait_port_name(char* buf, size_t bufsize, pid_t pid)
{
        static const char prefix[] = "wait_port_";
        size_t i;

        if (bufsize < sizeof(prefix)) {
                if (bufsize > 0) {
                        buf[0] = '\0';
                }
                return 0;
        }
        for (i = 0; i < sizeof(prefix) - 1; i++) {
                buf[i] = prefix[i];
        }
        {
                size_t pid_len = proc_format_pid(buf + i, bufsize - i, pid);

                if (pid_len == 0) {
                        buf[0] = '\0';
                        return 0;
                }
                return i + pid_len;
        }
}

/*
 * Process registry using core's name_index mechanism.
 *
 * This provides O(1) PID lookup for wait/waitpid syscalls.
 * The PID is converted to a string name for the name_index.
 */

static name_index_t pid_index;

/*
 * Get task name as PID string for name_index.
 *
 * Note: This returns a pointer to a static buffer, which is safe
 * because name_index_get_name is called under lock and the result
 * is used immediately.
 */
static const char* task_get_name(void* value)
{
        static char name_buf[16];
        linux_proc_resource_t* task = (linux_proc_resource_t*)value;

        if (task->pid == INVALID_ID) {
                return NULL;
        }

        proc_format_pid(name_buf, sizeof(name_buf), task->pid);
        return name_buf;
}

/* name_index hold: core has no Tcb refcount; pin is registry lifetime only. */
static bool proc_task_hold_helper(void* value)
{
        linux_proc_resource_t* task = (linux_proc_resource_t*)value;

        return task != NULL && task->pid > 0;
}

static void proc_task_drop_helper(void* value)
{
        (void)value;
}

Message_Port_t* proc_get_or_create_wait_port(pid_t pid)
{
        char port_name[PROC_WAIT_PORT_NAME_MAX];
        Message_Port_t* port;

        if (pid <= 0) {
                return NULL;
        }
        if (proc_format_wait_port_name(port_name, sizeof(port_name), pid)
            == 0) {
                return NULL;
        }

        port = thread_lookup_port(port_name);
        if (port) {
                return port;
        }

        port = (Message_Port_t *)create_named_message_port(
                port_name, NULL, &get_cpu_current_thread()->owned_named_ports);
        if (!port) {
                return NULL;
        }
        if (register_named_port(global_port_table, (Named_Message_Port_t *)port)
            != REND_SUCCESS) {
                named_message_port_put_owner_ref((Named_Message_Port_t *)port);
                return NULL;
        }
        /* Caller pin ≠ create; create stays on owned list until exit/drop. */
        if (!ref_get_not_zero(&port->refcount)) {
                named_message_port_put_owner_ref((Named_Message_Port_t *)port);
                (void)unregister_named_port(global_port_table, port_name);
                return NULL;
        }
        return port;
}

void proc_unregister_wait_port(pid_t pid)
{
        char port_name[PROC_WAIT_PORT_NAME_MAX];

        if (!global_port_table || pid <= 0) {
                return;
        }
        if (proc_format_wait_port_name(port_name, sizeof(port_name), pid)
            == 0) {
                return;
        }
        (void)unregister_named_port(global_port_table, port_name);
}

void proc_registry_init(void)
{
        name_index_init(&pid_index,
                        NULL,
                        16,
                        NULL,
                        task_get_name,
                        proc_task_hold_helper,
                        proc_task_drop_helper,
                        NULL,
                        NULL);
        pr_info("[PROC] PID registry initialized\n");
}

/*
 * Remove every registry row for this decimal PID name.
 * name_index_register does not replace an existing name; stale rows must be
 * cleared explicitly (unregister_process used to pass row_idx=0 and no-op).
 */
static void proc_registry_evict_pid(pid_t pid, linux_proc_resource_t* only_task)
{
        char name_buf[16];

        if (pid <= 0) {
                return;
        }

        proc_format_pid(name_buf, sizeof(name_buf), pid);

        for (;;) {
                name_index_token_t tok;
                linux_proc_resource_t* existing = (linux_proc_resource_t*)name_index_lookup(
                        &pid_index, name_buf, &tok);
                if (!existing
                    || tok.row_index == NAME_INDEX_ROW_INDEX_INVALID) {
                        return;
                }
                if (only_task && existing != only_task) {
                        /*
                         * Stale row left by the old row_idx=0 unregister bug;
                         * drop it and keep scanning for only_task.
                         */
                        name_index_unregister(&pid_index,
                                              existing,
                                              (u64)tok.row_index,
                                              name_buf);
                        continue;
                }
                name_index_unregister(
                        &pid_index, existing, (u64)tok.row_index, name_buf);
        }
}

error_t register_process(linux_proc_resource_t* task)
{
        if (!task) {
                return -LINUX_EINVAL;
        }

        if (task->pid == INVALID_ID || task->pid <= 0) {
                pr_error("[proc] Cannot register task with invalid PID\n");
                return -LINUX_EINVAL;
        }

        proc_registry_evict_pid(task->pid, NULL);

        u64 row_idx;
        error_t e = name_index_register(&pid_index, task, &row_idx);
        if (e != REND_SUCCESS) {
                pr_error("[proc] Failed to register PID %d: %d\n",
                         task->pid,
                         (int)e);
                return -LINUX_EAGAIN;
        }

        return REND_SUCCESS;
}

linux_proc_resource_t* find_proc_by_pid(pid_t pid)
{
        if (pid <= 0) {
                return NULL;
        }

        char name_buf[16];
        proc_format_pid(name_buf, sizeof(name_buf), pid);

        return (linux_proc_resource_t*)name_index_lookup(&pid_index, name_buf, NULL);
}

void unregister_process(linux_proc_resource_t* proc)
{
        if (!proc || proc->pid == INVALID_ID)
                return;

        proc_registry_evict_pid(proc->pid, proc);
}

void proc_reparent_children(pid_t old_ppid, pid_t new_ppid)
{
        pid_t candidate;

        if (old_ppid <= 0) {
                return;
        }

        for (candidate = 1; candidate < (pid_t)PROC_PID_SCAN_MAX; candidate++) {
                linux_proc_resource_t* child = find_proc_by_pid(candidate);

                if (!child || child->ppid != old_ppid)
                        continue;
                child->ppid = new_ppid;
        }
}

bool proc_has_wait_reaper(linux_proc_resource_t* proc)
{
        if (!proc)
                return false;
        /*
         * Link A only when a live parent owns wait_port. Init-adopted (ppid 0)
         * and orphaned-with-dead-parent use link B — see EXIT_CLEAN.md.
         */
        return proc->ppid > 0 && find_proc_by_pid(proc->ppid) != NULL;
}

static bool proc_child_counts_for_wait(const linux_proc_resource_t *proc)
{
        if (!proc)
                return false;
        /* Running or unreaped zombie; not reaped / mid-reap. */
        return proc->exit_state == LINUX_EXIT_RUNNING
               || proc->exit_state == LINUX_EXIT_ZOMBIE
               || proc->exit_state == LINUX_EXIT_NOTIFIED;
}

bool proc_parent_has_unreaped_child(pid_t ppid, pid_t pgid, bool filter_by_pgid)
{
        if (ppid <= 0) {
                return false;
        }
        if (filter_by_pgid && pgid <= 0) {
                return false;
        }

        for (pid_t candidate = ppid + 1; candidate < ppid + 1000; candidate++) {
                linux_proc_resource_t* child = find_proc_by_pid(candidate);

                if (!child || child->ppid != ppid
                    || !proc_child_counts_for_wait(child))
                        continue;
                if (filter_by_pgid && child->pgid != pgid)
                        continue;
                return true;
        }

        return false;
}

/*
 * Initcall to initialize the process registry.
 * Runs at init level 2 (early init, before user programs).
 */
static bool proc_registry_inited;

static void proc_registry_initcall(void)
{
        if (!linux_init_bsp_once(&proc_registry_inited))
                return;
        proc_registry_init();
        linux_init_bsp_mark_done(&proc_registry_inited);
}
DEFINE_INIT(proc_registry_initcall);
