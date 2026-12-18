#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include <linux_compat/fs/fat32_fsm.h>
#include "vfs_backend.h"
#include "vfs_kstat.h"

#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

#include "fat32_rofs.h"

#define S "fat32"

static int g_suite_fail;

static void mark(int rc)
{
        if (rc)
                g_suite_fail++;
}

static bool fat_ready(void)
{
        return vfs_fat32_boot_ready();
}

static void test_flush(void)
{
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_FLUSH, "p",
                               (void *)0);
        mark(servers_ut_expect_eq(S, "FLUSH", r, 0));
}

static void test_write_erofs(void)
{
        u8 buf[8];
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_WRITE, "pqqp",
                               (void *)0, (u64)0, (u64)sizeof(buf),
                               (void *)buf);
        mark(servers_ut_expect_eq(S, "WRITE", r, -LINUX_EROFS));
}

static void test_trunc_erofs(void)
{
        i64 r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_TRUNC, "pq",
                               (void *)0, (u64)0);
        mark(servers_ut_expect_eq(S, "TRUNC", r, -LINUX_EROFS));
}

static void test_lookup_rootish(void)
{
        vfs_inode_t ino;
        i64 r;

        memset(&ino, 0, sizeof(ino));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_LOOKUP, "sp", "/",
                           &ino);
        /* / may be invalid for fat relative root — accept 0 or -ENOENT */
        if (r == 0 || r == -LINUX_ENOENT || r == -LINUX_EINVAL)
                servers_ut_ok(S, "LOOKUP");
        else
                mark(servers_ut_expect_true(S, "LOOKUP", false, "unexpected"));
}

static void test_readdir(void)
{
        vfs_dirent_t de;
        i64 r;

        memset(&de, 0, sizeof(de));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READDIR, "sqp", "/",
                           (u64)0, &de);
        if (r == 0 || r == 1 || r == -LINUX_ENOENT || r == -LINUX_EINVAL)
                servers_ut_ok(S, "READDIR");
        else
                mark(servers_ut_expect_true(S, "READDIR", false, "unexpected"));
}

static void test_read_after_lookup(void)
{
        vfs_inode_t ino;
        u8 buf[64];
        i64 r;

        memset(&ino, 0, sizeof(ino));
        /* Prefer a regular file; directory READ returns -EISDIR. */
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_LOOKUP, "sp",
                           "/tests/manifest", &ino);
        if (r < 0) {
                r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_LOOKUP, "sp",
                                   "tests/manifest", &ino);
        }
        if (r < 0) {
                servers_ut_skip(S, "READ", "no tests/manifest on fat");
                return;
        }
        memset(buf, 0, sizeof(buf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READ, "pqqp", &ino,
                           (u64)0, (u64)sizeof(buf), (void *)buf);
        mark(servers_ut_expect_ge(S, "READ", r, 0));
}

static void test_blk_done_spurious(void)
{
        error_t e;

        /* Unknown cookie — must not crash; may no-op. */
        e = vfs_fat32_ut_inject(FAT_MSG_BLK_DONE, "qq", (u64)0xdeadull,
                                (i64)-LINUX_EIO);
        mark(servers_ut_expect_eq(S, "BLK_DONE_inject", (i64)e,
                                  (i64)REND_SUCCESS));
        {
                unsigned i;
                for (i = 0; i < 500u; i++)
                        schedule(percpu(core_tm));
        }
        servers_ut_ok(S, "BLK_DONE");
}

int servers_ut_fat32_run(void)
{
        g_suite_fail = 0;
        if (!servers_ut_wait_until(fat_ready, 2000000u)) {
                servers_ut_fail(S, "ready", "fat not ready");
                return 1;
        }

        test_flush();
        test_write_erofs();
        test_trunc_erofs();
        test_lookup_rootish();
        test_readdir();
        test_read_after_lookup();
        test_blk_done_spurious();

        (void)(FAT_MSG_LOOKUP + FAT_MSG_READ + FAT_MSG_WRITE + FAT_MSG_TRUNC
               + FAT_MSG_FLUSH + FAT_MSG_READDIR + FAT_MSG_BLK_DONE);
        return g_suite_fail;
}
