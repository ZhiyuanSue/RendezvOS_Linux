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

/* Geometry / FAT cache — for leaf coop nest I/O. */
u32 fat32_rofs_bps(const fat32_rofs_t *fs);
u32 fat32_rofs_bpc(const fat32_rofs_t *fs);
u32 fat32_rofs_root_clus(const fat32_rofs_t *fs);
bool fat32_rofs_has_fat_cache(const fat32_rofs_t *fs);
u64 fat32_rofs_clus_offset(const fat32_rofs_t *fs, u32 clus);
i64 fat32_rofs_fat_next(fat32_rofs_t *fs, u32 clus, u32 *next_out);

#endif /* _FAT32_ROFS_H_ */
