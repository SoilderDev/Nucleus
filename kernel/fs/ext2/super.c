#include <nucleus/fs/seq_file.h>
#include <nucleus/init.h>
#include <nucleus/time/timer.h>
#include "ext2.h"

#define SUPER_OFFSET 1024

struct options {
    u32 sb_block;                   // in units of 1 KiB
    u32 errors, resuid, resgid;
    bool group_ids;
};

void ext2_error(struct super_block* sb, cstr function, cstr fmt, ...) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    char text[160];
    va_list args;

    va_start(args, fmt);
    kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    if (!(sb->flags & SB_RDONLY)) {
        sbi->mount_state |= EXT2_ERROR_FS;
        sbi->es->state |= EXT2_ERROR_FS;
        mark_buffer_dirty(sb, &sbi->super_buffer);
    }

    if (sbi->errors == EXT2_ERRORS_PANIC)
        pr_emerg("ext2: %s: %s: %s\n", sb->bdev->dev.name, function, text);

    pr_err("ext2: %s: error in %s: %s\n", sb->bdev->dev.name, function, text);

    if (sbi->errors == EXT2_ERRORS_RO && !(sb->flags & SB_RDONLY)) {
        pr_err("ext2: %s: now read-only\n", sb->bdev->dev.name);
        sb->flags |= SB_RDONLY;
    }
}

struct ext2_group_desc* ext2_group(struct super_block* sb, u32 group, struct buffer** b) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct buffer* buffer = &sbi->group_buffers[group / sbi->descs_per_block];

    if (b)
        *b = buffer;

    return (struct ext2_group_desc*)buffer->data + group % sbi->descs_per_block;
}

// Options ---------------------------------------------------------------------

static int parse_options(cstr text, struct options* o) {
    // What Linux knows, but what makes no difference here
    static const cstr ignored[] = {
        "nocheck", "check=none", "acl", "noacl", "user_xattr", "nouser_xattr", "nobh", "debug", "noreservation",
        "reservation", "noquota", "bsddf",
    };
    char* copy = text ? kstrdup(text) : NULL;
    char* save = NULL;
    int error = 0;

    if (!copy) return text ? -ENOMEM : 0;

    for (char* option = strtok_r(copy, ",", &save); option && !error; option = strtok_r(NULL, ",", &save)) {
        bool known = true;

        if (!strncmp(option, "sb=", 3))
            known = parse_u32(option + 3, 10, &o->sb_block);
        else if (!strncmp(option, "resuid=", 7))
            known = parse_u32(option + 7, 10, &o->resuid);
        else if (!strncmp(option, "resgid=", 7))
            known = parse_u32(option + 7, 10, &o->resgid);
        else if (!strcmp(option, "errors=continue"))
            o->errors = EXT2_ERRORS_CONTINUE;
        else if (!strcmp(option, "errors=remount-ro"))
            o->errors = EXT2_ERRORS_RO;
        else if (!strcmp(option, "errors=panic"))
            o->errors = EXT2_ERRORS_PANIC;
        else if (!strcmp(option, "grpid") || !strcmp(option, "bsdgroups"))
            o->group_ids = true;
        else if (!strcmp(option, "nogrpid") || !strcmp(option, "sysvgroups"))
            o->group_ids = false;
        else {
            known = false;

            for (usize i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
                if (!strcmp(option, ignored[i]))
                    known = true;
            }
        }

        if (!known) {
            pr_err("ext2: unknown mount option or bad value: %s\n", option);
            error = -EINVAL;
        }
    }

    kfree(copy);

    return error;
}

static void ext2_show_options(struct seq_file* m, struct super_block* sb) {
    struct ext2_sb* sbi = EXT2_SB(sb);

    if (sb->flags & SB_DIR_GROUP)
        seq_puts(m, ",grpid");

    if (sbi->resuid != sbi->es->def_resuid)
        seq_printf(m, ",resuid=%u", sbi->resuid);

    if (sbi->resgid != sbi->es->def_resgid)
        seq_printf(m, ",resgid=%u", sbi->resgid);

    if (sbi->errors != sbi->es->errors)
        seq_printf(m, ",errors=%s", sbi->errors == EXT2_ERRORS_PANIC ? "panic" :
                                    sbi->errors == EXT2_ERRORS_RO ? "remount-ro" : "continue");
}

