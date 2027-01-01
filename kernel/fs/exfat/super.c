#include <nucleus/init.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/timer.h>
#include "exfat.h"

// The first sector. All offsets are in sectors.
struct boot_sector {
    u8 jump[3];
    char name[8];
    u8 zeros[53];                   // where FAT has its numbers, so that nobody takes it for that
    u64 partition_offset, sectors;
    u32 fat_offset, fat_length;
    u32 heap_offset, clusters;
    u32 root_cluster;
    u32 serial;
    u16 revision;
    u16 flags;
    u8 sector_bits, cluster_bits;   // the latter in sectors
    u8 fats;
    u8 drive;
    u8 percent_in_use;
    u8 reserved[7];
    u8 code[390];
    u16 signature;
} __attribute__((packed));

_Static_assert(sizeof(struct boot_sector) == 512, "bad boot sector layout");

#define VOLUME_SECOND_FAT 1
#define VOLUME_DIRTY 2
#define BOOT_SECTORS 11             // the next one has their checksum

void exfat_error(struct super_block* sb, cstr fmt, ...) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    char text[160];
    va_list args;

    va_start(args, fmt);
    kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    if (sbi->panic_on_error)
        pr_emerg("exfat: %s: %s\n", sb->bdev->dev.name, text);

    pr_err("exfat: %s: error: %s\n", sb->bdev->dev.name, text);

    if (!sbi->continue_on_error && !(sb->flags & SB_RDONLY)) {
        pr_crit("exfat: %s: now read-only\n", sb->bdev->dev.name);
        sb->flags |= SB_RDONLY;
    }
}

// Options ---------------------------------------------------------------------

// "name=number". False if it is another option, or the number is wrong.
static bool set_number(cstr option, cstr name, int base, u32* value) {
    usize length = strlen(name);

    return !strncmp(option, name, length) && option[length] == '=' &&
           parse_u32(option + length + 1, base, value);
}

static bool parse_option(struct exfat_sb* sbi, cstr option) {
    // What Linux knows, but what makes no difference here
    static const cstr ignored[] = {
        "iocharset=utf8", "utf8", "discard", "nodiscard", "debug", "namecase=0", "namecase=1", "sys_tz",
    };
    u32 number;

    if (set_number(option, "uid", 10, &sbi->uid) || set_number(option, "gid", 10, &sbi->gid)) return true;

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

    if (!strcmp(option, "keep_last_dots")) {
        sbi->keep_last_dots = true;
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

    for (usize i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (!strcmp(option, ignored[i])) return true;
    }

    return false;
}

static int parse_options(struct exfat_sb* sbi, cstr text) {
    char* copy = text ? kstrdup(text) : NULL;
    char* save = NULL;
    int error = 0;

    if (!copy) return text ? -ENOMEM : 0;

    for (char* option = strtok_r(copy, ",", &save); option; option = strtok_r(NULL, ",", &save)) {
        if (parse_option(sbi, option)) continue;

        pr_err("exfat: unknown mount option or bad value: %s\n", option);
        error = -EINVAL;
        break;
    }

    kfree(copy);

    return error;
}

static void exfat_show_options(struct seq_file* m, struct super_block* sb) {
    struct exfat_sb* sbi = EXFAT_SB(sb);

    if (sbi->uid)
        seq_printf(m, ",uid=%u", sbi->uid);

    if (sbi->gid)
        seq_printf(m, ",gid=%u", sbi->gid);

    seq_printf(m, ",fmask=%04o,dmask=%04o,iocharset=utf8", sbi->fmask, sbi->dmask);

    if (sbi->keep_last_dots)
        seq_puts(m, ",keep_last_dots");

    if (sbi->time_offset)
        seq_printf(m, ",time_offset=%d", (int)(sbi->time_offset / (60 * NSEC_PER_SEC)));

    seq_printf(m, ",errors=%s", sbi->panic_on_error ? "panic" : sbi->continue_on_error ? "continue" : "remount-ro");
}

// Mounting ----------------------------------------------------------------------

static void exfat_statfs(struct super_block* sb, struct kstatfs* st) {
    struct exfat_sb* sbi = EXFAT_SB(sb);

    st->bsize = sbi->cluster_size;
    st->blocks = sbi->clusters;
    st->bfree = st->bavail = sbi->free_clusters;
    st->fsid = sb->dev;
    st->namelen = VFS_NAME_MAX;
}

// Marks it as in use, so that a check follows a crash
static void set_dirty(struct super_block* sb, bool dirty) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct buffer b;

    if (sb_bread(sb, 0, &b)) return;

    struct boot_sector* boot = (struct boot_sector*)b.data;

    // It needs a check in any case if it was dirty before
    if (!sbi->was_dirty)
        boot->flags = dirty ? boot->flags | VOLUME_DIRTY : boot->flags & ~VOLUME_DIRTY;

    if (!dirty)
        boot->percent_in_use = (u64)(sbi->clusters - sbi->free_clusters) * 100 / sbi->clusters;

    mark_buffer_dirty(sb, &b);
    brelse(&b);
}

