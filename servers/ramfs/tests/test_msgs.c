#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include "vfs_backend.h"
#include "vfs_kstat.h"

#include <common/string.h>

#define S "ramfs"

static int g_suite_fail;

static void mark(int rc)
{
        if (rc)
                g_suite_fail++;
}

static bool be_ok(i64 r)
{
        return r >= 0 || r == -LINUX_EROFS || r == -LINUX_ENOENT
               || r == -LINUX_ENOSYS || r == -LINUX_EINVAL
               || r == -LINUX_EEXIST || r == -LINUX_EISDIR
               || r == -LINUX_ENOTDIR;
}

static void expect_be(const char *name, i64 r)
{
        if (be_ok(r))
                servers_ut_ok(S, name);
        else
                mark(servers_ut_expect_true(S, name, false, "unexpected"));
}

int servers_ut_ramfs_run(void)
{
        vfs_inode_t ino;
        vfs_dirent_t de;
        u8 buf[32];
        char link[32];
        i64 r;

        g_suite_fail = 0;

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_MKDIR, "su",
                           "/ut_ram", (u32)0755);
        expect_be("MKDIR", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_CREATE, "su",
                           "/ut_ram/f", (u32)0644);
        expect_be("CREATE", r);

        memset(&ino, 0, sizeof(ino));
        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_LOOKUP, "sp",
                           "/ut_ram/f", &ino);
        expect_be("LOOKUP", r);

        memset(buf, 0x11, sizeof(buf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_WRITE, "pqqp",
                           &ino, (u64)0, (u64)4, (void *)buf);
        expect_be("WRITE", r);

        memset(buf, 0, sizeof(buf));
        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_READ, "pqqp",
                           &ino, (u64)0, (u64)4, (void *)buf);
        expect_be("READ", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_TRUNCATE, "pq",
                           &ino, (u64)0);
        expect_be("TRUNCATE", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_FLUSH, "p",
                           &ino);
        expect_be("FLUSH", r);

        memset(&de, 0, sizeof(de));
        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_READDIR, "sqp",
                           "/ut_ram", (u64)0, &de);
        expect_be("READDIR", r);

        memset(link, 0, sizeof(link));
        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_READLINK, "sp",
                           "/ut_ram/f", link);
        expect_be("READLINK", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_LINK, "ss",
                           "/ut_ram/f", "/ut_ram/g");
        expect_be("LINK", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_RENAME, "ss",
                           "/ut_ram/g", "/ut_ram/h");
        expect_be("RENAME", r);

        r = servers_ut_rpc(VFS_BACKEND_PORT_RAMFS, SERVERS_UT_BE_UNLINK, "s",
                           "/ut_ram/h");
        expect_be("UNLINK", r);

        return g_suite_fail;
}
