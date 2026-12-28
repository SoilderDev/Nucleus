#include "ext4.h"

// Files that were deleted while they are open still have their blocks. The superblock and
// their inodes form a list, so that the space is not lost after a crash. Newer systems also
// have a file with their numbers, which this driver only reads.

#define ORPHAN_TAIL_MAGIC 0x0B10CA04

static struct ext4_inode* first_orphan(struct ext4_sb* sbi) {
    return list_empty(&sbi->orphans) ? NULL : list_entry(sbi->orphans.next, struct ext4_inode, orphan);
}

static void set_first(struct super_block* sb, u32 ino) {
    struct ext4_sb* sbi = EXT4_SB(sb);

    mutex_lock(&sbi->lock);
    sbi->es->last_orphan = ino;
    ext4_dirty_super(sb);
    mutex_unlock(&sbi->lock);
}

// Without a journal, e2fsck has to look at everything after a crash anyway
void ext4_orphan_add(struct inode* inode) {
    struct ext4_sb* sbi = EXT4_SB(inode->sb);
    struct ext4_inode* ei = EXT4_I(inode);

    if (!sbi->journal) return;

    mutex_lock(&sbi->orphan_lock);

    if (list_empty(&ei->orphan)) {
        struct ext4_inode* next = first_orphan(sbi);

        // The field for the time when it was deleted holds the next one
        ext4_set_dtime(inode, next ? next->inode->ino : 0);
        list_add(&ei->orphan, &sbi->orphans);
        set_first(inode->sb, inode->ino);
    }

    mutex_unlock(&sbi->orphan_lock);
}

void ext4_orphan_remove(struct inode* inode) {
    struct ext4_sb* sbi = EXT4_SB(inode->sb);
    struct ext4_inode* ei = EXT4_I(inode);

    mutex_lock(&sbi->orphan_lock);

    if (!list_empty(&ei->orphan)) {
        struct list_head* before = ei->orphan.prev;
        struct list_head* after = ei->orphan.next;
        u32 next = after == &sbi->orphans ? 0 : list_entry(after, struct ext4_inode, orphan)->inode->ino;

        if (before == &sbi->orphans)
            set_first(inode->sb, next);
        else
            ext4_set_dtime(list_entry(before, struct ext4_inode, orphan)->inode, next);

        list_del(&ei->orphan);
        INIT_LIST_HEAD(&ei->orphan);
    }

    mutex_unlock(&sbi->orphan_lock);
}

// Deletes it if it has no name, or cuts it off where a truncate() was interrupted. Inside of
// a handle, in which the caller also takes it off the list.
static void clean_up(struct inode* inode) {
    if (inode->nlink)
        ext4_trim(inode);

    iput(inode);
}

static u32 clean_up_list(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 ino, count = 0;

    while ((ino = sbi->es->last_orphan) && count < sbi->es->inodes_count) {
        struct inode* inode = NULL;

        ext4_start(sb, true);

        if (ext4_iget(sb, ino, false, true, &inode)) {
            set_first(sb, 0);
        } else {
            set_first(sb, EXT4_I(inode)->dtime);
            clean_up(inode);
            count++;
        }

        ext4_stop(sb);
    }

    return count;
}

static u32 clean_up_file(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 per_block = (sb->blocksize - 8) / 4, count = 0;
    struct inode* file;

    if (ext4_iget(sb, sbi->es->orphan_file_inum, true, false, &file)) return 0;

    for (u64 block = 0; block < file->size >> sb->blkbits; block++) {
        struct buffer b;

        if (ext4_bread(file, block, false, &b)) break;

        u32* numbers = (u32*)b.data;

        for (u32 i = 0; numbers[per_block] == ORPHAN_TAIL_MAGIC && i < per_block; i++) {
            struct inode* inode;

            if (!numbers[i]) continue;

            ext4_start(sb, true);

            if (!ext4_iget(sb, numbers[i], false, true, &inode)) {
                clean_up(inode);
                count++;
            }

            numbers[i] = 0;

            if (ext4_has_csum(sb))
                numbers[per_block + 1] = crc32c(crc32c(EXT4_I(file)->csum_seed, &b.block, 8), numbers, per_block * 4);

            ext4_dirty(sb, &b);
            ext4_stop(sb);
        }

        brelse(&b);
    }

    iput(file);
    ext4_start(sb, true);
    mutex_lock(&sbi->lock);
    sbi->es->feature_ro_compat &= ~RO_COMPAT_ORPHAN_PRESENT;
    ext4_dirty_super(sb);
    mutex_unlock(&sbi->lock);
    ext4_stop(sb);

    return count;
}

void ext4_orphan_cleanup(struct super_block* sb) {
    struct ext4_sb* sbi = EXT4_SB(sb);
    u32 count = 0;

    if (sbi->es->rev_level && sbi->es->last_orphan)
        count += clean_up_list(sb);

    if (ext4_has_compat(sb, COMPAT_ORPHAN_FILE) && ext4_has_ro(sb, RO_COMPAT_ORPHAN_PRESENT))
        count += clean_up_file(sb);

    if (count)
        pr_notice("ext4: %s: cleaned up %u files that were in use before the crash\n", sb->bdev->dev.name, count);
}
