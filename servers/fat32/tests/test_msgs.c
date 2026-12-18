/*
 * FAT inbound opcode suite. Linked only for SERVER_UT=1; default images
 * omit servers/fat32/tests (see Makefile).
 */
#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include <linux_compat/fs/fat32_fsm.h>
#include "vfs_backend.h"
#include "vfs_kstat.h"
#include "fat32_rofs.h"

#include <common/string.h>
#include <rendezvos/error.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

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

static i64 fat_lookup(const char *path, vfs_inode_t *ino)
{
        memset(ino, 0, sizeof(*ino));
        return servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_LOOKUP, "sp",
                              path, ino);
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

static void test_lookup_root(void)
{
        vfs_inode_t ino;
        i64 r = fat_lookup("/", &ino);

        mark(servers_ut_expect_eq(S, "LOOKUP_root", r, 0));
        mark(servers_ut_expect_true(S, "LOOKUP_root_dir", ino.is_dir,
                                    "root not dir"));
}

static void test_lookup_manifest(void)
{
        vfs_inode_t ino;
        i64 r = fat_lookup("/tests/manifest", &ino);

        mark(servers_ut_expect_eq(S, "LOOKUP_manifest", r, 0));
        mark(servers_ut_expect_true(S, "LOOKUP_manifest_file", !ino.is_dir,
                                    "manifest is dir"));
        mark(servers_ut_expect_ge(S, "LOOKUP_manifest_size", (i64)ino.size, 1));
}

static void test_lookup_missing(void)
{
        vfs_inode_t ino;
        i64 r = fat_lookup("/tests/no_such_fat_ut_file", &ino);

        mark(servers_ut_expect_eq(S, "LOOKUP_enoent", r, -LINUX_ENOENT));
}

static void test_readdir_root(void)
{
        vfs_dirent_t de;
        i64 r;

        memset(&de, 0, sizeof(de));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READDIR, "sqp", "/",
                           (u64)0, &de);
        mark(servers_ut_expect_eq(S, "READDIR_dot", r, 0));
        mark(servers_ut_expect_true(S, "READDIR_dot_name",
                                    de.name[0] == '.' && de.name[1] == '\0',
                                    "not ."));

        memset(&de, 0, sizeof(de));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READDIR, "sqp", "/",
                           (u64)1, &de);
        mark(servers_ut_expect_eq(S, "READDIR_dotdot", r, 0));
}

static void test_readdir_tests(void)
{
        vfs_dirent_t de;
        u64 idx;
        bool saw_manifest = false;
        i64 r;

        for (idx = 2; idx < 64; idx++) {
                memset(&de, 0, sizeof(de));
                r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READDIR,
                                   "sqp", "/tests", idx, &de);
                if (r == 1)
                        break;
                if (r < 0) {
                        mark(servers_ut_expect_eq(S, "READDIR_tests", r, 0));
                        return;
                }
                if (de.name[0] == 'm' && de.name[1] == 'a')
                        saw_manifest = true;
        }
        mark(servers_ut_expect_true(S, "READDIR_tests_manifest", saw_manifest,
                                    "manifest not listed"));
}

static void test_read_manifest(void)
{
        vfs_inode_t ino;
        u8 buf[64];
        i64 r;

        r = fat_lookup("/tests/manifest", &ino);
        if (r < 0) {
                mark(servers_ut_expect_eq(S, "READ_lookup", r, 0));
                return;
        }
        memset(buf, 0, sizeof(buf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READ, "pqqp", &ino,
                           (u64)0, (u64)sizeof(buf), (void *)buf);
        mark(servers_ut_expect_ge(S, "READ", r, 1));
}

static void test_read_dir_eisdir(void)
{
        vfs_inode_t ino;
        u8 buf[8];
        i64 r = fat_lookup("/tests", &ino);

        if (r < 0) {
                mark(servers_ut_expect_eq(S, "READ_dir_lookup", r, 0));
                return;
        }
        r = servers_ut_rpc(VFS_BACKEND_PORT_FAT32, FAT_MSG_READ, "pqqp", &ino,
                           (u64)0, (u64)sizeof(buf), (void *)buf);
        mark(servers_ut_expect_eq(S, "READ_eisdir", r, -LINUX_EISDIR));
}

static void test_blk_done_spurious(void)
{
        error_t e;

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
        test_lookup_root();
        test_lookup_manifest();
        test_lookup_missing();
        test_readdir_root();
        test_readdir_tests();
        test_read_manifest();
        test_read_dir_eisdir();
        test_blk_done_spurious();

        (void)(FAT_MSG_LOOKUP + FAT_MSG_READ + FAT_MSG_WRITE + FAT_MSG_TRUNC
               + FAT_MSG_FLUSH + FAT_MSG_READDIR + FAT_MSG_BLK_DONE);
        return g_suite_fail;
}
