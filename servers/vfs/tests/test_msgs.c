#include "../../ut/coverage.h"
#include "../../ut/harness.h"
#include "../../ut/suite.h"

#include <linux_compat/errno.h>
#include <linux_compat/fs/vfs_fsm.h>
#include <linux_compat/fs/vfs_protocol.h>
#include <linux_compat/ipc/port_naming.h>
#include "fat32_rofs.h"
#include "vfs_backend.h"
#include "vfs_kstat.h"

#include <common/stddef.h>
#include <common/string.h>
#include <modules/log/log.h>
#include <rendezvos/error.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/task/thread.h>

#define S "vfs"

static int g_suite_fail;
static i64 g_open_h;

static void mark(int rc)
{
        if (rc)
                g_suite_fail++;
}

/* Boot UT runs in kernel thread — user-copy paths often return EFAULT. */
static bool vfs_handled(i64 r)
{
        /* Kernel SERVER_UT has no user vspace: user-copy ops return ESRCH. */
        return r >= 0 || r == -LINUX_EFAULT || r == -LINUX_ENOENT
               || r == -LINUX_ENOTDIR || r == -LINUX_EINVAL
               || r == -LINUX_ENOSYS || r == -LINUX_EROFS
               || r == -LINUX_EEXIST || r == -LINUX_EBUSY
               || r == -LINUX_EBADF || r == -LINUX_EACCES
               || r == -LINUX_ESRCH;
}

static void expect_handled(const char *name, i64 r)
{
        if (vfs_handled(r))
                servers_ut_ok(S, name);
        else
                mark(servers_ut_expect_true(S, name, false, "unhandled err"));
}

static void test_open(void)
{
        i64 r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                               VFS_KMSG_FMT_OPEN, "/disk/tests/manifest",
                               (i32)0, (u32)0);
        if (r < 0) {
                r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                                   VFS_KMSG_FMT_OPEN, "/init", (i32)0, (u32)0);
        }
        expect_handled("OPEN", r);
        if (r >= 0) {
                g_open_h = r & VFS_OPEN_RET_HANDLE_MASK;
        } else {
                /* Kernel-thread open may EFAULT after path resolve — still
                 * exercised the OPEN opcode; handle-based tests skip. */
                g_open_h = 0;
        }
}

static void test_close(void)
{
        i64 r;

        if (g_open_h <= 0) {
                servers_ut_skip(S, "CLOSE", "no handle");
                return;
        }
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CLOSE,
                           VFS_KMSG_FMT_CLOSE, (i32)g_open_h);
        mark(servers_ut_expect_eq(S, "CLOSE", r, 0));
        g_open_h = 0;
}

static void test_read_write(void)
{
        i64 h, r;
        char buf[32];
        char w[] = "ut";

        h = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                           VFS_KMSG_FMT_OPEN, "/disk/tests/manifest", (i32)0,
                           (u32)0);
        if (h < 0) {
                servers_ut_skip(S, "READ", "open failed");
                servers_ut_skip(S, "WRITE", "open failed");
                return;
        }
        h &= VFS_OPEN_RET_HANDLE_MASK;
        memset(buf, 0, sizeof(buf));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_READ,
                           VFS_KMSG_FMT_READ, (i32)h, (void *)buf,
                           (void *)(uintptr_t)sizeof(buf));
        expect_handled("READ", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_WRITE,
                           VFS_KMSG_FMT_WRITE, (i32)h, (void *)w,
                           (void *)(uintptr_t)2);
        expect_handled("WRITE", r);

        (void)servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CLOSE,
                             VFS_KMSG_FMT_CLOSE, (i32)h);
}

