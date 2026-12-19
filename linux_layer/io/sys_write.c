#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/errno.h>
#include <linux_compat/linux_mm_radix.h>
#include <linux_compat/proc_compat.h>
#include <modules/log/log.h>
#include <syscall.h>

/*
 * Stdout/stderr bytes use `log_put_locked()` — same UART path as `printk`
 * / `log.c`, with SMP serialization compatible with `pr_*`.
 *
 * Later: dispatch on a per-task fd table to VFS-backed `file` objects; fd 1/2
 * stay wired to this backend.
 *
 * `user_buf` reaches us as a plain u64 and is copied out through
 * `linux_mm_load_from_user()`, never dereferenced in place: the range gate
 * alone cannot prove the pages exist, and a fault taken on our side of the
 * boundary panics instead of returning EFAULT.
 */

#define LINUX_WRITE_MAX_CHUNK (4096u)
#define LINUX_WRITE_TOTAL_CAP (0x100000u) /* 1 MiB per syscall */

i64 sys_write_impl(i32 fd, u64 user_buf, u64 count)
{
        if (count == 0)
                return 0;

        if (count > LINUX_WRITE_TOTAL_CAP)
                return -LINUX_EINVAL;

        if (fd != 1 && fd != 2)
                return -LINUX_EBADF;

        if (!linux_mm_user_range_ok(user_buf, count))
                return -LINUX_EFAULT;

        VSpace* vs = linux_current_vs();
        u8 buf[LINUX_WRITE_MAX_CHUNK];
        u64 total = 0;

        while (total < count) {
                u64 chunk = count - total;
                if (chunk > LINUX_WRITE_MAX_CHUNK)
                        chunk = LINUX_WRITE_MAX_CHUNK;
                if (linux_mm_load_from_user(vs, user_buf + total, buf,
                                            (size_t)chunk)
                    != REND_SUCCESS) {
                        /*
                         * Earlier chunks are already on the console and cannot
                         * be taken back, so report them as a short write rather
                         * than an error that claims nothing happened.
                         */
                        return total != 0 ? (i64)total : -LINUX_EFAULT;
                }
                log_put_locked(buf, chunk);
                total += chunk;
        }

        return (i64)count;
}
