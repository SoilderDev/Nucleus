#include <nucleus/fs/seq_file.h>
#include <nucleus/init.h>
#include <nucleus/time/timer.h>
#include <nucleus/mem/vmalloc.h>
#include "ext4.h"

#define SUPER_OFFSET 1024
#define COMMIT_INTERVAL 5

struct options {
    u32 sb_block;                   // in units of 1 KiB
    u32 errors, resuid, resgid;
    u32 commit;
    bool group_ids, writeback_data, no_replay;
};

void ext4_error(struct super_block* sb, cstr function, cstr fmt, ...) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    char text[160];
    va_list args;

    va_start(args, fmt);
    kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    // The superblock itself follows with the next sync: there may be no handle here, and
    // it is too late to wait for one
    __atomic_or_fetch(&sbi->mount_state, EXT4_ERROR_FS, __ATOMIC_RELAXED);

    if (sbi->errors == EXT4_ERRORS_PANIC)
        pr_emerg("ext4: %s: %s: %s\n", sb->bdev->dev.name, function, text);

    pr_err("ext4: %s: error in %s: %s\n", sb->bdev->dev.name, function, text);

    if (sbi->errors == EXT4_ERRORS_RO && !(sb->flags & SB_RDONLY)) {
        pr_crit("ext4: %s: now read-only\n", sb->bdev->dev.name);
        sb->flags |= SB_RDONLY;
    }
}

struct ext4_group_desc* ext4_group(struct super_block* sb, u32 group, struct buffer** b) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct buffer* buffer = &sbi->group_buffers[group / sbi->descs_per_block];

    if (b)
        *b = buffer;

    return (struct ext4_group_desc*)(buffer->data + group % sbi->descs_per_block * sbi->desc_size);
}

void* ext4_alloc_nofail(usize size) {
    void* memory;

    while (!(memory = kzalloc(size)))
        timer_sleep_ms(10);

    return memory;
}

static bool is_wide(struct super_block* sb) {
    return EXT4_SB(sb)->desc_size >= sizeof(struct ext4_group_desc);
}

#define SPLIT_NUMBER(type, get, field)                                                  \
    type get(struct super_block* sb, const struct ext4_group_desc* desc) {              \
        return desc->field | (is_wide(sb) ? (u64)desc->field##_hi << 8 * sizeof(desc->field) : 0);  \
    }

#define SPLIT_COUNT(get, set, field)                                                    \
    SPLIT_NUMBER(u32, get, field)                                                       \
    void set(struct super_block* sb, struct ext4_group_desc* desc, u32 count) {         \
        desc->field = count;                                                            \
        if (is_wide(sb)) desc->field##_hi = count >> 16;                                \
    }

SPLIT_NUMBER(u64, ext4_block_bitmap, block_bitmap)
SPLIT_NUMBER(u64, ext4_inode_bitmap, inode_bitmap)
SPLIT_NUMBER(u64, ext4_inode_table, inode_table)
SPLIT_COUNT(ext4_free_blocks_count, ext4_set_free_blocks, free_blocks_count)
SPLIT_COUNT(ext4_free_inodes_count, ext4_set_free_inodes, free_inodes_count)
SPLIT_COUNT(ext4_used_dirs_count, ext4_set_used_dirs, used_dirs_count)
SPLIT_COUNT(ext4_itable_unused, ext4_set_itable_unused, itable_unused)

// Options ---------------------------------------------------------------------

static int parse_options(cstr text, struct options* o) {
    // What Linux knows, but what makes no difference here
    static const cstr ignored[] = {
        "nocheck", "check=none", "acl", "noacl", "user_xattr", "nouser_xattr", "nobh", "debug", "noreservation",
        "reservation", "noquota", "bsddf", "barrier", "barrier=1", "delalloc", "nodelalloc", "auto_da_alloc",
        "noauto_da_alloc", "discard", "nodiscard", "journal_checksum", "nojournal_checksum", "dioread_lock",
        "dioread_nolock", "init_itable", "noinit_itable", "lazytime", "nolazytime", "i_version", "block_validity",
        "noblock_validity", "data_err=ignore",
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
        else if (!strncmp(option, "commit=", 7))
            known = parse_u32(option + 7, 10, &o->commit) && o->commit <= 24 * 60 * 60;
        else if (!strcmp(option, "data=ordered") || !strcmp(option, "data=journal"))
            o->writeback_data = false;
        else if (!strcmp(option, "data=writeback"))
            o->writeback_data = true;
        else if (!strcmp(option, "noload") || !strcmp(option, "norecovery"))
            o->no_replay = true;
        else if (!strcmp(option, "errors=continue"))
            o->errors = EXT4_ERRORS_CONTINUE;
        else if (!strcmp(option, "errors=remount-ro"))
            o->errors = EXT4_ERRORS_RO;
        else if (!strcmp(option, "errors=panic"))
            o->errors = EXT4_ERRORS_PANIC;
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
            pr_err("ext4: unknown mount option or bad value: %s\n", option);
            error = -EINVAL;
        }
    }

    kfree(copy);

    return error;
}

