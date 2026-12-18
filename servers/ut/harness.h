#ifndef _SERVERS_UT_HARNESS_H_
#define _SERVERS_UT_HARNESS_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <rendezvos/error.h>

/*
 * Black-box RPC + FSM inject helpers for servers/ut/.
 * Reply TLV 't' is appended by ipc_rpc_* — pass fmt without trailing t.
 */

typedef int (*servers_ut_suite_fn)(void);

void servers_ut_ok(const char *suite, const char *case_name);
void servers_ut_fail(const char *suite, const char *case_name, const char *why);
void servers_ut_skip(const char *suite, const char *case_name, const char *why);

/* Counters for runner summary. */
unsigned servers_ut_pass_count(void);
unsigned servers_ut_fail_count(void);
unsigned servers_ut_skip_count(void);
void servers_ut_reset_counts(void);

/* Expect helpers — return 0 on success, -1 on fail (and log). */
int servers_ut_expect_eq(const char *suite, const char *case_name, i64 got,
                         i64 want);
int servers_ut_expect_ge(const char *suite, const char *case_name, i64 got,
                         i64 minv);
int servers_ut_expect_true(const char *suite, const char *case_name, bool cond,
                           const char *why);

/*
 * Blocking request–reply to a named listen port.
 * @fmt is business payload only (no 't'); varargs match fmt.
 */
i64 servers_ut_rpc(const char *listen_name, u32 opcode, const char *fmt, ...);

/* Spin until @pred or ~timeout schedules. */
bool servers_ut_wait_until(bool (*pred)(void), unsigned max_sched);

#endif /* _SERVERS_UT_HARNESS_H_ */
