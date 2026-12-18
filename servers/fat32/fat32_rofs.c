#include "fat32_rofs.h"

#include <common/string.h>
#include <linux_compat/errno.h>
#include <modules/log/log.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>

/* —— on-disk constants —— */
#define FAT_ATTR_RO   0x01u
#define FAT_ATTR_HID  0x02u
#define FAT_ATTR_SYS  0x04u
#define FAT_ATTR_VOL  0x08u
#define FAT_ATTR_DIR  0x10u
#define FAT_ATTR_ARC  0x20u
#define FAT_ATTR_LFN  0x0fu

#define FAT_DIR_ENT_SIZE 32u
#define FAT_LFN_CHARS    13u
#define FAT_EOC_MIN      0x0ffffff8u
#define FAT_BAD          0x0ffffff7u
#define FAT_MASK         0x0fffffffu

#define FAT32_S_IFDIR 0040000u
#define FAT32_S_IFREG 0100000u
#define FAT32_DIR_MODE (FAT32_S_IFDIR | 0555u)
#define FAT32_REG_MODE (FAT32_S_IFREG | 0444u)

struct fat32_rofs {
        fat32_rofs_read_fn read;
        void *ctx;
        u32 bps; /* bytes per sector */
        u32 spc; /* sectors per cluster */
        u32 reserved;
        u32 fats;
        u32 fat_secs;
        u32 root_clus;
        u32 bpc; /* bytes per cluster */
        u64 fat_off;
        u64 data_off;
        u8 *sec;
        u64 sec_nr; /* cached sector index, ~0ull if none */
        u8 *clus_buf; /* one cluster scratch for chain I/O */
        u32 *fat_cache; /* optional full FAT mirror; NULL if OOM */
        u32 fat_entries;
};

static char fat32_tolower(char c)
{
        if (c >= 'A' && c <= 'Z')
                return (char)(c - 'A' + 'a');
        return c;
}

static bool fat32_name_eq(const char *a, const char *b)
{
        u64 i;

        if (!a || !b)
                return false;
        for (i = 0; a[i] || b[i]; i++) {
                if (fat32_tolower(a[i]) != fat32_tolower(b[i]))
                        return false;
        }
        return true;
}

static i64 fat32_read_raw(fat32_rofs_t *fs, u64 off, void *buf, u64 len)
{
        i64 n;

        if (!fs || !fs->read || !buf)
                return -LINUX_EINVAL;
        n = fs->read(off, buf, len, fs->ctx);
        if (n < 0)
                return n;
        if ((u64)n != len)
                return -LINUX_EIO;
        return n;
}

static i64 fat32_read_sector(fat32_rofs_t *fs, u64 sec_nr)
{
        i64 n;

        if (fs->sec_nr == sec_nr)
                return 0;
        n = fat32_read_raw(fs, sec_nr * fs->bps, fs->sec, fs->bps);
        if (n < 0)
                return n;
        fs->sec_nr = sec_nr;
        return 0;
}

static u32 fat32_clus_to_sec(const fat32_rofs_t *fs, u32 clus)
{
        return (u32)(fs->reserved + fs->fats * fs->fat_secs
                     + (clus - 2u) * fs->spc);
}

static i64 fat32_fat_get(fat32_rofs_t *fs, u32 clus, u32 *next_out)
{
        u64 off;
        u64 sec;
        u32 in_sec;
        i64 err;
        u32 v;

        if (!next_out || clus < 2)
                return -LINUX_EINVAL;
        if (fs->fat_cache) {
                if (clus >= fs->fat_entries)
                        return -LINUX_EIO;
                *next_out = fs->fat_cache[clus] & FAT_MASK;
                return 0;
        }
        off = fs->fat_off + (u64)clus * 4u;
        sec = off / fs->bps;
        in_sec = (u32)(off % fs->bps);
        err = fat32_read_sector(fs, sec);
        if (err < 0)
                return err;
        v = (u32)fs->sec[in_sec] | ((u32)fs->sec[in_sec + 1] << 8)
            | ((u32)fs->sec[in_sec + 2] << 16)
            | ((u32)fs->sec[in_sec + 3] << 24);
        *next_out = v & FAT_MASK;
        return 0;
}

static bool fat32_clus_eof(u32 clus)
{
        return clus >= FAT_EOC_MIN || clus == FAT_BAD || clus < 2;
}