static void ext4_show_options(struct seq_file* m, struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (sb->flags & SB_DIR_GROUP)
        seq_puts(m, ",grpid");

    if (sbi->resuid != sbi->es->def_resuid)
        seq_printf(m, ",resuid=%u", sbi->resuid);

    if (sbi->resgid != sbi->es->def_resgid)
        seq_printf(m, ",resgid=%u", sbi->resgid);

    if (sbi->errors != sbi->es->errors)
        seq_printf(m, ",errors=%s", sbi->errors == EXT4_ERRORS_PANIC ? "panic" :
                                    sbi->errors == EXT4_ERRORS_RO ? "remount-ro" : "continue");

    if (sbi->commit_interval != COMMIT_INTERVAL)
        seq_printf(m, ",commit=%u", sbi->commit_interval);

    if (ext4_has_compat(sb, COMPAT_HAS_JOURNAL))
        seq_printf(m, ",data=%s", sbi->writeback_data ? "writeback" : "ordered");
}

// Mounting ----------------------------------------------------------------------

static void ext4_statfs(struct super_block* sb, struct kstatfs* st) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;
    const u64* uuid = (const u64*)es->uuid;

    st->bsize = sb->blocksize;
    st->blocks = sbi->blocks_count - sbi->overhead;
    st->bfree = sbi->free_blocks;
    st->bavail = st->bfree > sbi->r_blocks ? st->bfree - sbi->r_blocks : 0;
    st->files = es->inodes_count;
    st->ffree = sbi->free_inodes;
    st->fsid = uuid[0] ^ uuid[1];
}

static void update_super(struct super_block* sb, bool mounting) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;

    ext4_start(sb, true);
    mutex_lock(&sbi->lock);
    es->free_blocks_count = sbi->free_blocks;
    es->free_inodes_count = sbi->free_inodes;
    es->wtime = ktime_get_real_ns() / NSEC_PER_SEC;
    es->state |= sbi->mount_state & EXT4_ERROR_FS;

    if (ext4_has(sb, INCOMPAT_64BIT))
        es->free_blocks_count_hi = sbi->free_blocks >> 32;

    if (mounting) {
        es->mtime = es->wtime;
        es->mnt_count++;
    }

    ext4_dirty_super(sb);
    mutex_unlock(&sbi->lock);
    ext4_stop(sb);
}

static void ext4_sync_fs(struct super_block* sb) {
    update_super(sb, false);
    ext4_commit(sb);
}

// Without a journal it is not marked as valid while it is mounted, so that a check follows
// a crash
static int make_writable(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    int error = ext4_journal_open(sb);

    if (error) return error;

    sbi->mount_state = sbi->es->state;

    if (!sbi->journal)
        sbi->es->state &= ~EXT4_VALID_FS;

    update_super(sb, true);

    return 0;
}

