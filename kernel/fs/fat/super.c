#include <nucleus/fs/seq_file.h>
#include <nucleus/time/timer.h>
#include "fat.h"

// The first sector. The numbers are not aligned.
struct boot_sector {
    u8 jump[3];
    char system_id[8];
    u16 sector_size;
    u8 sectors_per_cluster;
    u16 reserved;
    u8 fats;
    u16 dir_entries;
    u16 sectors;
    u8 media;
    u16 fat_length;
    u16 sectors_per_track, heads;
    u32 hidden;
    u32 total_sectors;
    union {
        struct {
            u8 drive, state, signature;
            u32 volume_id;
        } __attribute__((packed)) fat16;
        struct {
            u32 length;
            u16 flags, version;
            u32 root_cluster;
            u16 info_sector, backup;
            u8 reserved[12];
            u8 drive, state, signature;
            u32 volume_id;
        } __attribute__((packed)) fat32;
    };
} __attribute__((packed));

_Static_assert(sizeof(struct boot_sector) == 71, "bad boot sector layout");

#define STATE_DIRTY 1
#define MAX_FAT12 0xFF4
#define MAX_FAT16 0xFFF4
#define MAX_FAT32 0x0FFFFFF6

struct info_sector {
    u32 signature1;
    u32 reserved1[120];
    u32 signature2;
    u32 free_clusters, next_cluster;
    u32 reserved2[4];
};

_Static_assert(sizeof(struct info_sector) == 512, "bad info sector layout");

#define INFO_SIGNATURE1 0x41615252
#define INFO_SIGNATURE2 0x61417272

void fat_error(struct super_block* sb, cstr fmt, ...) {
    struct fat_sb* sbi = FAT_SB(sb);
    char text[160];
    va_list args;

    va_start(args, fmt);
    kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    if (sbi->panic_on_error)
        pr_emerg("fat: %s: %s\n", sb->bdev->dev.name, text);

    pr_err("fat: %s: error: %s\n", sb->bdev->dev.name, text);

    if (!sbi->continue_on_error && !(sb->flags & SB_RDONLY)) {
        pr_crit("fat: %s: now read-only\n", sb->bdev->dev.name);
        sb->flags |= SB_RDONLY;
    }
}

// Options ---------------------------------------------------------------------

static bool set_flag(cstr option, cstr name, bool* flag) {
    if (strcmp(option, name)) return false;

    *flag = true;

    return true;
}

// "name=number". False if it is another option, or the number is wrong.
static bool set_number(cstr option, cstr name, int base, u32* value) {
    usize length = strlen(name);

    return !strncmp(option, name, length) && option[length] == '=' &&
           parse_u32(option + length + 1, base, value);
}

static bool parse_option(struct fat_sb* sbi, cstr option) {
    // What Linux knows, but what makes no difference here
    static const cstr ignored[] = {
        "check=n", "check=normal", "check=r", "check=relaxed", "usefree", "nodots", "dotsOK=no", "nfs", "discard",
        "nodiscard", "dos1xfloppy", "debug", "uni_xlate=0", "nonumtail=0", "flush",
    };
    static const struct {
        cstr name;
        u32 flags;
    } short_names[] = {
        { "lower", SHORT_SHOW_LOWER | SHORT_CREATE_WIN95 }, { "win95", SHORT_CREATE_WIN95 },
        { "winnt", SHORT_SHOW_WINNT | SHORT_CREATE_WINNT }, { "mixed", SHORT_SHOW_WINNT | SHORT_CREATE_WIN95 },
    };
    u32 number;

    if (set_number(option, "uid", 10, &sbi->uid) || set_number(option, "gid", 10, &sbi->gid) ||
        set_flag(option, "quiet", &sbi->quiet) || set_flag(option, "showexec", &sbi->showexec) ||
        set_flag(option, "sys_immutable", &sbi->sys_immutable))
        return true;

    if (set_number(option, "umask", 8, &number)) {
        sbi->fmask = sbi->dmask = number & 0777;
        return true;
    }

    if (set_number(option, "fmask", 8, &number)) {
        sbi->fmask = number & 0777;
        return true;
    }

    if (set_number(option, "dmask", 8, &number)) {
        sbi->dmask = number & 0777;
        return true;
    }

    // Who else may set times. The usual rules are used instead.
    if (set_number(option, "allow_utime", 8, &number)) return true;

    if (set_number(option, "codepage", 10, &number)) {
        const struct fat_codepage* page = fat_find_codepage(number);

        if (page)
            sbi->codepage = page;

        return page;
    }

    if (!strcmp(option, "tz=UTC")) {
        sbi->time_offset = 0;
        return true;
    }

    if (!strncmp(option, "time_offset=", 12)) {
        bool negative = option[12] == '-';

        if (!parse_u32(option + 12 + negative, 10, &number) || number > 24 * 60) return false;

        sbi->time_offset = (negative ? -1 : 1) * (i64)number * 60 * NSEC_PER_SEC;
        return true;
    }

    if (!strncmp(option, "errors=", 7)) {
        cstr what = option + 7;

        sbi->panic_on_error = !strcmp(what, "panic");
        sbi->continue_on_error = !strcmp(what, "continue");

        return sbi->panic_on_error || sbi->continue_on_error || !strcmp(what, "remount-ro");
    }

    if (sbi->vfat) {
        if (set_flag(option, "utf8", &sbi->utf8) || set_flag(option, "utf8=1", &sbi->utf8) ||
            set_flag(option, "utf8=true", &sbi->utf8) || set_flag(option, "utf8=yes", &sbi->utf8) ||
            set_flag(option, "iocharset=utf8", &sbi->utf8) || set_flag(option, "rodir", &sbi->rodir))
            return true;

        if (!strcmp(option, "utf8=0") || !strcmp(option, "utf8=no") || !strcmp(option, "utf8=false") ||
            !strcmp(option, "iocharset=iso8859-1")) {
            sbi->utf8 = false;
            return true;
        }

        if (!strcmp(option, "nonumtail") || !strcmp(option, "nonumtail=1")) {
            sbi->numtail = false;
            return true;
        }

        for (usize i = 0; i < sizeof(short_names) / sizeof(short_names[0]); i++) {
            if (!strncmp(option, "shortname=", 10) && !strcmp(option + 10, short_names[i].name)) {
                sbi->shortname = short_names[i].flags;
                return true;
            }
        }
    }

    for (usize i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (!strcmp(option, ignored[i])) return true;
    }

    return false;
}