/*
 * Read @len bytes starting at @file_off within the cluster chain that
 * begins at @first. Destination may be any length (not sector-aligned).
 */
static i64 fat32_read_cluster(fat32_rofs_t *fs, u32 clus)
{
        u64 off = (u64)fat32_clus_to_sec(fs, clus) * fs->bps;

        if (!fs->clus_buf)
                return -LINUX_ENOMEM;
        return fat32_read_raw(fs, off, fs->clus_buf, fs->bpc);
}

static i64 fat32_chain_read(fat32_rofs_t *fs, u32 first, u32 file_size,
                            u64 file_off, void *buf, u64 len)
{
        u8 *dst = buf;
        u64 done = 0;
        u32 clus = first;
        u64 skip = file_off;
        i64 err;

        if (!buf)
                return -LINUX_EINVAL;
        if (file_off >= file_size)
                return 0;
        if (len > file_size - file_off)
                len = file_size - file_off;

        while (clus && !fat32_clus_eof(clus) && done < len) {
                u64 chunk;

                if (skip >= fs->bpc) {
                        skip -= fs->bpc;
                } else {
                        err = fat32_read_cluster(fs, clus);
                        if (err < 0)
                                return err;
                        chunk = fs->bpc - skip;
                        if (chunk > len - done)
                                chunk = len - done;
                        memcpy(dst + done, fs->clus_buf + skip, (size_t)chunk);
                        done += chunk;
                        skip = 0;
                }

                {
                        u32 next;

                        err = fat32_fat_get(fs, clus, &next);
                        if (err < 0)
                                return err;
                        clus = next;
                }
        }
        return (i64)done;
}

static void fat32_short_name(const u8 *ent, char *out, u64 cap)
{
        char name[9];
        char ext[4];
        u32 i, nlen = 0, elen = 0;

        if (!out || cap == 0)
                return;
        out[0] = '\0';
        for (i = 0; i < 8; i++) {
                char c = (char)ent[i];

                if (c == ' ')
                        break;
                name[nlen++] = c;
        }
        name[nlen] = '\0';
        for (i = 0; i < 3; i++) {
                char c = (char)ent[8 + i];

                if (c == ' ')
                        break;
                ext[elen++] = c;
        }
        ext[elen] = '\0';
        if (elen == 0) {
                strncpy(out, name, cap - 1);
        } else {
                /* name.ext */
                u64 pos = 0;

                for (i = 0; name[i] && pos + 1 < cap; i++)
                        out[pos++] = name[i];
                if (pos + 1 < cap)
                        out[pos++] = '.';
                for (i = 0; ext[i] && pos + 1 < cap; i++)
                        out[pos++] = ext[i];
                out[pos] = '\0';
        }
        out[cap - 1] = '\0';
}

static void fat32_lfn_slot(const u8 *ent, u16 *ucs, u32 *nchars)
{
        static const u8 offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28,
                                     30 };
        u32 i;

        for (i = 0; i < 13; i++) {
                u16 ch = (u16)ent[offs[i]] | ((u16)ent[offs[i] + 1] << 8);

                if (ch == 0x0000 || ch == 0xffff)
                        break;
                if (*nchars < FAT32_ROFS_NAME_MAX)
                        ucs[(*nchars)++] = ch;
        }
}

static void fat32_ucs_to_utf8(const u16 *ucs, u32 n, char *out, u64 cap)
{
        u32 i;
        u64 pos = 0;

        if (!out || cap == 0)
                return;
        for (i = 0; i < n && pos + 1 < cap; i++) {
                u16 ch = ucs[i];

                if (ch < 0x80) {
                        out[pos++] = (char)ch;
                } else if (ch < 0x800) {
                        if (pos + 2 >= cap)
                                break;
                        out[pos++] = (char)(0xc0 | (ch >> 6));
                        out[pos++] = (char)(0x80 | (ch & 0x3f));
                } else {
                        if (pos + 3 >= cap)
                                break;
                        out[pos++] = (char)(0xe0 | (ch >> 12));
                        out[pos++] = (char)(0x80 | ((ch >> 6) & 0x3f));
                        out[pos++] = (char)(0x80 | (ch & 0x3f));
                }
        }
        out[pos] = '\0';
}