static void make_read_only(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (!sbi->journal)
        sbi->es->state |= sbi->mount_state & EXT4_VALID_FS;

    update_super(sb, false);
    ext4_journal_close(sb);
}

static void release(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    for (u32 i = 0; i < sbi->group_buffer_count; i++)
        brelse(&sbi->group_buffers[i]);

    for (u32 i = 0; sbi->pending && i < sbi->groups; i++)
        kfree(sbi->pending[i]);

    kvfree(sbi->pending);
    kfree(sbi->scratch);
    kvfree(sbi->zones);
    kfree(sbi->group_buffers);
    brelse(&sbi->super_buffer);
    kfree(sbi);
}

static void ext4_put_super(struct super_block* sb) {
    // After an error it is read-only, but the journal is still there
    if (!(sb->flags & SB_RDONLY) || EXT4_SB(sb)->journal)
        make_read_only(sb);

    release(sb);
}

static bool can_write(struct super_block* sb) {
    struct ext4_super* es = EXT4_SB(sb)->es;
    u32 unknown = es->rev_level ? es->feature_ro_compat & ~EXT4_RO_COMPAT : 0;

    if (unknown)
        pr_err("ext4: %s: can only be mounted read-only, as it has unknown features (%x)\n",
               sb->bdev->dev.name, unknown);

    return !unknown;
}

static void warn_about_state(struct super_block* sb) {
    struct ext4_super* es = EXT4_SB(sb)->es;
    cstr name = sb->bdev->dev.name;

    if (es->state & EXT4_ERROR_FS)
        pr_warn("ext4: %s: has errors, run e2fsck\n", name);
    else if (!(es->state & EXT4_VALID_FS) && !ext4_has_compat(sb, COMPAT_HAS_JOURNAL))
        pr_warn("ext4: %s: was not unmounted, run e2fsck\n", name);
}

static int ext4_remount(struct super_block* sb, u32 flags, cstr text) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    bool read_only = flags & MS_RDONLY, was_read_only = sb->flags & SB_RDONLY;
    struct options o = { .errors = sbi->errors, .resuid = sbi->resuid, .resgid = sbi->resgid,
                         .group_ids = sb->flags & SB_DIR_GROUP, .commit = sbi->commit_interval,
                         .writeback_data = sbi->writeback_data };
    int error = parse_options(text, &o);

    if (error) return error;
    if (!read_only && was_read_only && !can_write(sb)) return -EROFS;

    if (!read_only && was_read_only) {
        // It was not replayed, or something went wrong
        if (ext4_has(sb, INCOMPAT_RECOVER) || sbi->journal) return -EROFS;

        warn_about_state(sb);
        error = make_writable(sb);

        if (error) return error;

        ext4_orphan_cleanup(sb);
    }

    sbi->errors = o.errors;
    sbi->resuid = o.resuid;
    sbi->resgid = o.resgid;
    sbi->commit_interval = o.commit ? o.commit : COMMIT_INTERVAL;
    sbi->writeback_data = o.writeback_data;
    sb->flags = (sb->flags & ~SB_DIR_GROUP) | (o.group_ids ? SB_DIR_GROUP : 0);

    if (read_only && !was_read_only)
        make_read_only(sb);

    return 0;
}

// Blocks of files that were just deleted can be used after a commit
static bool ext4_reclaim_space(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (!sbi->journal || !__atomic_load_n(&sbi->pending_blocks, __ATOMIC_ACQUIRE)) return false;

    return !ext4_commit(sb);
}

static const struct super_operations ext4_sops = {
    .evict_inode = ext4_evict_inode,
    .put_super = ext4_put_super,
    .write_inode = ext4_write_inode,
    .map_blocks = ext4_map_blocks,
    .trim = ext4_trim,
    .reclaim_space = ext4_reclaim_space,
    .sync_fs = ext4_sync_fs,
    .remount = ext4_remount,
    .statfs = ext4_statfs,
    .show_options = ext4_show_options,
};