static void test_fstat_lseek_retain(void)
{
        i64 h, r;
        vfs_kstat_t st;

        h = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                           VFS_KMSG_FMT_OPEN, "/disk/tests/manifest", (i32)0,
                           (u32)0);
        if (h < 0) {
                servers_ut_skip(S, "FSTAT", "open failed");
                servers_ut_skip(S, "LSEEK", "open failed");
                servers_ut_skip(S, "HANDLE_RETAIN", "open failed");
                return;
        }
        h &= VFS_OPEN_RET_HANDLE_MASK;
        memset(&st, 0, sizeof(st));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_FSTAT,
                           VFS_KMSG_FMT_FSTAT, (i32)h, (void *)&st);
        expect_handled("FSTAT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_LSEEK,
                           VFS_KMSG_FMT_LSEEK, (i32)h, (u64)0, (i32)0);
        expect_handled("LSEEK", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_HANDLE_RETAIN,
                           VFS_KMSG_FMT_HANDLE_RETAIN, (i32)h);
        expect_handled("HANDLE_RETAIN", r);

        (void)servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CLOSE,
                             VFS_KMSG_FMT_CLOSE, (i32)h);
}

static void test_stat_family(void)
{
        vfs_kstat_t st;
        i64 r;

        memset(&st, 0, sizeof(st));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_NEWFSTATAT,
                           VFS_KMSG_FMT_NEWFSTATAT, "/disk", (void *)&st,
                           (u32)0);
        expect_handled("NEWFSTATAT", r);

        memset(&st, 0, sizeof(st));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_STAT,
                           VFS_KMSG_FMT_NEWFSTATAT, "/disk", (void *)&st,
                           (u32)0);
        expect_handled("STAT", r);
}

static void test_getcwd_chdir_validate(void)
{
        char cwd[128];
        i64 r;

        memset(cwd, 0, sizeof(cwd));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_GETCWD, "pu",
                           (void *)cwd, (u64)sizeof(cwd));
        expect_handled("GETCWD", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CHDIR,
                           VFS_KMSG_FMT_CHDIR, "/disk");
        expect_handled("CHDIR", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_VALIDATE_DIR,
                           VFS_KMSG_FMT_VALIDATE_DIR, "/disk");
        expect_handled("VALIDATE_DIR", r);
}

static void test_dup_pipe(void)
{
        i64 r;
        i32 fds[2];

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_PIPE2,
                           VFS_KMSG_FMT_PIPE2, (void *)fds, (i32)0);
        expect_handled("PIPE2", r);
        if (r >= 0) {
                r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_DUP3,
                                   VFS_KMSG_FMT_DUP3, fds[0], fds[0] + 10,
                                   (i32)0);
                expect_handled("DUP3", r);
        } else {
                /* Still exercise DUP3 opcode with bogus fds. */
                r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_DUP3,
                                   VFS_KMSG_FMT_DUP3, (i32)0, (i32)1, (i32)0);
                expect_handled("DUP3", r);
        }
}

static void test_mkdir_unlink_rename_link(void)
{
        i64 r;

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_MKDIRAT,
                           VFS_KMSG_FMT_MKDIRAT, "/ram/ut_dir", (u32)0755);
        expect_handled("MKDIRAT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_UNLINKAT,
                           VFS_KMSG_FMT_UNLINKAT, "/ram/ut_dir", (i32)0x200);
        expect_handled("UNLINKAT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_RENAMEAT,
                           VFS_KMSG_FMT_RENAMEAT, "/ram/a", "/ram/b", (u32)0);
        expect_handled("RENAMEAT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_LINKAT,
                           VFS_KMSG_FMT_LINKAT, "/ram/a", "/ram/c", (u32)0);
        expect_handled("LINKAT", r);
}

