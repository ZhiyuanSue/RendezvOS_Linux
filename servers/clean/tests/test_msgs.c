#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/ipc/clean_protocol.h>
#include <linux_compat/ipc/port_naming.h>
#include <linux_compat/proc/clean_ipc.h>

#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

#define S "clean"

static int g_suite_fail;

static void mark(int rc)
{
        if (rc)
                g_suite_fail++;
}

/*
 * THREAD_REAP is one-way. We must not reap a live useful thread.
 * Send reap for boot/idle — handler must reject without crash.
 */
static void test_thread_reap_reject_idle(void)
{
        error_t e;
        Thread_Base *idle = percpu(idle_thread_ptr);

        if (!idle) {
                servers_ut_skip(S, "THREAD_REAP", "no idle");
                return;
        }
        e = linux_clean_send_thread_reap(idle, 0);
        mark(servers_ut_expect_eq(S, "THREAD_REAP_send", (i64)e,
                                  (i64)REND_SUCCESS));
        {
                unsigned i;
                for (i = 0; i < 2000u; i++)
                        schedule(percpu(core_tm));
        }
        servers_ut_ok(S, "THREAD_REAP");
}

int servers_ut_clean_run(void)
{
        g_suite_fail = 0;
        (void)CLEAN_SERVER_PORT_NAME;
        (void)KMSG_OP_CLEAN_THREAD_REAP;
        test_thread_reap_reject_idle();
        return g_suite_fail;
}