// The descriptors of all groups follow the superblock, or with META_BG are spread
// over the disk
static u64 descriptor_block(struct super_block* sb, u32 index, u64 super_block) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    if (!ext4_has(sb, INCOMPAT_META_BG) || index < sbi->es->first_meta_bg) return super_block + index + 1;

    u32 group = sbi->descs_per_block * index;

    return ext4_group_start(sb, group) + ext4_group_has_super(sb, group);
}

static int check_groups(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    sbi->free_blocks = sbi->free_inodes = sbi->dirs = 0;

    for (u32 i = 0; i < sbi->groups; i++) {
        struct ext4_group_desc* desc = ext4_group(sb, i, NULL);
        bool good = ext4_check_group(sb, i) && ext4_block_bitmap(sb, desc) && ext4_inode_bitmap(sb, desc) &&
                    ext4_inode_table(sb, desc);

        if (!good || ext4_block_bitmap(sb, desc) >= sbi->blocks_count ||
            ext4_inode_bitmap(sb, desc) >= sbi->blocks_count ||
            ext4_inode_table(sb, desc) > sbi->blocks_count - sbi->itable_blocks) {
            pr_err("ext4: %s: the descriptor of group %u is damaged\n", sb->bdev->dev.name, i);
            return -EINVAL;
        }

        sbi->free_blocks += ext4_free_blocks_count(sb, desc);
        sbi->free_inodes += ext4_free_inodes_count(sb, desc);
        sbi->dirs += ext4_used_dirs_count(sb, desc);
    }

    return 0;
}

// The largest file that three levels of tables can describe, and whose number of
// sectors fits into 32 bits
static u64 max_file_size(u32 bits) {
    u64 numbers = 1ULL << (bits - 2);
    u64 blocks = EXT4_NDIR_BLOCKS + numbers + numbers * numbers + numbers * numbers * numbers;
    u64 tables = 1 + 1 + numbers + 1 + numbers + numbers * numbers;
    u64 limit = (UINT32_MAX >> (bits - SECTOR_SHIFT)) - tables;

    return (blocks < limit ? blocks : limit) << bits;
}

// Whether the type has all features of the file system. `mount` tries them all.
static bool is_type(cstr type, const struct ext4_super* es) {
    u32 compat = es->rev_level ? es->feature_compat : 0;
    u32 incompat = es->rev_level ? es->feature_incompat : 0;
    u32 ro_compat = es->rev_level ? es->feature_ro_compat : 0;

    if (!strcmp(type, "ext4")) return true;
    if (ro_compat & EXT4_RO_COMPAT & ~EXT2_RO_COMPAT) return false;

    if (!strcmp(type, "ext3")) return (compat & COMPAT_HAS_JOURNAL) && !(incompat & ~EXT3_INCOMPAT);

    return !(incompat & ~EXT2_INCOMPAT);
}

static int check_super(struct super_block* sb, struct ext4_super* es) {
    cstr name = sb->bdev->dev.name, type = sb->type->name;

    if (es->magic != EXT4_SUPER_MAGIC) {
        if (!(sb->flags & SB_SILENT))
            pr_err("%s: %s: no such file system found\n", type, name);

        return -EINVAL;
    }

    if (!is_type(type, es)) {
        if (!(sb->flags & SB_SILENT))
            pr_info("%s: %s: has features of a newer version, or no journal\n", type, name);

        return -EINVAL;
    }

    if (es->rev_level && (es->feature_incompat & ~EXT4_INCOMPAT)) {
        pr_err("%s: %s: has unknown features (%x)\n", type, name, es->feature_incompat & ~EXT4_INCOMPAT);
        return -EINVAL;
    }

    if (!ext4_check_super(es)) {
        pr_err("%s: %s: the checksum of the superblock is wrong\n", type, name);
        return -EINVAL;
    }

    if (es->log_block_size > 2) {
        pr_err("%s: %s: blocks that are larger than a page are not supported\n", type, name);
        return -EINVAL;
    }

    u32 size = 1024 << es->log_block_size;
    u32 inode_size = es->rev_level ? es->inode_size : OLD_INODE_SIZE;
    bool is_64bit = es->rev_level && (es->feature_incompat & INCOMPAT_64BIT);
    u64 blocks = es->blocks_count | (is_64bit ? (u64)es->blocks_count_hi << 32 : 0);

    if (es->log_frag_size != es->log_block_size || es->first_data_block != (size == 1024) ||
        inode_size < OLD_INODE_SIZE || inode_size > size || (inode_size & (inode_size - 1)) ||
        !es->blocks_per_group || es->blocks_per_group > size * 8 || es->blocks_per_group % 8 ||
        !es->inodes_per_group || es->inodes_per_group > size * 8 || es->inodes_per_group % (size / inode_size) ||
        es->inodes_per_group % 8 || blocks <= es->first_data_block + 1 || blocks >> 48 ||
        (is_64bit && (es->desc_size < sizeof(struct ext4_group_desc) || es->desc_size > size ||
                      (es->desc_size & (es->desc_size - 1))))) {
        pr_err("%s: %s: the superblock is damaged\n", type, name);
        return -EINVAL;
    }

    if (blocks > bdev_nr_bytes(sb->bdev) / size) {
        pr_err("%s: %s: the file system is larger than the device\n", type, name);
        return -EINVAL;
    }

    return 0;
}