typedef struct fat32_dir_iter {
        fat32_rofs_t *fs;
        u32 clus;
        u32 file_size; /* ~0u for directories (cluster-chained) */
        u64 off; /* byte offset in directory stream */
        bool done;
        u16 lfn_ucs[FAT32_ROFS_NAME_MAX];
        u32 lfn_n;
        bool have_lfn;
} fat32_dir_iter_t;

static void fat32_dir_iter_init(fat32_dir_iter_t *it, fat32_rofs_t *fs,
                                u32 clus)
{
        it->fs = fs;
        it->clus = clus;
        it->file_size = ~0u;
        it->off = 0;
        it->done = false;
        it->lfn_n = 0;
        it->have_lfn = false;
        memset(it->lfn_ucs, 0, sizeof(it->lfn_ucs));
}

static i64 fat32_dir_next_raw(fat32_dir_iter_t *it, u8 ent[FAT_DIR_ENT_SIZE])
{
        i64 n;

        if (it->done)
                return 0;
        /*
         * Directory size is not stored on FAT32; walk until a 0x00 entry or
         * cluster-chain EOF. Use a large size so chain_read does not clamp.
         */
        n = fat32_chain_read(it->fs, it->clus, 0xffffffffu, it->off, ent,
                             FAT_DIR_ENT_SIZE);
        if (n < 0)
                return n;
        if (n == 0) {
                it->done = true;
                return 0;
        }
        it->off += FAT_DIR_ENT_SIZE;
        if (ent[0] == 0x00) {
                it->done = true;
                return 0;
        }
        return FAT_DIR_ENT_SIZE;
}

typedef struct fat32_dirent_decoded {
        char name[FAT32_ROFS_NAME_MAX + 1];
        u32 first_cluster;
        u32 size;
        u8 attr;
        bool valid;
} fat32_dirent_decoded_t;