static int parse_options(struct fat_sb* sbi, cstr text) {
    char* copy = text ? kstrdup(text) : NULL;
    char* save = NULL;
    int error = 0;

    if (!copy) return text ? -ENOMEM : 0;

    for (char* option = strtok_r(copy, ",", &save); option; option = strtok_r(NULL, ",", &save)) {
        if (parse_option(sbi, option)) continue;

        pr_err("fat: unknown mount option or bad value: %s\n", option);
        error = -EINVAL;
        break;
    }

    kfree(copy);

    return error;
}

static void fat_show_options(struct seq_file* m, struct super_block* sb) {
    struct fat_sb* sbi = FAT_SB(sb);

    if (sbi->uid)
        seq_printf(m, ",uid=%u", sbi->uid);

    if (sbi->gid)
        seq_printf(m, ",gid=%u", sbi->gid);

    seq_printf(m, ",fmask=%04o,dmask=%04o,codepage=%u", sbi->fmask, sbi->dmask, sbi->codepage->number);

    if (sbi->vfat) {
        seq_printf(m, ",iocharset=%s", sbi->utf8 ? "utf8" : "iso8859-1");
        seq_printf(m, ",shortname=%s", sbi->shortname & SHORT_SHOW_LOWER ? "lower" :
                                       sbi->shortname & SHORT_CREATE_WINNT ? "winnt" :
                                       sbi->shortname & SHORT_SHOW_WINNT ? "mixed" : "win95");

        if (!sbi->numtail)
            seq_puts(m, ",nonumtail");

        if (sbi->rodir)
            seq_puts(m, ",rodir");
    }

    if (sbi->quiet)
        seq_puts(m, ",quiet");

    if (sbi->showexec)
        seq_puts(m, ",showexec");

    if (sbi->sys_immutable)
        seq_puts(m, ",sys_immutable");

    if (sbi->time_offset)
        seq_printf(m, ",time_offset=%d", (int)(sbi->time_offset / (60 * NSEC_PER_SEC)));

    seq_printf(m, ",errors=%s", sbi->panic_on_error ? "panic" : sbi->continue_on_error ? "continue" : "remount-ro");
}

// Mounting ----------------------------------------------------------------------

static void fat_statfs(struct super_block* sb, struct kstatfs* st) {
    struct fat_sb* sbi = FAT_SB(sb);

    // Takes long only the first time
    if (!sbi->free_known)
        fat_count_free(sb);

    st->bsize = sbi->cluster_size;
    st->blocks = sbi->max_cluster - FAT_START;
    st->bfree = st->bavail = sbi->free_clusters == UINT32_MAX ? 0 : sbi->free_clusters;
    st->fsid = sb->dev;
    st->namelen = sbi->vfat ? VFS_NAME_MAX : 12;
}

