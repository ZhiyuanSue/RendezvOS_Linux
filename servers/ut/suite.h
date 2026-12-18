#ifndef _SERVERS_UT_SUITE_H_
#define _SERVERS_UT_SUITE_H_

/* Each returns number of hard failures in that suite (0 = ok). */
int servers_ut_blkdev_run(void);
int servers_ut_fat32_run(void);
int servers_ut_vfs_run(void);
int servers_ut_cpio_run(void);
int servers_ut_ramfs_run(void);
int servers_ut_clean_run(void);

/* Boot hook: run all suites; return fail count. */
int servers_ut_run_all(void);

#endif /* _SERVERS_UT_SUITE_H_ */