// Mounting ----------------------------------------------------------------------

static void ext2_statfs(struct super_block* sb, struct kstatfs* st) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;
    const u64* uuid = (const u64*)es->uuid;

    st->bsize = sb->blocksize;
    st->blocks = es->blocks_count - sbi->overhead;
    st->bfree = sbi->free_blocks;
    st->bavail = st->bfree > es->r_blocks_count ? st->bfree - es->r_blocks_count : 0;
    st->files = es->inodes_count;
    st->ffree = sbi->free_inodes;
    st->fsid = uuid[0] ^ uuid[1];
}

static void ext2_sync_fs(struct super_block* sb) {
    struct ext2_sb* sbi = EXT2_SB(sb);

    mutex_lock(&sbi->lock);
    sbi->es->free_blocks_count = sbi->free_blocks;
    sbi->es->free_inodes_count = sbi->free_inodes;
    sbi->es->wtime = ktime_get_real_ns() / NSEC_PER_SEC;
    mutex_unlock(&sbi->lock);
    mark_buffer_dirty(sb, &sbi->super_buffer);
}

// Not marked as valid while it is mounted, so that a check follows a crash
static void set_state(struct super_block* sb, bool in_use) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;

    if (in_use) {
        sbi->mount_state = es->state;
        es->state &= ~EXT2_VALID_FS;
        es->mtime = ktime_get_real_ns() / NSEC_PER_SEC;
        es->mnt_count++;
    } else {
        es->state = sbi->mount_state;
    }

    ext2_sync_fs(sb);
}

static void release(struct super_block* sb) {
    struct ext2_sb* sbi = EXT2_SB(sb);

    for (u32 i = 0; i < sbi->group_buffer_count; i++)
        brelse(&sbi->group_buffers[i]);

    kfree(sbi->group_buffers);
    brelse(&sbi->super_buffer);
    kfree(sbi);
}

static void ext2_put_super(struct super_block* sb) {
    if (!(sb->flags & SB_RDONLY))
        set_state(sb, false);

    release(sb);
}

static bool can_write(struct super_block* sb) {
    struct ext2_super* es = EXT2_SB(sb)->es;
    u32 unknown = es->rev_level ? es->feature_ro_compat & ~EXT2_RO_COMPAT_SUPPORTED : 0;

    if (unknown)
        pr_err("ext2: %s: can only be mounted read-only, as it has unknown features (%x)\n", sb->bdev->dev.name, unknown);

    return !unknown;
}

static void warn_about_state(struct super_block* sb) {
    struct ext2_super* es = EXT2_SB(sb)->es;
    cstr name = sb->bdev->dev.name;

    if (es->state & EXT2_ERROR_FS)
        pr_warn("ext2: %s: has errors, run e2fsck\n", name);
    else if (!(es->state & EXT2_VALID_FS))
        pr_warn("ext2: %s: was not unmounted, run e2fsck\n", name);
}

static int ext2_remount(struct super_block* sb, u32 flags, cstr text) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    bool read_only = flags & MS_RDONLY, was_read_only = sb->flags & SB_RDONLY;
    struct options o = { .errors = sbi->errors, .resuid = sbi->resuid, .resgid = sbi->resgid,
                         .group_ids = sb->flags & SB_DIR_GROUP };
    int error = parse_options(text, &o);

    if (error) return error;
    if (!read_only && was_read_only && !can_write(sb)) return -EROFS;

    sbi->errors = o.errors;
    sbi->resuid = o.resuid;
    sbi->resgid = o.resgid;
    sb->flags = (sb->flags & ~SB_DIR_GROUP) | (o.group_ids ? SB_DIR_GROUP : 0);

    if (read_only && !was_read_only) {
        set_state(sb, false);
    } else if (!read_only && was_read_only) {
        warn_about_state(sb);
        set_state(sb, true);
    }

    return 0;
}

static const struct super_operations ext2_sops = {
    .evict_inode = ext2_evict_inode,
    .put_super = ext2_put_super,
    .write_inode = ext2_write_inode,
    .map_blocks = ext2_map_blocks,
    .trim = ext2_trim,
    .sync_fs = ext2_sync_fs,
    .remount = ext2_remount,
    .statfs = ext2_statfs,
    .show_options = ext2_show_options,
};

