#include <nucleus/init.h>
#include <nucleus/time/timer.h>
#include "ext1.h"

void ext1_error(struct super_block* sb, cstr fmt, ...) {
    char text[160];
    va_list args;

    va_start(args, fmt);
    kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    pr_err("ext: %s: error: %s\n", sb->bdev->dev.name, text);

    // The lists have no copies, so nothing should make it worse
    if (!(sb->flags & SB_RDONLY)) {
        pr_crit("ext: %s: now read-only\n", sb->bdev->dev.name);
        sb->flags |= SB_RDONLY;
    }
}

static void ext1_statfs(struct super_block* sb, struct kstatfs* st) {
    struct ext1_super* es = EXT1_SB(sb)->es;

    st->bsize = EXT1_BLOCK_SIZE;
    st->blocks = es->blocks - es->first_data_block;
    st->bfree = st->bavail = es->free_blocks;
    st->files = es->inodes;
    st->ffree = es->free_inodes;
    st->fsid = sb->dev;
    st->namelen = VFS_NAME_MAX;
}

static void ext1_put_super(struct super_block* sb) {
    brelse(&EXT1_SB(sb)->super_buffer);
    kfree(EXT1_SB(sb));
}

static int check_options(cstr options) {
    if (!options || !*options) return 0;

    pr_err("ext: unknown mount option: %s\n", options);

    return -EINVAL;
}

static int ext1_remount(struct super_block* sb, u32 flags, cstr options) {
    (void)sb, (void)flags;

    return check_options(options);
}

static const struct super_operations ext1_sops = {
    .evict_inode = ext1_evict_inode,
    .put_super = ext1_put_super,
    .write_inode = ext1_write_inode,
    .map_blocks = ext1_map_blocks,
    .trim = ext1_trim,
    .remount = ext1_remount,
    .statfs = ext1_statfs,
};

static int check_super(struct super_block* sb, const struct ext1_super* es) {
    cstr name = sb->bdev->dev.name;

    if (es->magic != EXT1_SUPER_MAGIC) {
        if (!(sb->flags & SB_SILENT))
            pr_err("ext: %s: no ext file system found\n", name);

        return -EINVAL;
    }

    u64 table_end = EXT1_INODE_TABLE + ((u64)es->inodes + EXT1_INODES_PER_BLOCK - 1) / EXT1_INODES_PER_BLOCK;

    if (es->log_zone_size || !es->inodes || es->first_data_block < table_end || es->first_data_block >= es->blocks ||
        es->first_free_inode > es->inodes || es->first_free_block >= es->blocks ||
        (es->first_free_block && es->first_free_block < es->first_data_block)) {
        pr_err("ext: %s: the superblock is damaged\n", name);
        return -EINVAL;
    }

    if ((u64)es->blocks * EXT1_BLOCK_SIZE > bdev_nr_bytes(sb->bdev)) {
        pr_err("ext: %s: the file system is larger than the device\n", name);
        return -EINVAL;
    }

    return 0;
}

static int fill_super(struct super_block* sb, cstr options) {
    struct inode* root = NULL;
    int error = check_options(options);

    if (!error)
        error = sb_set_blocksize(sb, EXT1_BLOCK_SIZE);

    if (error) return error;

    struct ext1_sb* sbi = kzalloc(sizeof(*sbi));

    if (!sbi) return -ENOMEM;

    mutex_init(&sbi->lock);
    sb->private_data = sbi;
    error = sb_bread(sb, 1, &sbi->super_buffer);

    if (error) {
        kfree(sbi);
        return error;
    }

    sbi->es = (struct ext1_super*)sbi->super_buffer.data;
    error = check_super(sb, sbi->es);

    if (!error) {
        u32 max = sbi->es->max_size;

        sb->s_op = &ext1_sops;
        sb->magic = EXT1_SUPER_MAGIC;
        sb->max_bytes = max && max < INT32_MAX ? max : INT32_MAX;
        sb->time_gran = NSEC_PER_SEC;
        error = ext1_iget(sb, EXT1_ROOT_INO, &root);
    }

    if (!error && !S_ISDIR(root->mode)) {
        pr_err("ext: %s: the root directory is damaged\n", sb->bdev->dev.name);
        error = -EIO;
    }

    if (!error) {
        sb->root = d_make_root(root);

        if (!sb->root)
            error = -ENOMEM;
    }

    if (error) {
        if (root)
            iput(root);

        ext1_put_super(sb);
    }

    return error;
}

static int ext1_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, fill_super, out);
}

static struct file_system_type ext1_type = { .name = "ext", .mount = ext1_mount };

static int ext1_init(void) {
    return register_filesystem(&ext1_type);
}

fs_initcall(ext1_init);
