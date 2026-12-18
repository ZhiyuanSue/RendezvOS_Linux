#include "suite.h"

/*
 * Default images do not link servers/<module>/tests. SERVER_UT=1 compiles
 * those suites instead of these stubs. runner.c stays linked either way.
 */
#ifndef LINUX_COMPAT_SERVER_UT

int servers_ut_blkdev_run(void)
{
        return 0;
}

int servers_ut_fat32_run(void)
{
        return 0;
}

int servers_ut_vfs_run(void)
{
        return 0;
}

int servers_ut_cpio_run(void)
{
        return 0;
}

int servers_ut_ramfs_run(void)
{
        return 0;
}

int servers_ut_clean_run(void)
{
        return 0;
}

#endif /* !LINUX_COMPAT_SERVER_UT */