// The descriptors of all groups follow the superblock, or with META_BG are spread
// over the disk
static u32 descriptor_block(struct super_block* sb, u32 index, u32 super_block) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;

    if (!ext2_has(sb, EXT2_FEATURE_INCOMPAT_META_BG) || index < es->first_meta_bg) return super_block + index + 1;

    u32 group = sbi->descs_per_block * index;

    return es->first_data_block + group * es->blocks_per_group + ext2_group_has_super(sb, group);
}

static bool groups_are_valid(struct super_block* sb) {
    struct ext2_sb* sbi = EXT2_SB(sb);
    struct ext2_super* es = sbi->es;
    u32 table = es->inodes_per_group * sbi->inode_size / sb->blocksize;

    for (u32 i = 0; i < sbi->groups; i++) {
        struct ext2_group_desc* desc = ext2_group(sb, i, NULL);
        u32 first = es->first_data_block + i * es->blocks_per_group;
        u32 last = i + 1 < sbi->groups ? first + es->blocks_per_group - 1 : es->blocks_count - 1;

        if (desc->block_bitmap < first || desc->block_bitmap > last || desc->inode_bitmap < first ||
            desc->inode_bitmap > last || desc->inode_table < first || desc->inode_table + table - 1 > last) {
            pr_err("ext2: %s: the descriptor of group %u is damaged\n", sb->bdev->dev.name, i);
            return false;
        }

        sbi->free_blocks += desc->free_blocks_count;
        sbi->free_inodes += desc->free_inodes_count;
        sbi->dirs += desc->used_dirs_count;
        sbi->overhead += 2 + table;

        if (ext2_group_has_super(sb, i))
            sbi->overhead += 1 + sbi->group_buffer_count;
    }

    return true;
}

// The largest file that three levels of tables can describe, and whose number of
// sectors fits into 32 bits
static u64 max_file_size(u32 bits) {
    u64 numbers = 1ULL << (bits - 2);
    u64 blocks = EXT2_NDIR_BLOCKS + numbers + numbers * numbers + numbers * numbers * numbers;
    u64 tables = 1 + 1 + numbers + 1 + numbers + numbers * numbers;
    u64 limit = (UINT32_MAX >> (bits - SECTOR_SHIFT)) - tables;

    return (blocks < limit ? blocks : limit) << bits;
}

static int check_super(struct super_block* sb, struct ext2_super* es) {
    cstr name = sb->bdev->dev.name;

    if (es->magic != EXT2_SUPER_MAGIC) {
        pr_err("ext2: %s: no ext2 file system found\n", name);
        return -EINVAL;
    }

    if (es->rev_level && (es->feature_incompat & ~EXT2_INCOMPAT_SUPPORTED)) {
        pr_err("ext2: %s: has unknown features (%x). Is it ext4, or ext3 that was not unmounted?\n", name,
               es->feature_incompat & ~EXT2_INCOMPAT_SUPPORTED);
        return -EINVAL;
    }

    if (es->log_block_size > 2) {
        pr_err("ext2: %s: blocks that are larger than a page are not supported\n", name);
        return -EINVAL;
    }

    u32 size = 1024 << es->log_block_size;
    u32 inode_size = es->rev_level ? es->inode_size : 128;

    if (es->log_frag_size != es->log_block_size || es->first_data_block != (size == 1024) ||
        inode_size < 128 || inode_size > size || (inode_size & (inode_size - 1)) ||
        !es->blocks_per_group || es->blocks_per_group > size * 8 || es->blocks_per_group % 8 ||
        !es->inodes_per_group || es->inodes_per_group > size * 8 || es->inodes_per_group % (size / inode_size) ||
        es->blocks_count <= es->first_data_block + 1) {
        pr_err("ext2: %s: the superblock is damaged\n", name);
        return -EINVAL;
    }

    if ((u64)es->blocks_count * size > bdev_nr_bytes(sb->bdev)) {
        pr_err("ext2: %s: the file system is larger than the device\n", name);
        return -EINVAL;
    }

    return 0;
}