static void fat_sync_fs(struct super_block* sb) {
    struct fat_sb* sbi = FAT_SB(sb);
    struct buffer b;

    if (sbi->bits != 32 || sb_bread(sb, sbi->info_sector, &b)) return;

    struct info_sector* info = (struct info_sector*)b.data;

    mutex_lock(&sbi->lock);

    if (info->signature1 == INFO_SIGNATURE1 && info->signature2 == INFO_SIGNATURE2 &&
        (info->free_clusters != sbi->free_clusters || info->next_cluster != sbi->next_free)) {
        info->free_clusters = sbi->free_clusters;
        info->next_cluster = sbi->next_free;
        mark_buffer_dirty(sb, &b);
    }

    mutex_unlock(&sbi->lock);
    brelse(&b);
}

// Marks it as in use, so that a check follows a crash
static void set_dirty(struct super_block* sb, bool dirty) {
    struct fat_sb* sbi = FAT_SB(sb);
    struct buffer b;

    // It needs a check in any case then
    if (sbi->was_dirty) return;
    if (sb_bread(sb, 0, &b)) return;

    struct boot_sector* boot = (struct boot_sector*)b.data;
    u8* state = sbi->bits == 32 ? &boot->fat32.state : &boot->fat16.state;

    *state = dirty ? *state | STATE_DIRTY : *state & ~STATE_DIRTY;
    mark_buffer_dirty(sb, &b);
    brelse(&b);
}

static void fat_put_super(struct super_block* sb) {
    if (!(sb->flags & SB_RDONLY)) {
        fat_sync_fs(sb);
        set_dirty(sb, false);
    }

    kfree(FAT_SB(sb));
}

static int fat_remount(struct super_block* sb, u32 flags, cstr text) {
    bool read_only = flags & MS_RDONLY, was_read_only = sb->flags & SB_RDONLY;

    // As on Linux, the other options have to be valid, but stay as they are
    struct fat_sb unused = *FAT_SB(sb);
    int error = parse_options(&unused, text);

    if (error) return error;

    if (read_only && !was_read_only) {
        fat_sync_fs(sb);
        set_dirty(sb, false);
    } else if (!read_only && was_read_only) {
        set_dirty(sb, true);
    }

    return 0;
}

static bool fat_same_name(struct super_block* sb, cstr a, cstr b) {
    return FAT_SB(sb)->names->same(sb, a, b);
}

static const struct super_operations fat_sops = {
    .evict_inode = fat_evict_inode,
    .put_super = fat_put_super,
    .write_inode = fat_write_inode,
    .map_blocks = fat_map_blocks,
    .trim = fat_trim,
    .sync_fs = fat_sync_fs,
    .remount = fat_remount,
    .statfs = fat_statfs,
    .show_options = fat_show_options,
    .same_name = fat_same_name,
};

static bool is_power_of_2(u32 number) {
    return number && !(number & (number - 1));
}

static cstr find_damage(const struct boot_sector* boot) {
    if (!is_power_of_2(boot->sector_size) || boot->sector_size < 512 || boot->sector_size > 4096)
        return "bad sector size";
    if (!is_power_of_2(boot->sectors_per_cluster)) return "bad cluster size";
    if (!boot->reserved) return "no reserved sectors";
    if (!boot->fats) return "no table";
    if (boot->media < 0xF8 && boot->media != 0xF0) return "bad media byte";
    if (!boot->fat_length && !boot->fat32.length) return "no table";
    if (boot->dir_entries % (boot->sector_size / sizeof(struct fat_dirent))) return "bad size of the root directory";

    return NULL;
}

