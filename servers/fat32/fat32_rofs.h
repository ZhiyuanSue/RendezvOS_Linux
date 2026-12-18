#ifndef _FAT32_ROFS_H_
#define _FAT32_ROFS_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/fs/vfs_path.h>
#include <rendezvos/error.h>

#include "vfs_kstat.h"

/*
 * Read-only whole-disk FAT32 (no partition table). I/O is a byte-range
 * callback — the leaf wires that to the block backend; this file never
 * sees virtio.
 */

#define FAT32_ROFS_NAME_MAX 255u

typedef i64 (*fat32_rofs_read_fn)(u64 offset, void *buf, u64 len, void *ctx);

typedef struct fat32_rofs_stat {
        u32 first_cluster;
        u32 size;
        u32 mode;
        bool is_dir;
} fat32_rofs_stat_t;

typedef struct fat32_rofs fat32_rofs_t;

fat32_rofs_t *fat32_rofs_open(fat32_rofs_read_fn read, void *ctx);
void fat32_rofs_close(fat32_rofs_t *fs);

/** Set by the FAT leaf when probe/mount attempt finished (success or not). */
bool vfs_fat32_boot_ready(void);

/**
 * Set after FAT boot finishes direct virtio I/O (open/FAT mirror).
 * Blk leaf must not enter coop until this is true when using virtio.
 */
bool vfs_fat32_boot_io_done(void);

bool fat32_rofs_lookup(fat32_rofs_t *fs, const char *path,
                       fat32_rofs_stat_t *out);
/** Like lookup; returns 0 / -ENOENT / -EAGAIN (need more disk window) / … */
i64 fat32_rofs_lookup_r(fat32_rofs_t *fs, const char *path,
                        fat32_rofs_stat_t *out);
i64 fat32_rofs_read(fat32_rofs_t *fs, const fat32_rofs_stat_t *st, u64 offset,
                    void *buf, u64 len);
i64 fat32_rofs_readdir(fat32_rofs_t *fs, const char *dirpath, u64 index,
                       vfs_dirent_t *out);

void fat32_rofs_set_read(fat32_rofs_t *fs, fat32_rofs_read_fn read, void *ctx);

/*
 * Resumable parser cursor. The leaf owns one per job. On -EAGAIN the
 * cursor is unchanged except for I/O miss; after the missing cluster is
 * filled, call fat32_step_run again. Do not restart lookup/read/readdir.
 */
typedef struct fat32_step {
        fat32_rofs_t *fs;
        u32 kind; /* 1 lookup, 2 read, 3 readdir */
        char norm[VFS_PATH_MAX];
        u32 path_off;
        u32 dir_clus;
        char comp[FAT32_ROFS_NAME_MAX + 1];
        bool have_comp;

        u64 dir_off;
        bool dir_done;
        u16 lfn_ucs[FAT32_ROFS_NAME_MAX];
        u32 lfn_n;
        bool have_lfn;

        fat32_rofs_stat_t st;
        u64 file_off;
        u64 remain;
        u64 done;
        u8 *dst;
        u32 cur_clus;
        u64 skip;

        u64 rd_index;
        u64 seen;
        vfs_dirent_t *de_out;
        u32 rd_phase; /* 0 lookup dir, 1 scan */
} fat32_step_t;

void fat32_step_lookup_init(fat32_step_t *s, fat32_rofs_t *fs, const char *path);
void fat32_step_read_init(fat32_step_t *s, fat32_rofs_t *fs,
                          const fat32_rofs_stat_t *st, u64 offset, void *buf,
                          u64 len);
void fat32_step_readdir_init(fat32_step_t *s, fat32_rofs_t *fs,
                             const char *dirpath, u64 index, vfs_dirent_t *out);
i64 fat32_step_run(fat32_step_t *s, fat32_rofs_stat_t *st_out);

/* Geometry / FAT cache — for leaf coop nest I/O. */
u32 fat32_rofs_bps(const fat32_rofs_t *fs);
u32 fat32_rofs_bpc(const fat32_rofs_t *fs);
u32 fat32_rofs_root_clus(const fat32_rofs_t *fs);
bool fat32_rofs_has_fat_cache(const fat32_rofs_t *fs);
u64 fat32_rofs_clus_offset(const fat32_rofs_t *fs, u32 clus);
i64 fat32_rofs_fat_next(fat32_rofs_t *fs, u32 clus, u32 *next_out);

#endif /* _FAT32_ROFS_H_ */