static void release(struct super_block* sb) {
    struct exfat_sb* sbi = EXFAT_SB(sb);

    exfat_close_chain(&sbi->bitmap);
    kvfree(sbi->upcase);
    kfree(sbi);
}

static void exfat_put_super(struct super_block* sb) {
    if (!(sb->flags & SB_RDONLY))
        set_dirty(sb, false);

    release(sb);
}

static int exfat_remount(struct super_block* sb, u32 flags, cstr text) {
    bool read_only = flags & MS_RDONLY, was_read_only = sb->flags & SB_RDONLY;

    // As with FAT, the other options have to be valid, but stay as they are
    struct exfat_sb* unused = kzalloc(sizeof(*unused));
    int error = unused ? parse_options(unused, text) : -ENOMEM;

    kfree(unused);

    if (!error && read_only != was_read_only)
        set_dirty(sb, !read_only);

    return error;
}

static const struct super_operations exfat_sops = {
    .evict_inode = exfat_evict_inode,
    .put_super = exfat_put_super,
    .write_inode = exfat_write_inode,
    .map_blocks = exfat_map_blocks,
    .trim = exfat_trim,
    .remount = exfat_remount,
    .statfs = exfat_statfs,
    .show_options = exfat_show_options,
    .same_name = exfat_same_name,
};

static int check_boot_checksum(struct super_block* sb) {
    u32 sum = 0;

    for (u32 sector = 0; sector <= BOOT_SECTORS; sector++) {
        struct buffer b;
        int error = sb_bread(sb, sector, &b);

        if (error) return error;

        if (sector == BOOT_SECTORS) {
            error = *(u32*)b.data == sum ? 0 : -EINVAL;
            brelse(&b);
            return error;
        }

        for (u32 i = 0; i < sb->blocksize; i++) {
            // The flags and percentage change all the time
            if (!sector && (i == 106 || i == 107 || i == 112)) continue;

            sum = (sum << 31 | sum >> 1) + b.data[i];
        }

        brelse(&b);
    }

    return 0;
}

static int read_layout(struct super_block* sb, const struct boot_sector* boot) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    cstr name = sb->bdev->dev.name;

    bool found = !memcmp(boot->name, "EXFAT   ", 8) && boot->signature == 0xAA55;

    // What FAT has here, so that nobody takes it for that
    for (u32 i = 0; i < sizeof(boot->zeros); i++)
        found = found && !boot->zeros[i];

    if (!found) {
        if (!(sb->flags & SB_SILENT))
            pr_err("exfat: %s: no exFAT file system found\n", name);

        return -EINVAL;
    }

    if (boot->sector_bits < 9 || boot->sector_bits > 12 || boot->cluster_bits > 25 - boot->sector_bits ||
        boot->revision >> 8 != 1 || !boot->fats || boot->fats > 2) {
        pr_err("exfat: %s: the boot sector is damaged, or of an unknown version\n", name);
        return -EINVAL;
    }

    if (boot->flags & VOLUME_SECOND_FAT) {
        pr_err("exfat: %s: the second table is in use, which is not supported\n", name);
        return -EINVAL;
    }

    int error = sb_set_blocksize(sb, 1U << boot->sector_bits);

    if (error) {
        pr_err("exfat: %s: the device cannot do sectors of %u bytes\n", name, 1U << boot->sector_bits);
        return error;
    }

    u64 heap_end = boot->heap_offset + ((u64)boot->clusters << boot->cluster_bits);
    u64 table_size = ((u64)boot->clusters + FIRST_CLUSTER) * sizeof(u32);

    if (!boot->clusters || boot->clusters > 0xFFFFFFF5 || boot->fat_offset < 24 || boot->sectors < heap_end ||
        (u64)boot->fat_length << boot->sector_bits < table_size || boot->root_cluster < FIRST_CLUSTER ||
        boot->root_cluster - FIRST_CLUSTER >= boot->clusters ||
        boot->fat_offset + (u64)boot->fat_length * boot->fats > boot->heap_offset) {
        pr_err("exfat: %s: the sizes in the boot sector are wrong\n", name);
        return -EINVAL;
    }

    if (heap_end << boot->sector_bits > bdev_nr_bytes(sb->bdev)) {
        pr_err("exfat: %s: the file system is larger than the device\n", name);
        return -EINVAL;
    }

    error = check_boot_checksum(sb);

    if (error) {
        pr_err("exfat: %s: the checksum of the boot sectors is wrong, run fsck.exfat\n", name);
        return error;
    }

    sbi->cluster_bits = boot->sector_bits + boot->cluster_bits;
    sbi->cluster_size = 1U << sbi->cluster_bits;
    sbi->blocks_per_cluster = 1U << boot->cluster_bits;
    sbi->clusters = boot->clusters;
    sbi->max_cluster = boot->clusters + FIRST_CLUSTER;
    sbi->fat_start = boot->fat_offset;
    sbi->heap_start = boot->heap_offset;
    sbi->serial = boot->serial;
    sbi->root_cluster = boot->root_cluster;
    sbi->next_free = FIRST_CLUSTER;
    sbi->was_dirty = boot->flags & VOLUME_DIRTY;

    return 0;
}

