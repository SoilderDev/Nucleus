#include "ext1.h"

// The superblock has the first block of the list, which has the numbers of others and that
// of the next one like itself. It is given away only when it is empty.

int ext1_new_block(struct super_block* sb, u32* block) {
    struct ext1_sb* sbi = EXT1_SB(sb);
    struct ext1_super* es = sbi->es;
    struct buffer b;

    mutex_lock(&sbi->lock);

    if (!es->first_free_block) {
        mutex_unlock(&sbi->lock);
        return -ENOSPC;
    }

    int error = sb_bread(sb, es->first_free_block, &b);

    if (!error) {
        struct ext1_free_block* list = (struct ext1_free_block*)b.data;

        if (list->count > EXT1_FREE_BLOCKS || (list->next && list->next < es->first_data_block) ||
            list->next >= es->blocks) {
            error = -EIO;
        } else if (list->count) {
            *block = list->free[--list->count];
            mark_buffer_dirty(sb, &b);
        } else {
            *block = es->first_free_block;
            es->first_free_block = list->next;
        }

        brelse(&b);
    }

    if (!error && (*block < es->first_data_block || *block >= es->blocks))
        error = -EIO;

    if (error) {
        ext1_error(sb, "the list of free blocks is damaged");
    } else {
        // It may have been a part of the list, whose changes are of no interest any more
        sb_forget(sb, *block, 1);
        es->free_blocks--;
        mark_buffer_dirty(sb, &sbi->super_buffer);
    }

    mutex_unlock(&sbi->lock);

    return error;
}

void ext1_free_block(struct super_block* sb, u32 block) {
    struct ext1_sb* sbi = EXT1_SB(sb);
    struct ext1_super* es = sbi->es;
    struct buffer b;
    bool added = false;

    if (block < es->first_data_block || block >= es->blocks) {
        ext1_error(sb, "a file has the bad block %u", block);
        return;
    }

    sb_forget(sb, block, 1);
    mutex_lock(&sbi->lock);

    if (es->first_free_block && !sb_bread(sb, es->first_free_block, &b)) {
        struct ext1_free_block* list = (struct ext1_free_block*)b.data;

        if (list->count < EXT1_FREE_BLOCKS) {
            list->free[list->count++] = block;
            mark_buffer_dirty(sb, &b);
            added = true;
        }

        brelse(&b);
    }

    if (!added && !sb_getblk(sb, block, &b)) {
        ((struct ext1_free_block*)b.data)->next = es->first_free_block;
        mark_buffer_dirty(sb, &b);
        brelse(&b);
        es->first_free_block = block;
        added = true;
    }

    es->free_blocks += added;
    mark_buffer_dirty(sb, &sbi->super_buffer);
    mutex_unlock(&sbi->lock);
}

int ext1_raw_inode(struct super_block* sb, u32 ino, struct buffer* b, void** out) {
    if (!ino || ino > EXT1_SB(sb)->es->inodes) {
        ext1_error(sb, "bad inode number %u", ino);
        return -EIO;
    }

    int error = sb_bread(sb, EXT1_INODE_TABLE + (ino - 1) / EXT1_INODES_PER_BLOCK, b);

    if (!error)
        *out = b->data + (ino - 1) % EXT1_INODES_PER_BLOCK * sizeof(struct ext1_raw_inode);

    return error;
}

int ext1_new_number(struct super_block* sb, u32* ino) {
    struct ext1_sb* sbi = EXT1_SB(sb);
    struct ext1_super* es = sbi->es;
    struct ext1_free_inode* list;
    struct buffer b;

    mutex_lock(&sbi->lock);

    if (!es->first_free_inode) {
        mutex_unlock(&sbi->lock);
        return -ENOSPC;
    }

    int error = ext1_raw_inode(sb, es->first_free_inode, &b, (void**)&list);

    if (!error) {
        if (list->count > EXT1_FREE_INODES || list->next > es->inodes) {
            error = -EIO;
        } else if (list->count) {
            *ino = list->free[--list->count];
            mark_buffer_dirty(sb, &b);
        } else {
            *ino = es->first_free_inode;
            es->first_free_inode = list->next;
        }

        brelse(&b);
    }

    if (!error && (*ino <= EXT1_ROOT_INO || *ino > es->inodes))
        error = -EIO;

    if (error) {
        ext1_error(sb, "the list of free inodes is damaged");
    } else {
        es->free_inodes--;
        mark_buffer_dirty(sb, &sbi->super_buffer);
    }

    mutex_unlock(&sbi->lock);

    return error;
}

void ext1_free_number(struct super_block* sb, u32 ino) {
    struct ext1_sb* sbi = EXT1_SB(sb);
    struct ext1_super* es = sbi->es;
    struct ext1_free_inode* list;
    struct buffer b;
    bool added = false;

    mutex_lock(&sbi->lock);

    if (es->first_free_inode && !ext1_raw_inode(sb, es->first_free_inode, &b, (void**)&list)) {
        if (list->count < EXT1_FREE_INODES) {
            list->free[list->count++] = ino;
            mark_buffer_dirty(sb, &b);
            added = true;
        }

        brelse(&b);
    }

    if (!added && !ext1_raw_inode(sb, ino, &b, (void**)&list)) {
        memset(list, 0, sizeof(*list));
        list->next = es->first_free_inode;
        mark_buffer_dirty(sb, &b);
        brelse(&b);
        es->first_free_inode = ino;
        added = true;
    }

    es->free_inodes += added;
    mark_buffer_dirty(sb, &sbi->super_buffer);
    mutex_unlock(&sbi->lock);
}