static void read_numbers(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    struct ext4_super* es = sbi->es;
    bool is_64bit = ext4_has(sb, INCOMPAT_64BIT);

    sbi->inode_size = es->rev_level ? es->inode_size : OLD_INODE_SIZE;
    sbi->first_ino = es->rev_level ? es->first_ino : 11;
    sbi->desc_size = is_64bit ? es->desc_size : DESC_SIZE;
    sbi->descs_per_block = sb->blocksize / sbi->desc_size;
    sbi->itable_blocks = es->inodes_per_group * sbi->inode_size / sb->blocksize;
    sbi->blocks_count = es->blocks_count | (is_64bit ? (u64)es->blocks_count_hi << 32 : 0);
    // Without extents, looking for a block that is too far fails later
    sb->max_bytes = ext4_has(sb, INCOMPAT_EXTENTS) ? (u64)UINT32_MAX << sb->blkbits : max_file_size(sb->blkbits);
    sbi->r_blocks = es->r_blocks_count | (is_64bit ? (u64)es->r_blocks_count_hi << 32 : 0);
    sbi->groups = (sbi->blocks_count - es->first_data_block - 1) / es->blocks_per_group + 1;
}

static int read_groups(struct super_block* sb, u64 super_block) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 buffers = (sbi->groups + sbi->descs_per_block - 1) / sbi->descs_per_block;

    if ((u64)sbi->groups * sbi->es->inodes_per_group != sbi->es->inodes_count) return -EINVAL;

    sbi->group_buffers = kcalloc(buffers, sizeof(struct buffer));
    sbi->pending = kvzalloc(sbi->groups * sizeof(u8*));
    sbi->scratch = kmalloc(sb->blocksize);

    if (!sbi->group_buffers || !sbi->pending || !sbi->scratch) return -ENOMEM;

    for (; sbi->group_buffer_count < buffers; sbi->group_buffer_count++) {
        u32 i = sbi->group_buffer_count;
        int error = sb_bread(sb, descriptor_block(sb, i, super_block), &sbi->group_buffers[i]);

        if (error) return error;
    }

    return 0;
}

static int make_root(struct super_block* sb) {
    struct inode* root;
    int error = ext4_iget(sb, EXT4_ROOT_INO, false, false, &root);

    if (error) return error;

    if (!S_ISDIR(root->mode)) {
        iput(root);
        return -EINVAL;
    }

    sb->root = d_make_root(root);

    if (!sb->root)
        iput(root);

    return sb->root ? 0 : -ENOMEM;
}

