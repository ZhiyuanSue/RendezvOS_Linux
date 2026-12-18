#include "harness.h"

#include <common/stdarg.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/ipc/rpc.h>
#include <modules/log/log.h>
#include <rendezvos/ipc/named_port.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

static unsigned g_pass;
static unsigned g_fail;
static unsigned g_skip;
static unsigned g_cli_seq;

void servers_ut_reset_counts(void)
{
        g_pass = 0;
        g_fail = 0;
        g_skip = 0;
}

unsigned servers_ut_pass_count(void)
{
        return g_pass;
}

unsigned servers_ut_fail_count(void)
{
        return g_fail;
}

unsigned servers_ut_skip_count(void)
{
        return g_skip;
}

void servers_ut_ok(const char *suite, const char *case_name)
{
        g_pass++;
        pr_info("[server_ut] PASS %s::%s\n", suite, case_name);
}

void servers_ut_fail(const char *suite, const char *case_name, const char *why)
{
        g_fail++;
        pr_error("[server_ut] FAIL %s::%s — %s\n", suite, case_name,
                 why ? why : "?");
}

void servers_ut_skip(const char *suite, const char *case_name, const char *why)
{
        g_skip++;
        pr_info("[server_ut] SKIP %s::%s — %s\n", suite, case_name,
                why ? why : "");
}

int servers_ut_expect_eq(const char *suite, const char *case_name, i64 got,
                         i64 want)
{
        if (got == want) {
                servers_ut_ok(suite, case_name);
                return 0;
        }
        pr_error("[server_ut] %s::%s got=%lld want=%lld\n", suite, case_name,
                 (long long)got, (long long)want);
        servers_ut_fail(suite, case_name, "eq");
        return -1;
}

int servers_ut_expect_ge(const char *suite, const char *case_name, i64 got,
                         i64 minv)
{
        if (got >= minv) {
                servers_ut_ok(suite, case_name);
                return 0;
        }
        pr_error("[server_ut] %s::%s got=%lld min=%lld\n", suite, case_name,
                 (long long)got, (long long)minv);
        servers_ut_fail(suite, case_name, "ge");
        return -1;
}

int servers_ut_expect_true(const char *suite, const char *case_name, bool cond,
                           const char *why)
{
        if (cond) {
                servers_ut_ok(suite, case_name);
                return 0;
        }
        servers_ut_fail(suite, case_name, why);
        return -1;
}

static size_t ut_append_u32(char *buf, size_t cap, size_t n, u32 v)
{
        char dig[10];
        int nd = 0;

        if (n >= cap)
                return n;
        do {
                dig[nd++] = (char)('0' + (v % 10u));
                v /= 10u;
        } while (v && nd < (int)sizeof(dig));
        while (nd-- > 0 && n + 1 < cap)
                buf[n++] = dig[nd];
        return n;
}

static Named_Message_Port_t *servers_ut_reply_port(void)
{
        char name[64];
        Thread_Base *self = get_cpu_current_thread();
        u32 tid = self ? (u32)self->tid : 0u;
        size_t n = 0;

        /* vfs_cli_ut_<tid>_<seq> */
        memcpy(name, "vfs_cli_ut_", 11);
        n = 11;
        n = ut_append_u32(name, sizeof(name), n, tid);
        if (n + 1 < sizeof(name))
                name[n++] = '_';
        n = ut_append_u32(name, sizeof(name), n, ++g_cli_seq);
        name[n < sizeof(name) ? n : sizeof(name) - 1] = '\0';
        return ipc_rpc_port_lookup_or_create(name);
}

i64 servers_ut_rpc(const char *listen_name, u32 opcode, const char *fmt, ...)
{
        Named_Message_Port_t *reply;
        va_list ap;
        i64 ret;

        if (!listen_name || !fmt)
                return -LINUX_EINVAL;

        reply = servers_ut_reply_port();
        if (!reply)
                return -LINUX_ENOMEM;

        va_start(ap, fmt);
        ret = ipc_rpc_call_named_va(listen_name,
                                    reply,
                                    opcode,
                                    fmt,
                                    IPC_RPC_RESP_OPCODE_DEFAULT,
                                    IPC_RPC_RESP_FMT_DEFAULT,
                                    ap);
        va_end(ap);
        ref_put(&reply->refcount, free_named_message_port_ref);
        return ret;
}

bool servers_ut_wait_until(bool (*pred)(void), unsigned max_sched)
{
        unsigned i;

        if (!pred)
                return false;
        for (i = 0; i < max_sched; i++) {
                if (pred())
                        return true;
                schedule(percpu(core_tm));
        }
        return pred();
}