// The bitmap and the table of capital letters are listed in the root directory
static int find_tables(struct super_block* sb, struct inode* root) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct exfat_reader* r = exfat_reader_open(root);
    union exfat_entry* entry;
    int result = r ? 1 : -ENOMEM;

    for (u32 i = 0; result == 1; i++) {
        result = exfat_read_entry(r, i, &entry);

        if (result != 1 || !entry->type) break;

        if (entry->type == ENTRY_BITMAP && !(entry->bitmap.flags & 1) && !sbi->bitmap.start) {
            if (entry->bitmap.size < ((u64)sbi->clusters + 7) / 8)
                result = -EINVAL;
            else
                result = exfat_open_chain(sb, &sbi->bitmap, entry->bitmap.start, false, entry->bitmap.size) ? -EIO : 1;
        } else if (entry->type == ENTRY_UPCASE && !sbi->upcase) {
            int error = exfat_load_upcase(sb, entry);

            result = error ? error : 1;
        }
    }

    exfat_reader_close(r);

    if (result < 0) return result;

    if (!sbi->bitmap.start) {
        pr_err("exfat: %s: there is no bitmap of the clusters in use\n", sb->bdev->dev.name);
        return -EINVAL;
    }

    return sbi->upcase ? 0 : exfat_load_upcase(sb, NULL);
}

static int fill_super(struct super_block* sb, cstr options) {
    struct exfat_sb* sbi = kzalloc(sizeof(*sbi));
    struct boot_sector* boot = kmalloc(sizeof(*boot));
    struct inode* root = NULL;
    int error = sbi && boot ? 0 : -ENOMEM;

    if (error) {
        kfree(sbi);
        kfree(boot);
        return error;
    }

    sb->private_data = sbi;
    mutex_init(&sbi->lock);
    sbi->uid = current->cred.fsuid;
    sbi->gid = current->cred.fsgid;
    sbi->fmask = sbi->dmask = current->fs->umask;
    error = parse_options(sbi, options);

    if (!error && bdev_read(sb->bdev, 0, boot, sizeof(*boot)) != sizeof(*boot))
        error = -EIO;

    if (!error)
        error = read_layout(sb, boot);

    kfree(boot);

    if (error) {
        release(sb);
        return error;
    }

    sb->s_op = &exfat_sops;
    sb->magic = EXFAT_SUPER_MAGIC;
    sb->max_bytes = (u64)sbi->clusters << sbi->cluster_bits;
    sb->flags |= SB_FIXED_OWNER | SB_NO_HOLES;
    sb->time_gran = 10000000;
    error = exfat_make_root(sb, &root);

    if (!error)
        error = find_tables(sb, root);

    if (!error)
        error = exfat_count_free(sb);

    if (!error) {
        // Only now can names be read
        root->nlink = 2 + exfat_count_subdirs(root);
        sb->root = d_make_root(root);

        if (!sb->root)
            error = -ENOMEM;
    }

    if (error) {
        pr_err("exfat: %s: cannot read the root directory\n", sb->bdev->dev.name);

        if (root)
            iput(root);

        release(sb);
        return error;
    }

    if (sbi->was_dirty)
        pr_warn("exfat: %s: was not unmounted, run fsck.exfat\n", sb->bdev->dev.name);

    if (!(sb->flags & SB_RDONLY))
        set_dirty(sb, true);

    return 0;
}

static int exfat_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, fill_super, out);
}

static struct file_system_type exfat_type = { .name = "exfat", .mount = exfat_mount };

static int exfat_init(void) {
    return register_filesystem(&exfat_type);
}

fs_initcall(exfat_init);
