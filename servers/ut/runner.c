#include "harness.h"
#include "suite.h"

#include <modules/log/log.h>

int servers_ut_run_all(void)
{
        int fails = 0;

        servers_ut_reset_counts();
        pr_info("[server_ut] ========== BEGIN ==========\n");

        fails += servers_ut_blkdev_run();
        fails += servers_ut_fat32_run();
        fails += servers_ut_cpio_run();
        fails += servers_ut_ramfs_run();
        fails += servers_ut_vfs_run();
        fails += servers_ut_clean_run();

        pr_info("[server_ut] ========== SUMMARY pass=%u fail=%u skip=%u suite_fail=%d ==========\n",
                servers_ut_pass_count(),
                servers_ut_fail_count(),
                servers_ut_skip_count(),
                fails);

        if (servers_ut_fail_count() == 0 && fails == 0) {
                pr_info("[server_ut] ALL PASS\n");
        } else {
                pr_error("[server_ut] ALL DONE WITH FAILURES\n");
        }

        return (int)servers_ut_fail_count() + fails;
}