static int ext2_fill_super(struct super_block* sb, cstr text) {
    struct options o = { .sb_block = 1, .resuid = UINT32_MAX, .resgid = UINT32_MAX };
    int error = parse_options(text, &o);
    u8* sector = kmalloc(sizeof(struct ext2_super));
    struct ext2_super* es = (struct ext2_super*)sector;
    u64 position = (u64)o.sb_block * SUPER_OFFSET;

    if (!error && !sector)
        error = -ENOMEM;

    // Read it once to learn the size of blocks
    if (!error && bdev_read(sb->bdev, position, sector, sizeof(*es)) != sizeof(*es))
        error = -EIO;

    if (!error)
        error = check_super(sb, es);

    u32 size = error ? 0 : 1024 << es->log_block_size;

    if (!error)
        error = sb_set_blocksize(sb, size);

    kfree(sector);

    if (error) return error;

    struct ext2_sb* sbi = kzalloc(sizeof(*sbi));
    if (!sbi) return -ENOMEM;

    sb->private_data = sbi;
    mutex_init(&sbi->lock);
    error = sb_bread(sb, position / size, &sbi->super_buffer);

    if (error) {
        kfree(sbi);
        return error;
    }

    es = sbi->es = (struct ext2_super*)(sbi->super_buffer.data + position % size);
    sbi->inode_size = es->rev_level ? es->inode_size : 128;
    sbi->first_ino = es->rev_level ? es->first_ino : 11;
    sbi->errors = o.errors ? o.errors : es->errors >= EXT2_ERRORS_CONTINUE && es->errors <= EXT2_ERRORS_PANIC ?
                  es->errors : EXT2_ERRORS_CONTINUE;
    sbi->resuid = o.resuid == UINT32_MAX ? es->def_resuid : o.resuid;
    sbi->resgid = o.resgid == UINT32_MAX ? es->def_resgid : o.resgid;
    sbi->descs_per_block = size / sizeof(struct ext2_group_desc);
    sbi->groups = (es->blocks_count - es->first_data_block - 1) / es->blocks_per_group + 1;
    sbi->overhead = es->first_data_block;

    u32 buffers = (sbi->groups + sbi->descs_per_block - 1) / sbi->descs_per_block;

    sbi->group_buffers = kcalloc(buffers, sizeof(struct buffer));

    if (!sbi->group_buffers)
        error = -ENOMEM;

    for (; !error && sbi->group_buffer_count < buffers; sbi->group_buffer_count++) {
        error = sb_bread(sb, descriptor_block(sb, sbi->group_buffer_count, position / size),
                         &sbi->group_buffers[sbi->group_buffer_count]);

        if (error) break;
    }

    if (!error && ((u64)sbi->groups * es->inodes_per_group != es->inodes_count || !groups_are_valid(sb)))
        error = -EINVAL;

    if (!error && !(sb->flags & SB_RDONLY) && !can_write(sb))
        error = -EROFS;

    if (error) {
        release(sb);
        return error;
    }

    sb->s_op = &ext2_sops;
    sb->magic = EXT2_SUPER_MAGIC;
    sb->max_bytes = max_file_size(sb->blkbits);
    sb->time_gran = NSEC_PER_SEC;

    if (o.group_ids)
        sb->flags |= SB_DIR_GROUP;

    struct inode* root;

    error = ext2_iget(sb, EXT2_ROOT_INO, &root);

    if (!error && !S_ISDIR(root->mode)) {
        iput(root);
        error = -EINVAL;
    }

    if (!error) {
        sb->root = d_make_root(root);

        if (!sb->root) {
            iput(root);
            error = -ENOMEM;
        }
    }

    if (error) {
        pr_err("ext2: %s: the root directory is damaged\n", sb->bdev->dev.name);
        release(sb);
        return error;
    }

    if (!(sb->flags & SB_RDONLY)) {
        warn_about_state(sb);
        set_state(sb, true);
    }

    return 0;
}

static int ext2_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, ext2_fill_super, out);
}

static struct file_system_type ext2_type = { .name = "ext2", .mount = ext2_mount };

static int ext2_init(void) {
    return register_filesystem(&ext2_type);
}

fs_initcall(ext2_init);