static int ext4_fill_super(struct super_block* sb, cstr text) {
    struct options o = { .sb_block = 1, .resuid = UINT32_MAX, .resgid = UINT32_MAX };
    int error = parse_options(text, &o);
    struct ext4_super* es = kmalloc(sizeof(*es));
    u64 position = (u64)o.sb_block * SUPER_OFFSET;

    if (!error && !es)
        error = -ENOMEM;

    // Read it once to learn the size of blocks
    if (!error && bdev_read(sb->bdev, position, es, sizeof(*es)) != sizeof(*es))
        error = -EIO;

    if (!error)
        error = check_super(sb, es);

    u32 size = error ? 0 : 1024 << es->log_block_size;

    if (!error)
        error = sb_set_blocksize(sb, size);

    kfree(es);

    if (error) return error;

    struct ext4_sb* sbi = kzalloc(sizeof(*sbi));
    if (!sbi) return -ENOMEM;

    sb->private_data = sbi;
    sb->s_op = &ext4_sops;
    mutex_init(&sbi->lock);
    mutex_init(&sbi->orphan_lock);
    INIT_LIST_HEAD(&sbi->orphans);
    error = sb_bread(sb, position / size, &sbi->super_buffer);

    if (error) {
        kfree(sbi);
        return error;
    }

    es = sbi->es = (struct ext4_super*)(sbi->super_buffer.data + position % size);
    sbi->errors = o.errors ? o.errors : es->errors >= EXT4_ERRORS_CONTINUE && es->errors <= EXT4_ERRORS_PANIC ?
                  es->errors : EXT4_ERRORS_CONTINUE;
    sbi->resuid = o.resuid == UINT32_MAX ? es->def_resuid : o.resuid;
    sbi->resgid = o.resgid == UINT32_MAX ? es->def_resgid : o.resgid;
    sbi->commit_interval = o.commit ? o.commit : COMMIT_INTERVAL;
    sbi->writeback_data = o.writeback_data;
    read_numbers(sb);
    ext4_init_seed(sb);
    error = read_groups(sb, position / size);

    if (!error && !(sb->flags & SB_RDONLY) && !can_write(sb))
        error = -EROFS;

    // This can change all of the above, but only what programs that work on file systems do
    // could change its size
    if (!error && ext4_has(sb, INCOMPAT_RECOVER)) {
        if (!o.no_replay)
            error = ext4_journal_recover(sb);
        else if (!(sb->flags & SB_RDONLY))
            error = -EROFS;

        if (!error)
            error = check_super(sb, es);

        read_numbers(sb);
    }

    if (!error)
        error = check_groups(sb);

    if (!error)
        error = ext4_find_zones(sb);

    if (error) {
        release(sb);
        return error;
    }

    sb->magic = EXT4_SUPER_MAGIC;
    sb->time_gran = sbi->inode_size >= sizeof(struct ext4_raw_inode) ? 1 : NSEC_PER_SEC;

    if (o.group_ids)
        sb->flags |= SB_DIR_GROUP;

    if (!(sb->flags & SB_RDONLY)) {
        warn_about_state(sb);
        error = make_writable(sb);

        if (!error)
            ext4_orphan_cleanup(sb);
    }

    if (!error) {
        error = make_root(sb);

        if (error)
            pr_err("ext4: %s: the root directory is damaged\n", sb->bdev->dev.name);

        if (error && !(sb->flags & SB_RDONLY))
            make_read_only(sb);
    }

    if (error)
        release(sb);

    return error;
}

static int ext4_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, ext4_fill_super, out);
}

// `mount` tries them in this order
static struct file_system_type types[] = {
#ifdef CONFIG_EXT3_FS
    { .name = "ext3", .mount = ext4_mount },
#endif
#ifdef CONFIG_EXT2_FS
    { .name = "ext2", .mount = ext4_mount },
#endif
#ifdef CONFIG_EXT4_FS
    { .name = "ext4", .mount = ext4_mount },
#endif
};

static int ext4_init(void) {
    int error = 0;

    for (usize i = 0; i < sizeof(types) / sizeof(types[0]) && !error; i++)
        error = register_filesystem(&types[i]);

    return error;
}

fs_initcall(ext4_init);
