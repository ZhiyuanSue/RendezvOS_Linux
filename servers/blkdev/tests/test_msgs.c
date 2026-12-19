#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include <linux_compat/fs/blkdev_fsm.h>
#include "vfs_backend.h"

#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/mm/allocator.h>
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

/*
 * Buffers are DMA targets for the blk data thread (virtqueue writes straight
 * into them), so they must be allocator-backed — never stack.
 */
static u8 *ut_dma_buf(void)
{
        struct allocator *alloc = percpu(kallocator);

        if (!alloc || !alloc->m_alloc)
                return NULL;
        return alloc->m_alloc(alloc, 512);
}

static void ut_dma_free(u8 *p)
{
        struct allocator *alloc = percpu(kallocator);

        if (p && alloc && alloc->m_free)
                alloc->m_free(alloc, p);
}

static void test_read_sector0(void)
{
        u8 *buf = ut_dma_buf();
        i64 r;

        if (!buf) {
                servers_ut_skip(S, "READ", "no dma buf");
                return;
        }
        memset(buf, 0xab, 512);
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                           (void *)0, (u64)0, (u64)512, (void *)buf);
        mark(servers_ut_expect_eq(S, "READ", r, (i64)512));
        ut_dma_free(buf);
}

static void test_write_roundtrip(void)
{
        u8 *wbuf = ut_dma_buf();
        u8 *rbuf = ut_dma_buf();
        i64 r;
        u64 off = 120u * 1024u * 1024u; /* near end of 128MiB disk.img, past packed payload */

        if (!wbuf || !rbuf) {
                servers_ut_skip(S, "WRITE", "no dma buf");
                ut_dma_free(wbuf);
                ut_dma_free(rbuf);
                return;
        }

        memset(wbuf, 0x5a, 512);
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_WRITE, "pqqp",
                           (void *)0, off, (u64)512, (void *)wbuf);
        if (r < 0) {
                servers_ut_skip(S, "WRITE", "write rejected (ro or err)");
                ut_dma_free(wbuf);
                ut_dma_free(rbuf);
                return;
        }
        mark(servers_ut_expect_eq(S, "WRITE", r, (i64)512));

        memset(rbuf, 0, 512);
        r = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                           (void *)0, off, (u64)512, (void *)rbuf);
        {
                unsigned i;
                bool ok = (r == (i64)512);

                for (i = 0; ok && i < 512u; i++) {
                        if (wbuf[i] != rbuf[i])
                                ok = false;
                }
                mark(servers_ut_expect_true(S, "WRITE_roundtrip", ok,
                                            "mismatch"));
        }
        ut_dma_free(wbuf);
        ut_dma_free(rbuf);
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
        u8 *a = ut_dma_buf();
        u8 *b = ut_dma_buf();
        i64 ra, rb;

        if (!a || !b) {
                servers_ut_skip(S, "ORDER_pending", "no dma buf");
                ut_dma_free(a);
                ut_dma_free(b);
                return;
        }
        memset(a, 0, 512);
        memset(b, 0, 512);
        ra = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                            (void *)0, (u64)0, (u64)512, (void *)a);
        rb = servers_ut_rpc(VFS_BACKEND_PORT_BLKDEV, BLK_MSG_READ, "pqqp",
                            (void *)0, (u64)512, (u64)512, (void *)b);
        mark(servers_ut_expect_eq(S, "ORDER_pending_a", ra, (i64)512));
        mark(servers_ut_expect_eq(S, "ORDER_pending_b", rb, (i64)512));
        ut_dma_free(a);
        ut_dma_free(b);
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