static i64 fat32_dir_next(fat32_dir_iter_t *it, fat32_dirent_decoded_t *out)
{
        memset(out, 0, sizeof(*out));

        for (;;) {
                u8 ent[FAT_DIR_ENT_SIZE];
                i64 n = fat32_dir_next_raw(it, ent);
                u8 attr;

                if (n < 0)
                        return n;
                if (n == 0)
                        return 0;
                if (ent[0] == 0xe5)
                        continue;

                attr = ent[11];
                if ((attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) {
                        u8 ord = ent[0];
                        u16 slot[FAT_LFN_CHARS];
                        u32 sn = 0;
                        u32 seq;

                        if (ord & 0x40) {
                                it->lfn_n = 0;
                                it->have_lfn = true;
                        }
                        if (!it->have_lfn)
                                continue;
                        fat32_lfn_slot(ent, slot, &sn);
                        seq = (u32)(ord & 0x1f);
                        if (seq == 0 || seq > 20)
                                continue;
                        /* LFN slots arrive high→low; place into absolute
                         * positions. */
                        {
                                u32 base = (seq - 1u) * FAT_LFN_CHARS;
                                u32 i;

                                for (i = 0; i < sn; i++) {
                                        if (base + i < FAT32_ROFS_NAME_MAX)
                                                it->lfn_ucs[base + i] = slot[i];
                                }
                                if (base + sn > it->lfn_n)
                                        it->lfn_n = base + sn;
                        }
                        continue;
                }

                if (attr & FAT_ATTR_VOL) {
                        it->have_lfn = false;
                        it->lfn_n = 0;
                        continue;
                }

                if (it->have_lfn && it->lfn_n > 0) {
                        fat32_ucs_to_utf8(it->lfn_ucs, it->lfn_n, out->name,
                                          sizeof(out->name));
                } else {
                        fat32_short_name(ent, out->name, sizeof(out->name));
                }
                it->have_lfn = false;
                it->lfn_n = 0;

                if (out->name[0] == '\0')
                        continue;
                if (fat32_name_eq(out->name, ".")
                    || fat32_name_eq(out->name, ".."))
                        continue;

                out->attr = attr;
                out->size = (u32)ent[28] | ((u32)ent[29] << 8)
                            | ((u32)ent[30] << 16) | ((u32)ent[31] << 24);
                out->first_cluster =
                        (u32)ent[26] | ((u32)ent[27] << 8)
                        | ((u32)ent[20] << 16) | ((u32)ent[21] << 24);
                out->valid = true;
                return 1;
        }
}

static i64 fat32_find_in_dir(fat32_rofs_t *fs, u32 dir_clus, const char *name,
                             fat32_rofs_stat_t *out)
{
        fat32_dir_iter_t it;
        fat32_dirent_decoded_t de;
        i64 n;

        fat32_dir_iter_init(&it, fs, dir_clus);
        for (;;) {
                n = fat32_dir_next(&it, &de);
                if (n < 0)
                        return n;
                if (n == 0)
                        return -LINUX_ENOENT;
                if (!fat32_name_eq(de.name, name))
                        continue;
                out->first_cluster = de.first_cluster;
                out->size = de.size;
                out->is_dir = (de.attr & FAT_ATTR_DIR) != 0;
                out->mode = out->is_dir ? FAT32_DIR_MODE : FAT32_REG_MODE;
                return 0;
        }
}

fat32_rofs_t *fat32_rofs_open(fat32_rofs_read_fn read, void *ctx)
{
        struct allocator *alloc = percpu(kallocator);
        fat32_rofs_t *fs;
        u8 *bpb;
        i64 n;
        u16 bps;
        u8 spc;
        u16 reserved;
        u8 fats;
        u32 fat_secs;
        u32 root_clus;
        u16 sig;

        if (!read || !alloc || !alloc->m_alloc || !alloc->m_free)
                return NULL;

        /* BPB buffer must be heap — virtio DMA must not target stack. */
        bpb = alloc->m_alloc(alloc, 512);
        if (!bpb)
                return NULL;
        n = read(0, bpb, 512, ctx);
        if (n < 0 || (u64)n != 512) {
                alloc->m_free(alloc, bpb);
                return NULL;
        }

        sig = (u16)bpb[510] | ((u16)bpb[511] << 8);
        if (sig != 0xaa55) {
                alloc->m_free(alloc, bpb);
                return NULL;
        }

        bps = (u16)bpb[11] | ((u16)bpb[12] << 8);
        spc = bpb[13];
        reserved = (u16)bpb[14] | ((u16)bpb[15] << 8);
        fats = bpb[16];
        fat_secs = (u32)bpb[36] | ((u32)bpb[37] << 8) | ((u32)bpb[38] << 16)
                   | ((u32)bpb[39] << 24);
        root_clus = (u32)bpb[44] | ((u32)bpb[45] << 8) | ((u32)bpb[46] << 16)
                    | ((u32)bpb[47] << 24);

        /* FAT32: BPB_FATSz16 must be 0; sectors/cluster power of two. */
        if (bps == 0 || spc == 0 || fats == 0 || fat_secs == 0
            || root_clus < 2) {
                alloc->m_free(alloc, bpb);
                return NULL;
        }
        if (((u16)bpb[22] | ((u16)bpb[23] << 8)) != 0) {
                alloc->m_free(alloc, bpb);
                return NULL; /* FAT12/16 */
        }
        if ((bps & (bps - 1u)) != 0 || (spc & (spc - 1u)) != 0) {
                alloc->m_free(alloc, bpb);
                return NULL;
        }

        fs = alloc->m_alloc(alloc, sizeof(*fs));
        if (!fs) {
                alloc->m_free(alloc, bpb);
                return NULL;
        }
        memset(fs, 0, sizeof(*fs));
        fs->sec = alloc->m_alloc(alloc, bps);
        fs->clus_buf = alloc->m_alloc(alloc, (size_t)bps * spc);
        if (!fs->sec || !fs->clus_buf) {
                if (fs->sec)
                        alloc->m_free(alloc, fs->sec);
                if (fs->clus_buf)
                        alloc->m_free(alloc, fs->clus_buf);
                alloc->m_free(alloc, bpb);
                alloc->m_free(alloc, fs);
                return NULL;
        }

        fs->read = read;
        fs->ctx = ctx;
        fs->bps = bps;
        fs->spc = spc;
        fs->reserved = reserved;
        fs->fats = fats;
        fs->fat_secs = fat_secs;
        fs->root_clus = root_clus;
        fs->bpc = bps * spc;
        fs->fat_off = (u64)reserved * bps;
        fs->data_off = (u64)(reserved + fats * fat_secs) * bps;
        fs->sec_nr = ~0ull;
        fs->fat_entries = (fat_secs * bps) / 4u;
        /*
         * Best-effort FAT mirror — step FSM needs this so chain walks
         * do not nest-read FAT sectors on every cluster hop. Caller must
         * supply a boot read path that does not race the blk leaf (direct
         * virtio before blk enters coop, or equivalent).
         */
        if (fs->fat_entries > 2 && fs->fat_entries < (1u << 20)) {
                size_t bytes = (size_t)fs->fat_entries * 4u;
                u32 *cache = alloc->m_alloc(alloc, bytes);

                if (cache) {
                        i64 nread = fat32_read_raw(fs, fs->fat_off, cache,
                                                   bytes);

                        if (nread == (i64)bytes) {
                                fs->fat_cache = cache;
                        } else {
                                alloc->m_free(alloc, cache);
                        }
                }
        }
        alloc->m_free(alloc, bpb);
        return fs;
}

void fat32_rofs_close(fat32_rofs_t *fs)
{
        struct allocator *alloc = percpu(kallocator);

        if (!fs || !alloc || !alloc->m_free)
                return;
        if (fs->sec)
                alloc->m_free(alloc, fs->sec);
        if (fs->clus_buf)
                alloc->m_free(alloc, fs->clus_buf);
        if (fs->fat_cache)
                alloc->m_free(alloc, fs->fat_cache);
        alloc->m_free(alloc, fs);
}

void fat32_rofs_set_read(fat32_rofs_t *fs, fat32_rofs_read_fn read, void *ctx)
{
        if (!fs)
                return;
        fs->read = read;
        fs->ctx = ctx;
        fs->sec_nr = ~0ull;
}

i64 fat32_rofs_lookup_r(fat32_rofs_t *fs, const char *path,
                        fat32_rofs_stat_t *out)
{
        char norm[VFS_PATH_MAX];
        const char *p;
        u32 clus;
        fat32_rofs_stat_t st;

        if (!fs || !path || !out)
                return -LINUX_EINVAL;

        vfs_path_normalize(path, norm, sizeof(norm));
        if (vfs_path_is_root(norm)) {
                out->first_cluster = fs->root_clus;
                out->size = 0;
                out->is_dir = true;
                out->mode = FAT32_DIR_MODE;
                return 0;
        }

        clus = fs->root_clus;
        p = norm;
        if (*p == '/')
                p++;

        while (*p) {
                char comp[FAT32_ROFS_NAME_MAX + 1];
                u64 i = 0;
                i64 err;

                while (*p && *p != '/' && i + 1 < sizeof(comp))
                        comp[i++] = *p++;
                comp[i] = '\0';
                while (*p == '/')
                        p++;
                if (comp[0] == '\0')
                        continue;

                err = fat32_find_in_dir(fs, clus, comp, &st);
                if (err != 0)
                        return err;
                if (*p && !st.is_dir)
                        return -LINUX_ENOTDIR;
                clus = st.first_cluster;
                if (!*p) {
                        *out = st;
                        return 0;
                }
                if (clus < 2)
                        return -LINUX_ENOENT;
        }
        return -LINUX_ENOENT;
}

bool fat32_rofs_lookup(fat32_rofs_t *fs, const char *path,
                       fat32_rofs_stat_t *out)
{
        return fat32_rofs_lookup_r(fs, path, out) == 0;
}

i64 fat32_rofs_read(fat32_rofs_t *fs, const fat32_rofs_stat_t *st, u64 offset,
                    void *buf, u64 len)
{
        if (!fs || !st || !buf)
                return -LINUX_EINVAL;
        if (st->is_dir)
                return -LINUX_EISDIR;
        if (st->first_cluster < 2 && st->size > 0)
                return -LINUX_EIO;
        if (st->size == 0 || st->first_cluster < 2)
                return 0;
        return fat32_chain_read(fs, st->first_cluster, st->size, offset, buf,
                                len);
}

u32 fat32_rofs_bps(const fat32_rofs_t *fs)
{
        return fs ? fs->bps : 0;
}

u32 fat32_rofs_bpc(const fat32_rofs_t *fs)
{
        return fs ? fs->bpc : 0;
}

u32 fat32_rofs_root_clus(const fat32_rofs_t *fs)
{
        return fs ? fs->root_clus : 0;
}

bool fat32_rofs_has_fat_cache(const fat32_rofs_t *fs)
{
        return fs && fs->fat_cache;
}

u64 fat32_rofs_clus_offset(const fat32_rofs_t *fs, u32 clus)
{
        if (!fs || clus < 2)
                return 0;
        return (u64)fat32_clus_to_sec(fs, clus) * fs->bps;
}

i64 fat32_rofs_fat_next(fat32_rofs_t *fs, u32 clus, u32 *next_out)
{
        if (!fs || !fs->fat_cache)
                return -LINUX_EIO;
        return fat32_fat_get(fs, clus, next_out);
}

i64 fat32_rofs_readdir(fat32_rofs_t *fs, const char *dirpath, u64 index,
                       vfs_dirent_t *out)
{
        fat32_rofs_stat_t st;
        fat32_dir_iter_t it;
        fat32_dirent_decoded_t de;
        u64 seen = 0;
        i64 n;

        if (!fs || !dirpath || !out)
                return -LINUX_EINVAL;
        {
                i64 lr = fat32_rofs_lookup_r(fs, dirpath, &st);

                if (lr < 0)
                        return lr; /* includes -EAGAIN for nest window fill */
                if (!st.is_dir)
                        return -LINUX_ENOTDIR;
        }

        if (index == 0) {
                memset(out, 0, sizeof(*out));
                strncpy(out->name, ".", sizeof(out->name) - 1);
                out->d_type = VFS_DT_DIR;
                return 0;
        }
        if (index == 1) {
                memset(out, 0, sizeof(*out));
                strncpy(out->name, "..", sizeof(out->name) - 1);
                out->d_type = VFS_DT_DIR;
                return 0;
        }

        fat32_dir_iter_init(&it, fs, st.first_cluster);
        for (;;) {
                n = fat32_dir_next(&it, &de);
                if (n < 0)
                        return n;
                if (n == 0)
                        return 1; /* EOF — match cpio_rofs_readdir */
                if (seen + 2 == index) {
                        memset(out, 0, sizeof(*out));
                        strncpy(out->name, de.name, sizeof(out->name) - 1);
                        out->d_type = (de.attr & FAT_ATTR_DIR) ? VFS_DT_DIR
                                                               : VFS_DT_REG;
                        return 0;
                }
                seen++;
        }
}

enum {
        FAT32_STEP_LOOKUP = 1,
        FAT32_STEP_READ = 2,
        FAT32_STEP_READDIR = 3,
};

enum {
        FAT32_RD_LOOKUP = 0,
        FAT32_RD_SCAN = 1,
};

static void fat32_step_clear_scan(fat32_step_t *s)
{
        s->dir_off = 0;
        s->dir_done = false;
        s->lfn_n = 0;
        s->have_lfn = false;
        memset(s->lfn_ucs, 0, sizeof(s->lfn_ucs));
}

static void fat32_step_load_iter(const fat32_step_t *s, fat32_dir_iter_t *it)
{
        fat32_dir_iter_init(it, s->fs, s->dir_clus);
        it->off = s->dir_off;
        it->done = s->dir_done;
        it->lfn_n = s->lfn_n;
        it->have_lfn = s->have_lfn;
        memcpy(it->lfn_ucs, s->lfn_ucs, sizeof(it->lfn_ucs));
}

static void fat32_step_save_iter(fat32_step_t *s, const fat32_dir_iter_t *it)
{
        s->dir_off = it->off;
        s->dir_done = it->done;
        s->lfn_n = it->lfn_n;
        s->have_lfn = it->have_lfn;
        memcpy(s->lfn_ucs, it->lfn_ucs, sizeof(s->lfn_ucs));
}

static bool fat32_step_next_comp(fat32_step_t *s)
{
        const char *p = s->norm + s->path_off;
        u64 i = 0;

        while (*p == '/')
                p++;
        if (*p == '\0') {
                s->path_off = (u32)(p - s->norm);
                s->comp[0] = '\0';
                s->have_comp = false;
                return false;
        }
        while (*p && *p != '/' && i + 1 < sizeof(s->comp))
                s->comp[i++] = *p++;
        s->comp[i] = '\0';
        while (*p == '/')
                p++;
        s->path_off = (u32)(p - s->norm);
        s->have_comp = s->comp[0] != '\0';
        return s->have_comp;
}

void fat32_step_lookup_init(fat32_step_t *s, fat32_rofs_t *fs, const char *path)
{
        memset(s, 0, sizeof(*s));
        s->fs = fs;
        s->kind = FAT32_STEP_LOOKUP;
        vfs_path_normalize(path ? path : "", s->norm, sizeof(s->norm));
        s->dir_clus = fs ? fs->root_clus : 0;
        s->path_off = 0;
}

void fat32_step_read_init(fat32_step_t *s, fat32_rofs_t *fs,
                          const fat32_rofs_stat_t *st, u64 offset, void *buf,
                          u64 len)
{
        memset(s, 0, sizeof(*s));
        s->fs = fs;
        s->kind = FAT32_STEP_READ;
        if (st)
                s->st = *st;
        s->file_off = offset;
        s->dst = buf;
        s->remain = len;
        s->cur_clus = st ? st->first_cluster : 0;
        s->skip = offset;
        /* Clamp once. Resume must not re-clamp against a shrinking window. */
        if (st && offset < st->size && s->remain > (u64)st->size - offset)
                s->remain = (u64)st->size - offset;
        else if (st && offset >= st->size)
                s->remain = 0;
}

void fat32_step_readdir_init(fat32_step_t *s, fat32_rofs_t *fs,
                             const char *dirpath, u64 index, vfs_dirent_t *out)
{
        memset(s, 0, sizeof(*s));
        s->fs = fs;
        s->kind = FAT32_STEP_READDIR;
        vfs_path_normalize(dirpath ? dirpath : "", s->norm, sizeof(s->norm));
        s->dir_clus = fs ? fs->root_clus : 0;
        s->rd_index = index;
        s->de_out = out;
        s->rd_phase = FAT32_RD_LOOKUP;
}

static i64 fat32_step_lookup_run(fat32_step_t *s, fat32_rofs_stat_t *st_out)
{
        fat32_rofs_t *fs = s->fs;

        if (!fs || !st_out)
                return -LINUX_EINVAL;
        if (vfs_path_is_root(s->norm)) {
                st_out->first_cluster = fs->root_clus;
                st_out->size = 0;
                st_out->is_dir = true;
                st_out->mode = FAT32_DIR_MODE;
                return 0;
        }

        for (;;) {
                fat32_dir_iter_t it;
                fat32_dirent_decoded_t de;
                i64 n;

                if (!s->have_comp && !fat32_step_next_comp(s))
                        return -LINUX_ENOENT;

                fat32_step_load_iter(s, &it);
                for (;;) {
                        n = fat32_dir_next(&it, &de);
                        if (n < 0) {
                                fat32_step_save_iter(s, &it);
                                return n;
                        }
                        if (n == 0) {
                                fat32_step_save_iter(s, &it);
                                return -LINUX_ENOENT;
                        }
                        if (!fat32_name_eq(de.name, s->comp))
                                continue;

                        s->st.first_cluster = de.first_cluster;
                        s->st.size = de.size;
                        s->st.is_dir = (de.attr & FAT_ATTR_DIR) != 0;
                        s->st.mode = s->st.is_dir ? FAT32_DIR_MODE
                                                  : FAT32_REG_MODE;
                        s->have_comp = false;
                        if (s->norm[s->path_off] != '\0') {
                                if (!s->st.is_dir)
                                        return -LINUX_ENOTDIR;
                                if (s->st.first_cluster < 2)
                                        return -LINUX_ENOENT;
                                s->dir_clus = s->st.first_cluster;
                                fat32_step_clear_scan(s);
                                break;
                        }
                        *st_out = s->st;
                        fat32_step_save_iter(s, &it);
                        return 0;
                }
        }
}

static i64 fat32_step_read_run(fat32_step_t *s)
{
        fat32_rofs_t *fs = s->fs;
        i64 err;

        if (!fs || !s->dst)
                return -LINUX_EINVAL;
        if (s->st.is_dir)
                return -LINUX_EISDIR;
        if (s->st.first_cluster < 2 && s->st.size > 0)
                return -LINUX_EIO;
        if (s->st.size == 0 || s->st.first_cluster < 2)
                return 0;
        if (s->file_off >= s->st.size || s->remain == 0)
                return 0;

        while (s->cur_clus && !fat32_clus_eof(s->cur_clus)
               && s->done < s->remain) {
                u64 chunk;
                u32 next;

                /*
                 * Skip full clusters before the window. Advance the FAT
                 * cursor only after fat_get succeeds so EAGAIN can resume.
                 */
                if (s->skip >= fs->bpc) {
                        err = fat32_fat_get(fs, s->cur_clus, &next);
                        if (err < 0)
                                return err;
                        s->skip -= fs->bpc;
                        s->cur_clus = next;
                        continue;
                }

                err = fat32_read_cluster(fs, s->cur_clus);
                if (err < 0)
                        return err;
                chunk = fs->bpc - s->skip;
                if (chunk > s->remain - s->done)
                        chunk = s->remain - s->done;
                memcpy(s->dst + s->done, fs->clus_buf + s->skip, (size_t)chunk);
                s->done += chunk;
                s->skip = 0;
                if (s->done >= s->remain)
                        break;

                err = fat32_fat_get(fs, s->cur_clus, &next);
                if (err < 0)
                        return err;
                s->cur_clus = next;
        }
        return (i64)s->done;
}

static i64 fat32_step_readdir_run(fat32_step_t *s)
{
        vfs_dirent_t *out = s->de_out;
        i64 n;

        if (!s->fs || !out)
                return -LINUX_EINVAL;

        if (s->rd_phase == FAT32_RD_LOOKUP) {
                fat32_step_t look;
                fat32_rofs_stat_t st;
                i64 lr;

                fat32_step_lookup_init(&look, s->fs, s->norm);
                /* Reuse this step's scan cursor while looking up the dir. */
                look.dir_clus = s->dir_clus;
                look.path_off = s->path_off;
                look.have_comp = s->have_comp;
                memcpy(look.comp, s->comp, sizeof(look.comp));
                look.dir_off = s->dir_off;
                look.dir_done = s->dir_done;
                look.lfn_n = s->lfn_n;
                look.have_lfn = s->have_lfn;
                memcpy(look.lfn_ucs, s->lfn_ucs, sizeof(look.lfn_ucs));
                memcpy(look.norm, s->norm, sizeof(look.norm));

                lr = fat32_step_lookup_run(&look, &st);
                s->dir_clus = look.dir_clus;
                s->path_off = look.path_off;
                s->have_comp = look.have_comp;
                memcpy(s->comp, look.comp, sizeof(s->comp));
                s->dir_off = look.dir_off;
                s->dir_done = look.dir_done;
                s->lfn_n = look.lfn_n;
                s->have_lfn = look.have_lfn;
                memcpy(s->lfn_ucs, look.lfn_ucs, sizeof(s->lfn_ucs));
                if (lr < 0)
                        return lr;
                if (!st.is_dir)
                        return -LINUX_ENOTDIR;
                s->st = st;
                s->rd_phase = FAT32_RD_SCAN;
                s->dir_clus = st.first_cluster;
                fat32_step_clear_scan(s);
                s->seen = 0;
        }

        if (s->rd_index == 0) {
                memset(out, 0, sizeof(*out));
                strncpy(out->name, ".", sizeof(out->name) - 1);
                out->d_type = VFS_DT_DIR;
                return 0;
        }
        if (s->rd_index == 1) {
                memset(out, 0, sizeof(*out));
                strncpy(out->name, "..", sizeof(out->name) - 1);
                out->d_type = VFS_DT_DIR;
                return 0;
        }

        for (;;) {
                fat32_dir_iter_t it;
                fat32_dirent_decoded_t de;

                fat32_step_load_iter(s, &it);
                n = fat32_dir_next(&it, &de);
                fat32_step_save_iter(s, &it);
                if (n < 0)
                        return n;
                if (n == 0)
                        return 1;
                if (s->seen + 2 == s->rd_index) {
                        memset(out, 0, sizeof(*out));
                        strncpy(out->name, de.name, sizeof(out->name) - 1);
                        out->d_type = (de.attr & FAT_ATTR_DIR) ? VFS_DT_DIR
                                                               : VFS_DT_REG;
                        return 0;
                }
                s->seen++;
        }
}

i64 fat32_step_run(fat32_step_t *s, fat32_rofs_stat_t *st_out)
{
        if (!s || !s->fs)
                return -LINUX_EINVAL;
        switch (s->kind) {
        case FAT32_STEP_LOOKUP:
                return fat32_step_lookup_run(s, st_out);
        case FAT32_STEP_READ:
                return fat32_step_read_run(s);
        case FAT32_STEP_READDIR:
                return fat32_step_readdir_run(s);
        default:
                return -LINUX_EINVAL;
        }
}