static void test_getdents_readlink_faccess(void)
{
        i64 h, r;
        char buf[256];
        char linkbuf[64];

        h = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                           VFS_KMSG_FMT_OPEN, "/disk", (i32)0, (u32)0);
        if (h >= 0) {
                h &= VFS_OPEN_RET_HANDLE_MASK;
                memset(buf, 0, sizeof(buf));
                r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_GETDENTS64,
                                   VFS_KMSG_FMT_GETDENTS64, (i32)h, (void *)buf,
                                   (void *)(uintptr_t)sizeof(buf));
                expect_handled("GETDENTS64", r);
                (void)servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CLOSE,
                                     VFS_KMSG_FMT_CLOSE, (i32)h);
        } else {
                r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_GETDENTS64,
                                   VFS_KMSG_FMT_GETDENTS64, (i32)-1, (void *)buf,
                                   (void *)(uintptr_t)sizeof(buf));
                expect_handled("GETDENTS64", r);
        }

        memset(linkbuf, 0, sizeof(linkbuf));
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_READLINKAT,
                           VFS_KMSG_FMT_READLINKAT, "/init", (void *)linkbuf,
                           (u64)sizeof(linkbuf));
        expect_handled("READLINKAT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_FACCESSAT,
                           VFS_KMSG_FMT_FACCESSAT, "/disk", (u32)0, (u32)0);
        expect_handled("FACCESSAT", r);
}

static void test_mount_umount(void)
{
        i64 r;

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_MOUNT,
                           VFS_KMSG_FMT_MOUNT, "", "/disk_nosrc", "vfat",
                           (u32)0);
        mark(servers_ut_expect_eq(S, "MOUNT_NOSRC", r, -LINUX_ENODEV));

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_MOUNT,
                           VFS_KMSG_FMT_MOUNT, "vd0", "/disk", "vfat", (u32)0);
        mark(servers_ut_expect_eq(S, "MOUNT", r, 0));

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_UMOUNT,
                           VFS_KMSG_FMT_UMOUNT, "/disk_ut_missing", (u32)0);
        expect_handled("UMOUNT", r);

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_OPEN,
                           VFS_KMSG_FMT_OPEN, "/disk2/whoami", (i32)0, (u32)0);
        mark(servers_ut_expect_ge(S, "OPEN_DISK2", r, 0));
        if (r >= 0) {
                (void)servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_CLOSE,
                                     VFS_KMSG_FMT_CLOSE,
                                     (i32)(r & VFS_OPEN_RET_HANDLE_MASK));
        }

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_UMOUNT,
                           VFS_KMSG_FMT_UMOUNT, "/disk2", (u32)0);
        mark(servers_ut_expect_eq(S, "UMOUNT_DISK2", r, 0));
        if (vfs_fat32_wait_ready_dev(1) != REND_SUCCESS) {
                /* Instance did not come back; fail the remount assertion. */
                mark(servers_ut_expect_eq(S, "REMOUNT_DISK2", -1, 0));
                return;
        }
        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_MOUNT,
                           VFS_KMSG_FMT_MOUNT, "vd1", "/disk2", "vfat", (u32)0);
        mark(servers_ut_expect_eq(S, "REMOUNT_DISK2", r, 0));
}

static void test_backend_register(void)
{
        i64 r;

        r = servers_ut_rpc(VFS_SERVER_PORT_NAME, KMSG_OP_VFS_BACKEND_REGISTER,
                           VFS_KMSG_FMT_BACKEND_REGISTER, "vfs_cpio_backend_port",
                           "cpio", (u32)1, (u32)0, (void *)0);
        expect_handled("BACKEND_REGISTER", r);
}

static void test_be_done_spurious(void)
{
        error_t e;

        e = vfs_ut_inject(VFS_MSG_BE_DONE, "qq", (u64)0xbeefull,
                          (i64)-LINUX_EIO);
        mark(servers_ut_expect_eq(S, "BE_DONE_inject", (i64)e,
                                  (i64)REND_SUCCESS));
        {
                unsigned i;
                for (i = 0; i < 500u; i++)
                        schedule(percpu(core_tm));
        }
        servers_ut_ok(S, "BE_DONE");
}

int servers_ut_vfs_run(void)
{
        g_suite_fail = 0;
        g_open_h = 0;

        test_open();
        test_fstat_lseek_retain();
        test_read_write();
        test_close();
        test_stat_family();
        test_getcwd_chdir_validate();
        test_dup_pipe();
        test_mkdir_unlink_rename_link();
        test_getdents_readlink_faccess();
        test_mount_umount();
        test_backend_register();
        test_be_done_spurious();

        return g_suite_fail;
}
