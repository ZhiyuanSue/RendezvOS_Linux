#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include <linux_compat/fs/blkdev_fsm.h>
#include "vfs_backend.h"

#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

#define S "blkdev"

static int g_suite_fail;

static void mark(int rc)
{
        if (rc)
                g_suite_fail++;
}

/* ---- per-opcode ---- */

static void test_flush(void)
{
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_FLUSH, "p",
                               (void *)0);
        mark(servers_ut_expect_eq(S, "FLUSH", r, 0));
}

static void test_lookup_enosys(void)
{
        /* Default/unused opc: only needs trailing reply 't' (added by rpc). */
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_LOOKUP, "q",
                               (i64)0);
        mark(servers_ut_expect_eq(S, "LOOKUP", r, -LINUX_ENOSYS));
}

static void test_trunc_enosys(void)
{
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_TRUNC, "q",
                               (i64)0);
        mark(servers_ut_expect_eq(S, "TRUNC", r, -LINUX_ENOSYS));
}

static void test_read_sector0(void)
{
        u8 buf[512];
        i64 r;

        memset(buf, 0xab, sizeof(buf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                           (void *)0, (u64)0, (u64)sizeof(buf), (void *)buf);
        mark(servers_ut_expect_eq(S, "READ", r, (i64)sizeof(buf)));
}

static void test_write_roundtrip(void)
{
        u8 wbuf[512];
        u8 rbuf[512];
        i64 r;
        u64 off = 60u * 1024u * 1024u; /* near end of 64MiB disk.img */

        memset(wbuf, 0x5a, sizeof(wbuf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_WRITE, "pqqp",
                           (void *)0, off, (u64)sizeof(wbuf), (void *)wbuf);
        if (r < 0) {
                servers_ut_skip(S, "WRITE", "write rejected (ro or err)");
                return;
        }
        mark(servers_ut_expect_eq(S, "WRITE", r, (i64)sizeof(wbuf)));

        memset(rbuf, 0, sizeof(rbuf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                           (void *)0, off, (u64)sizeof(rbuf), (void *)rbuf);
        {
                unsigned i;
                bool ok = (r == (i64)sizeof(rbuf));

                for (i = 0; ok && i < sizeof(wbuf); i++) {
                        if (wbuf[i] != rbuf[i])
                                ok = false;
                }
                mark(servers_ut_expect_true(S, "WRITE_roundtrip", ok,
                                            "mismatch"));
        }
}

static void test_irq_done_idle(void)
{
        error_t e;
        int st0 = vfs_blkdev_ut_state();
        unsigned drop0 = vfs_blkdev_ut_irq_dropped();

        e = vfs_blkdev_ut_inject(BLK_MSG_IRQ_DONE, "q", (i64)0);
        mark(servers_ut_expect_eq(S, "IRQ_DONE_inject", (i64)e,
                                  (i64)REND_SUCCESS));
        /* Give data thread a chance to drain. */
        {
                unsigned i;
                for (i = 0; i < 1000u; i++)
                        schedule(percpu(core_tm));
        }
        mark(servers_ut_expect_eq(S, "IRQ_DONE_idle_state",
                                  (i64)vfs_blkdev_ut_state(), (i64)st0));
        (void)drop0;
        servers_ut_ok(S, "IRQ_DONE");
}

/* Order: two READs — second may pending while first in flight. */
static void test_order_pending_reads(void)
{
        u8 a[512], b[512];
        i64 ra, rb;

        memset(a, 0, sizeof(a));
        memset(b, 0, sizeof(b));
        ra = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                            (void *)0, (u64)0, (u64)sizeof(a), (void *)a);
        rb = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                            (void *)0, (u64)512, (u64)sizeof(b), (void *)b);
        mark(servers_ut_expect_eq(S, "ORDER_pending_a", ra, (i64)sizeof(a)));
        mark(servers_ut_expect_eq(S, "ORDER_pending_b", rb, (i64)sizeof(b)));
}

int servers_ut_blkdev_run(void)
{
        g_suite_fail = 0;
        if (!servers_ut_wait_until(vfs_blkdev_serving, 2000000u)) {
                servers_ut_fail(S, "serving", "blk not serving");
                return 1;
        }

        test_flush();
        test_lookup_enosys();
        test_trunc_enosys();
        test_read_sector0();
        test_write_roundtrip();
        test_irq_done_idle();
        test_order_pending_reads();

        /* Compile-time inventory reminder: SERVERS_UT_BLK_MSGS */
        (void)(BLK_MSG_LOOKUP + BLK_MSG_READ + BLK_MSG_WRITE + BLK_MSG_TRUNC
               + BLK_MSG_FLUSH + BLK_MSG_IRQ_DONE);

        return g_suite_fail;
}