static int read_layout(struct super_block* sb, const struct boot_sector* boot) {
    struct fat_sb* sbi = FAT_SB(sb);
    cstr name = sb->bdev->dev.name;
    cstr damage = find_damage(boot);

    if (damage) {
        if (!(sb->flags & SB_SILENT))
            pr_err("fat: %s: no FAT file system found: %s\n", name, damage);

        return -EINVAL;
    }

    u32 size = boot->sector_size;
    int error = sb_set_blocksize(sb, size);

    if (error) {
        pr_err("fat: %s: the device cannot do sectors of %u bytes\n", name, size);
        return error;
    }

    bool is_fat32 = !boot->fat_length;
    u64 sectors = boot->sectors ? boot->sectors : boot->total_sectors;

    sbi->sectors_per_cluster = boot->sectors_per_cluster;
    sbi->cluster_size = size * boot->sectors_per_cluster;
    sbi->fats = boot->fats;
    sbi->fat_start = boot->reserved;
    sbi->fat_length = is_fat32 ? boot->fat32.length : boot->fat_length;
    sbi->volume_id = is_fat32 ? boot->fat32.volume_id : boot->fat16.volume_id;
    sbi->was_dirty = (is_fat32 ? boot->fat32.state : boot->fat16.state) & STATE_DIRTY;

    u64 root = sbi->fat_start + (u64)sbi->fats * sbi->fat_length;
    u64 data = root + boot->dir_entries * sizeof(struct fat_dirent) / size;

    if (sectors > UINT32_MAX || data + sbi->sectors_per_cluster > sectors) {
        pr_err("fat: %s: the sizes in the boot sector are wrong\n", name);
        return -EINVAL;
    }

    sbi->root_start = root;
    sbi->root_entries = boot->dir_entries;
    sbi->data_start = data;

    // The number of clusters alone tells FAT12 and FAT16 apart
    u32 clusters = (sectors - data) / sbi->sectors_per_cluster;

    sbi->bits = is_fat32 ? 32 : clusters > MAX_FAT12 ? 16 : 12;

    u64 in_table = (u64)sbi->fat_length * size * 8 / sbi->bits;

    if (in_table <= FAT_START || clusters > (sbi->bits == 32 ? MAX_FAT32 : sbi->bits == 16 ? MAX_FAT16 : MAX_FAT12)) {
        pr_err("fat: %s: bad number of clusters: %u\n", name, clusters);
        return -EINVAL;
    }

    if (clusters > in_table - FAT_START)
        clusters = in_table - FAT_START;

    sbi->max_cluster = clusters + FAT_START;

    if (sectors * size > bdev_nr_bytes(sb->bdev))
        pr_warn("fat: %s: the file system is larger than the device\n", name);

    if (is_fat32) {
        sbi->root_cluster = boot->fat32.root_cluster;
        sbi->info_sector = boot->fat32.info_sector ? boot->fat32.info_sector : 1;
    }

    return 0;
}

static void read_info(struct super_block* sb) {
    struct fat_sb* sbi = FAT_SB(sb);
    struct buffer b;

    sbi->free_clusters = UINT32_MAX;
    sbi->next_free = FAT_START;

    if (sbi->bits != 32 || sb_bread(sb, sbi->info_sector, &b)) return;

    const struct info_sector* info = (const struct info_sector*)b.data;

    if (info->signature1 != INFO_SIGNATURE1 || info->signature2 != INFO_SIGNATURE2) {
        pr_warn("fat: %s: the info sector is damaged\n", sb->bdev->dev.name);
    } else {
        if (info->free_clusters <= sbi->max_cluster - FAT_START)
            sbi->free_clusters = info->free_clusters;

        if (info->next_cluster >= FAT_START && info->next_cluster < sbi->max_cluster)
            sbi->next_free = info->next_cluster;
    }

    brelse(&b);
}

int fat_fill_super(struct super_block* sb, cstr options, const struct fat_names* names, bool vfat) {
    struct fat_sb* sbi = kzalloc(sizeof(*sbi));
    struct boot_sector boot;
    struct inode* root;

    if (!sbi) return -ENOMEM;

    sb->private_data = sbi;
    mutex_init(&sbi->lock);
    sbi->names = names;
    sbi->vfat = vfat;
    sbi->uid = current->cred.fsuid;
    sbi->gid = current->cred.fsgid;
    sbi->fmask = sbi->dmask = current->fs->umask;
    sbi->codepage = fat_find_codepage(437);
    sbi->shortname = SHORT_SHOW_WINNT | SHORT_CREATE_WIN95;
    sbi->numtail = true;
#ifdef CONFIG_FAT_DEFAULT_UTF8
    sbi->utf8 = vfat;
#endif

    int error = parse_options(sbi, options);

    if (!error && bdev_read(sb->bdev, 0, &boot, sizeof(boot)) != sizeof(boot))
        error = -EIO;

    if (!error)
        error = read_layout(sb, &boot);

    if (error) {
        kfree(sbi);
        return error;
    }

    read_info(sb);
    sb->s_op = &fat_sops;
    sb->magic = MSDOS_SUPER_MAGIC;
    sb->max_bytes = UINT32_MAX;
    sb->flags |= SB_FIXED_OWNER | SB_NO_HOLES;
    sb->time_gran = 2 * NSEC_PER_SEC;
    error = fat_make_root(sb, &root);

    if (!error) {
        sb->root = d_make_root(root);

        if (!sb->root) {
            iput(root);
            error = -ENOMEM;
        }
    }

    if (error) {
        pr_err("fat: %s: cannot read the root directory\n", sb->bdev->dev.name);
        kfree(sbi);
        return error;
    }

    if (sbi->was_dirty)
        pr_warn("fat: %s: was not unmounted, run fsck.fat\n", sb->bdev->dev.name);

    if (!(sb->flags & SB_RDONLY))
        set_dirty(sb, true);

    return 0;
}
