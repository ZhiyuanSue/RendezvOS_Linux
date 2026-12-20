#ifndef _FAT32_ROFS_H_
#define _FAT32_ROFS_H_

#include <common/stdbool.h>
#include <common/types.h>
#include <linux_compat/fs/vfs_path.h>
#include <rendezvos/error.h>

#include "vfs_kstat.h"

/*
 * Whole-disk FAT32 (no partition table). I/O is a byte-range callback —
 * the leaf wires that to the block backend; this file never sees virtio.
 */

#define FAT32_ROFS_NAME_MAX 255u

typedef i64 (*fat32_rofs_read_fn)(u64 offset, void *buf, u64 len, void *ctx);
typedef i64 (*fat32_rofs_write_fn)(u64 offset, const void *buf, u64 len,
                                   void *ctx);

typedef struct fat32_rofs_stat {
        u32 first_cluster;
        u32 size;
        u32 mode;
        bool is_dir;
} fat32_rofs_stat_t;

typedef struct fat32_rofs fat32_rofs_t;

/* Pack first cluster + parent cluster into vfs_inode.storage. */
#define FAT32_INO_PACK(clus, parent)                                           \
        ((void *)(uintptr_t)(((u64)(u32)(parent) << 32) | (u32)(clus)))
#define FAT32_INO_CLUS(storage) ((u32)(uintptr_t)(storage))
#define FAT32_INO_PARENT(storage)                                              \
        ((u32)((u64)(uintptr_t)(storage) >> 32))

fat32_rofs_t *fat32_rofs_open(fat32_rofs_read_fn read, void *ctx);
void fat32_rofs_close(fat32_rofs_t *fs);

/** Set by the FAT leaf when probe/mount attempt finished (success or not). */
bool vfs_fat32_boot_ready(void);
bool vfs_fat32_boot_ready_dev(u32 dev);

/**
 * Start the FAT instance for @p dev if it is not running.
 * Mount paths call this; DEFINE_INIT does not BIND blk.
 */
void vfs_fat32_ensure_started_dev(u32 dev);
/**
 * Start @p dev if needed and wait until boot_ready. Boot / mount / UT.
 * Returns REND_SUCCESS, or -LINUX_ENODEV / -LINUX_EIO if the instance
 * cannot come up (bounded wait — never spins forever).
 */
error_t vfs_fat32_wait_ready_dev(u32 dev);

/**
 * Last vfat umount of this listen: stop the unused FAT instance.
 * No-op if the instance is still referenced or not running.
 */
void vfs_fat32_stop_listen(const char *listen);

/**
 * Queue the stop for a reaper kthread and return immediately — call this
 * from a server data thread (FSM rule: no blocking waits there).
 * Marks the instance not-serving now so remounts fail bounded meanwhile.
 * If the reaper cannot take the request, stop_pending stays set and the
 * next blocking ensure/wait_ready completes teardown.
 */
error_t vfs_fat32_stop_listen_async(const char *listen);

/**
 * Set after FAT boot finishes direct virtio I/O (open/FAT mirror).
 * Blk leaf must not enter coop until this is true when using virtio.
 */
bool vfs_fat32_boot_io_done(void);
bool vfs_fat32_boot_io_done_dev(u32 dev);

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
void fat32_rofs_set_write(fat32_rofs_t *fs, fat32_rofs_write_fn write,
                          void *ctx);

/*
 * Resumable parser cursor. The leaf owns one per job. On -EAGAIN the
 * cursor is unchanged except for I/O miss; after the missing cluster is
 * filled (or a dirty window is written), call fat32_step_run again.
 * Do not restart lookup/read/write/….
 */
typedef struct fat32_step {
        fat32_rofs_t *fs;
        u32 kind;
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
        u64 lfn_off; /* dir offset of first LFN slot for current entry */

        fat32_rofs_stat_t st;
        u64 file_off;
        u64 remain;
        u64 done;
        u8 *dst;
        const u8 *src;
        u32 cur_clus;
        u32 prev_clus;
        u64 skip;

        u64 rd_index;
        u64 seen;
        vfs_dirent_t *de_out;
        u32 rd_phase;

        u32 parent_clus;
        char name[FAT32_ROFS_NAME_MAX + 1];
        u32 wr_phase;
        u32 orig_clus;
        u32 orig_size;
        u64 wr_size;
        u32 new_clus;
        u32 slot_need;
        u64 slot_off;
        u32 slot_got;
        bool found;
        bool is_dirent;
        u8 dir_ents[21][32];
        u32 dir_nents;
        u32 dir_wrote;
} fat32_step_t;

void fat32_step_lookup_init(fat32_step_t *s, fat32_rofs_t *fs, const char *path);
void fat32_step_read_init(fat32_step_t *s, fat32_rofs_t *fs,
                          const fat32_rofs_stat_t *st, u64 offset, void *buf,
                          u64 len);
void fat32_step_readdir_init(fat32_step_t *s, fat32_rofs_t *fs,
                             const char *dirpath, u64 index, vfs_dirent_t *out);
void fat32_step_write_init(fat32_step_t *s, fat32_rofs_t *fs,
                           const fat32_rofs_stat_t *st, u32 parent_clus,
                           const char *name, u64 offset, const void *buf,
                           u64 len);
void fat32_step_trunc_init(fat32_step_t *s, fat32_rofs_t *fs,
                           const fat32_rofs_stat_t *st, u32 parent_clus,
                           const char *name, u64 size);
void fat32_step_create_init(fat32_step_t *s, fat32_rofs_t *fs, const char *path,
                            bool is_dir);
void fat32_step_unlink_init(fat32_step_t *s, fat32_rofs_t *fs, const char *path);
i64 fat32_step_run(fat32_step_t *s, fat32_rofs_stat_t *st_out);
u32 fat32_step_parent_clus(const fat32_step_t *s);

/* Geometry / FAT cache — for leaf coop nest I/O. */
u32 fat32_rofs_bps(const fat32_rofs_t *fs);
u32 fat32_rofs_bpc(const fat32_rofs_t *fs);
u32 fat32_rofs_root_clus(const fat32_rofs_t *fs);
bool fat32_rofs_has_fat_cache(const fat32_rofs_t *fs);
u64 fat32_rofs_clus_offset(const fat32_rofs_t *fs, u32 clus);
i64 fat32_rofs_fat_next(fat32_rofs_t *fs, u32 clus, u32 *next_out);
bool fat32_rofs_fat_dirty(const fat32_rofs_t *fs);
void fat32_rofs_fat_mark_clean(fat32_rofs_t *fs);
u64 fat32_rofs_fat_off(const fat32_rofs_t *fs);
u64 fat32_rofs_fat_bytes(const fat32_rofs_t *fs);
u32 fat32_rofs_fats(const fat32_rofs_t *fs);
const void *fat32_rofs_fat_cache(const fat32_rofs_t *fs);

#endif /* _FAT32_ROFS_H_ */
