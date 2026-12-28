#include <nucleus/fs/dostime.h>
#include <nucleus/time/timer.h>
#include <nucleus/uaccess.h>
#include "exfat.h"

#define DETACHED (1ULL << 63)       // keys of inodes without an entry
#define ZONE_UTC 0x80               // the zone is known, and it is UTC

static const struct inode_operations exfat_dir_iops, exfat_file_iops;
static const struct file_operations exfat_file_fops;

// Times and attributes ------------------------------------------------------------

static i64 time_from_disk(struct exfat_sb* sbi, u16 time, u16 date, u8 cs, u8 zone) {
    i64 ns = dos_time_to_ns(time, date) + (cs < 200 ? cs : 199) * 10000000LL;

    if (!(zone & 0x80)) return ns - sbi->time_offset;

    // 7 bits with a sign, in quarters of an hour
    int quarters = (zone & 0x7F) - (zone & 0x40 ? 128 : 0);

    return ns - quarters * 15 * 60 * (i64)NSEC_PER_SEC;
}

static bool can_hold_ro(struct inode* inode) {
    return !S_ISDIR(inode->mode) && (~EXFAT_SB(inode->sb)->fmask & 0222);
}

static mode_t make_mode(struct exfat_sb* sbi, u16 attrs, mode_t mode) {
    if (attrs & ATTR_DIR) return S_IFDIR | (mode & ~sbi->dmask);
    if (attrs & ATTR_RO) mode &= ~0222;

    return S_IFREG | (mode & ~sbi->fmask);
}

static u16 make_attrs(struct inode* inode) {
    u16 attrs = EXFAT_I(inode)->attrs;

    if (S_ISDIR(inode->mode))
        attrs |= ATTR_DIR;

    if (can_hold_ro(inode) && !(inode->mode & 0222))
        attrs |= ATTR_RO;

    return attrs;
}

static void save_attrs(struct inode* inode, u16 attrs) {
    EXFAT_I(inode)->attrs = attrs & (ATTR_HIDDEN | ATTR_SYS | ATTR_ARCH | (can_hold_ro(inode) ? 0 : ATTR_RO));
}

static int exfat_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    struct exfat_sb* sbi = EXFAT_SB(inode->sb);
    mode_t mask = S_ISDIR(inode->mode) ? sbi->dmask : sbi->fmask;
    mode_t wanted = mode & 0777 & ~mask, writable = 0222 & ~mask;

    if (uid != sbi->uid || gid != sbi->gid || (mode & 07000)) return -EPERM;

    // As on Linux, a mode that cannot be stored is ignored
    if ((wanted & 0555) != (inode->mode & 0555)) return 1;
    if ((wanted & 0222) != writable && ((wanted & 0222) || !can_hold_ro(inode))) return 1;

    inode->mode = (inode->mode & S_IFMT) | wanted;
    inode->ctime = ktime_get_real_ns();
    mark_inode_dirty(inode);

    return 1;
}

// Contents --------------------------------------------------------------------

static void count_blocks(struct inode* inode) {
    u32 clusters = 0;

    // What is known is all that is of interest here
    if (EXFAT_I(inode)->chain.run_count) {
        struct exfat_run* last = &EXFAT_I(inode)->chain.runs[EXFAT_I(inode)->chain.run_count - 1];

        clusters = last->index + last->count;
    }

    inode->blocks = (u64)clusters * EXFAT_SB(inode->sb)->cluster_size / SECTOR_SIZE;
}

static void set_valid(struct inode* inode, u64 valid) {
    EXFAT_I(inode)->valid = valid;

    if (inode->mapping)
        __atomic_store_n(&inode->mapping->valid, valid, __ATOMIC_RELAXED);
}

// Writes zeros to the disk, from the end of what is valid up to a block. Whatever the page
// cache has there cannot have been changed, or it would be valid.
static int fill_gap(struct inode* inode, u64 end) {
    struct super_block* sb = inode->sb;
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct exfat_inode* ei = EXFAT_I(inode);
    u32 size = sbi->cluster_size < 65536 ? sbi->cluster_size : 65536;
    u8* data;
    int error = 0;

    if (ei->valid >= end) return 0;

    data = kzalloc(size);

    if (!data) return -ENOMEM;

    while (!error && ei->valid < end) {
        u32 cluster, count, in_cluster = ei->valid & (sbi->cluster_size - 1), tail = ei->valid % sb->blocksize;
        u32 bytes = size - in_cluster % size;

        error = exfat_find_cluster(sb, &ei->chain, ei->valid >> sbi->cluster_bits, &cluster, &count);

        if (error) break;

        u64 at = (exfat_cluster_block(sbi, cluster) << sb->blkbits) + in_cluster;

        if (bytes > end - ei->valid)
            bytes = end - ei->valid;

        if (tail) {
            // Only whole blocks can be written, and the start of this one has contents
            bytes = sb->blocksize - tail;
            error = blkdev_rw(sb->bdev, REQ_OP_READ, at - tail, data, sb->blocksize);

            if (error) break;

            memset(data + tail, 0, bytes);
            error = blkdev_rw(sb->bdev, REQ_OP_WRITE, at - tail, data, sb->blocksize);
            memset(data, 0, tail);
        } else {
            error = blkdev_rw(sb->bdev, REQ_OP_WRITE, at, data, bytes);
        }

        if (!error)
            set_valid(inode, ei->valid + bytes);

        if (!error && fatal_signal_pending(current))
            error = -EINTR;
    }

    kfree(data);

    return error;
}

// Other systems leave files whose contents end somewhere in a block. From then on that
// block could be written without anybody asking for it, through a mapping.
static int finish_block(struct inode* inode) {
    u64 end = (EXFAT_I(inode)->valid + inode->sb->blocksize - 1) & ~(u64)(inode->sb->blocksize - 1);

    return fill_gap(inode, end);
}

static int exfat_open(struct inode* inode, struct file* file) {
    struct exfat_inode* ei = EXFAT_I(inode);
    int error = 0;

    if ((file->flags & O_ACCMODE) != O_RDONLY && !(inode->sb->flags & SB_RDONLY)) {
        mutex_lock(&ei->lock);
        error = finish_block(inode);
        mutex_unlock(&ei->lock);
    }

    return error;
}

int exfat_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct super_block* sb = inode->sb;
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct exfat_inode* ei = EXFAT_I(inode);
    u32 per_cluster = sbi->blocks_per_cluster, offset = block & (per_cluster - 1);
    u32 index = block / per_cluster, cluster, count;
    int error = 0;

    mutex_lock(&ei->lock);

    u64 valid = (ei->valid + sb->blocksize - 1) >> sb->blkbits;

    map->created = false;

    if (!create && block >= valid) {
        map->phys = 0;
        map->count = max;
        mutex_unlock(&ei->lock);
        return 0;
    }

    if (block < valid && max > valid - block)
        max = valid - block;

    error = exfat_find_cluster(sb, &ei->chain, index, &cluster, &count);

    if (error == -ENOENT && create) {
        u32 known, last = (block + max - 1) / per_cluster;

        error = exfat_count_clusters(sb, &ei->chain, &known);

        if (!error)
            error = exfat_add_clusters(sb, &ei->chain, last - known + 1);

        // There may be room for a part of it
        if (error == -ENOSPC && last > index)
            error = exfat_add_clusters(sb, &ei->chain, index - known + 1);

        if (!error) {
            count_blocks(inode);
            mark_inode_dirty(inode);
            error = exfat_find_cluster(sb, &ei->chain, index, &cluster, &count);
        }
    } else if (error == -ENOENT) {
        exfat_error(sb, "a file has fewer clusters than its size says");
        error = -EIO;
    }

    if (!error) {
        u64 blocks = (u64)count * per_cluster - offset;

        map->phys = exfat_cluster_block(sbi, cluster) + offset;
        map->count = blocks < max ? blocks : max;
    }

    if (!error && create && block >= valid) {
        error = finish_block(inode);

        if (!error)
            error = fill_gap(inode, block << sb->blkbits);

        if (!error) {
            set_valid(inode, (block + map->count) << sb->blkbits);
            map->created = true;
            mark_inode_dirty(inode);
        }
    }

    mutex_unlock(&ei->lock);

    return error;
}

void exfat_trim(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct exfat_inode* ei = EXFAT_I(inode);
    u64 size = inode->nlink ? inode->size : 0;
    u64 end = (size + sb->blocksize - 1) & ~(u64)(sb->blocksize - 1);

    mutex_lock(&ei->lock);
    exfat_cut_chain(sb, &ei->chain, exfat_clusters_for(EXFAT_SB(sb), size), !S_ISREG(inode->mode));

    if (ei->valid > end)
        set_valid(inode, end);

    count_blocks(inode);
    mutex_unlock(&ei->lock);
    mark_inode_dirty(inode);
}

// Inodes ----------------------------------------------------------------------

// Not in the table yet, and without a place
struct inode* exfat_new_inode(struct super_block* sb, const struct exfat_set* set) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    const union exfat_entry* file = &set->entries[0];
    const union exfat_entry* stream = &set->entries[1];
    u16 attrs = file->file.attr;
    struct inode* inode = new_inode(sb, make_mode(sbi, attrs, 0777));
    struct exfat_inode* ei = kzalloc(sizeof(*ei));

    if (!inode || !ei) {
        kfree(inode);
        kfree(ei);
        return NULL;
    }

    mutex_init(&ei->lock);
    inode->private_data = ei;
    inode->uid = sbi->uid;
    inode->gid = sbi->gid;
    inode->mtime = inode->ctime =
        time_from_disk(sbi, file->file.mtime, file->file.mdate, file->file.mtime_cs, file->file.mtime_zone);
    inode->atime = time_from_disk(sbi, file->file.atime, file->file.adate, 0, file->file.atime_zone);
    inode->size = stream->stream.size;
    save_attrs(inode, attrs);

    if (attrs & ATTR_DIR) {
        inode->i_op = &exfat_dir_iops;
        inode->i_fop = &exfat_dir_fops;
        ei->valid = inode->size;
    } else {
        page_mapping_init(&ei->mapping, &generic_mapping_ops);
        ei->mapping.host = inode;
        ei->mapping.size = inode->size;
        inode->mapping = &ei->mapping;
        inode->i_op = &exfat_file_iops;
        inode->i_fop = &exfat_file_fops;

        // The end of the last block is taken care of like on every file system
        u64 end = (inode->size + sb->blocksize - 1) & ~(u64)(sb->blocksize - 1);

        set_valid(inode, stream->stream.valid_size >= inode->size ? end : stream->stream.valid_size);
    }

    inode->blocks = (u64)exfat_clusters_for(sbi, inode->size) * (sbi->cluster_size / SECTOR_SIZE);

    return inode;
}

static int iget(struct super_block* sb, const struct exfat_set* set, struct inode** out) {
    const union exfat_entry* stream = &set->entries[1];
    u64 key = exfat_place_key(sb, &set->place);

    *out = ilookup(sb, key);

    if (*out) return 0;

    struct inode* inode = exfat_new_inode(sb, set);

    if (!inode) return -ENOMEM;

    int error = exfat_open_chain(sb, &EXFAT_I(inode)->chain, stream->stream.start,
                                 stream->stream.flags & STREAM_CONTIGUOUS, stream->stream.size);

    if (!error && S_ISDIR(inode->mode)) {
        if (inode->size > EXFAT_MAX_DIR_SIZE || inode->size % EXFAT_SB(sb)->cluster_size) {
            exfat_error(sb, "a directory has the bad size of %llu", inode->size);
            error = -EIO;
        } else {
            inode->nlink = 2 + exfat_count_subdirs(inode);
        }
    }

    if (error) {
        iput(inode);
        return error;
    }

    EXFAT_I(inode)->place = set->place;
    insert_inode_hash(inode, key);
    *out = inode;

    return 0;
}

int exfat_make_root(struct super_block* sb, struct inode** out) {
    struct exfat_sb* sbi = EXFAT_SB(sb);
    struct exfat_set* set = kzalloc(sizeof(*set));
    struct inode* inode;
    u32 clusters;

    if (!set) return -ENOMEM;

    set->entries[0].file.attr = ATTR_DIR;
    inode = exfat_new_inode(sb, set);
    kfree(set);

    if (!inode) return -ENOMEM;

    struct exfat_inode* ei = EXFAT_I(inode);
    int error = exfat_open_chain(sb, &ei->chain, sbi->root_cluster, false, 0);

    // Its size is nowhere
    if (!error)
        error = exfat_count_clusters(sb, &ei->chain, &clusters);

    if (!error && (u64)clusters * sbi->cluster_size > EXFAT_MAX_DIR_SIZE)
        error = -EIO;

    if (error) {
        iput(inode);
        return error;
    }

    inode->atime = inode->mtime = inode->ctime = 0;
    inode->size = ei->valid = (u64)clusters * sbi->cluster_size;
    count_blocks(inode);
    insert_inode_hash(inode, 0);
    *out = inode;

    return 0;
}

// With the lock, so that exfat_write_inode() never writes to a place that belongs to
// another file by now
static void set_place(struct inode* inode, const struct exfat_place* place, u64 key) {
    struct exfat_inode* ei = EXFAT_I(inode);

    mutex_lock(&ei->lock);
    ei->place = place ? *place : (struct exfat_place) { 0 };
    mutex_unlock(&ei->lock);
    rehash_inode(inode, key);
}

static void attach(struct inode* inode, const struct exfat_place* place) {
    set_place(inode, place, exfat_place_key(inode->sb, place));
    mark_inode_dirty(inode);
}

static void detach(struct inode* inode) {
    set_place(inode, NULL, DETACHED | inode->ino);
}

static void fill_stream(struct inode* inode, union exfat_entry* stream) {
    struct exfat_inode* ei = EXFAT_I(inode);
    u64 size = inode->size;

    stream->stream.flags = STREAM_ALLOCATED | (size && ei->chain.contiguous ? STREAM_CONTIGUOUS : 0);
    stream->stream.start = size ? ei->chain.start : 0;
    stream->stream.size = size;
    stream->stream.valid_size = ei->valid < size ? ei->valid : size;
}

void exfat_write_inode(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct exfat_inode* ei = EXFAT_I(inode);
    struct exfat_set* set = kmalloc(sizeof(*set));

    if (!set) {
        mark_inode_dirty(inode);
        return;
    }

    mutex_lock(&ei->lock);

    // The root directory has no entry, and neither has a deleted file
    if (ei->place.count && !exfat_load_set(sb, &ei->place, set)) {
        union exfat_entry* file = &set->entries[0];
        u16 time, date;
        u8 cs;

        ns_to_dos_time(inode->mtime, &time, &date, &cs);

        // For backup programs
        if (S_ISREG(inode->mode) &&
            (file->file.mtime != time || file->file.mdate != date || file->file.mtime_cs != cs))
            ei->attrs |= ATTR_ARCH;

        file->file.attr = make_attrs(inode);
        file->file.mtime = time;
        file->file.mdate = date;
        file->file.mtime_cs = cs;
        ns_to_dos_time(inode->atime, &file->file.atime, &file->file.adate, NULL);
        file->file.mtime_zone = file->file.atime_zone = ZONE_UTC;
        fill_stream(inode, &set->entries[1]);
        exfat_sum_set(set);
        exfat_store_set(sb, set);
    }

    mutex_unlock(&ei->lock);
    kfree(set);
}

void exfat_evict_inode(struct inode* inode) {
    struct exfat_inode* ei = EXFAT_I(inode);

    if (!inode->nlink && !(inode->sb->flags & SB_RDONLY))
        exfat_trim(inode);

    exfat_close_chain(&ei->chain);
    kfree(ei);
}

// Names -----------------------------------------------------------------------

static int exfat_lookup(struct inode* dir, cstr name, struct inode** out) {
    struct exfat_set* set = kmalloc(sizeof(*set));
    int error = set ? exfat_find(dir, name, set) : -ENOMEM;

    if (!error)
        error = iget(dir->sb, set, out);

    kfree(set);

    return error;
}

static int make_file(struct inode* dir, cstr name, u16 attrs, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct exfat_set* set = kzalloc(sizeof(*set));

    if (!set) return -ENOMEM;

    union exfat_entry* file = &set->entries[0];

    file->type = ENTRY_FILE;
    file->file.attr = attrs;
    ns_to_dos_time(ktime_get_real_ns(), &file->file.ctime, &file->file.cdate, &file->file.ctime_cs);
    file->file.mtime = file->file.atime = file->file.ctime;
    file->file.mdate = file->file.adate = file->file.cdate;
    file->file.mtime_cs = file->file.ctime_cs;
    file->file.ctime_zone = file->file.mtime_zone = file->file.atime_zone = ZONE_UTC;
    set->entries[1].type = ENTRY_STREAM;

    int error = exfat_set_name(sb, set, name);
    struct inode* inode = error ? NULL : exfat_new_inode(sb, set);

    if (!error && !inode)
        error = -ENOMEM;

    if (!error) {
        EXFAT_I(inode)->chain.complete = true;

        if (attrs & ATTR_DIR) {
            inode->nlink = 2;
            error = exfat_init_dir(inode);
        }

        fill_stream(inode, &set->entries[1]);
    }

    if (!error)
        error = exfat_add_set(dir, set);

    if (error) {
        if (inode) {
            inode->nlink = 0;
            iput(inode);
        }

        kfree(set);
        return error;
    }

    EXFAT_I(inode)->place = set->place;
    insert_inode_hash(inode, exfat_place_key(sb, &set->place));
    kfree(set);

    if (attrs & ATTR_DIR)
        dir->nlink++;

    *out = inode;

    return 0;
}

static int exfat_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    // Without any permission to write, it is read-only
    u16 read_only = !(mode & 0222) && (~EXFAT_SB(dir->sb)->fmask & 0222) ? ATTR_RO : 0;

    return make_file(dir, name, ATTR_ARCH | read_only, out);
}

static int exfat_mkdir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    (void)mode;

    return make_file(dir, name, ATTR_DIR, out);
}

// Entries of other systems can have clusters of their own
static void free_vendor_clusters(struct super_block* sb, const struct exfat_set* set) {
    for (u32 i = 2; i < set->count; i++) {
        const union exfat_entry* entry = &set->entries[i];
        struct exfat_chain chain;

        if (entry->type != ENTRY_VENDOR_ALLOC || !(entry->stream.flags & STREAM_ALLOCATED) || !entry->stream.start)
            continue;

        if (!exfat_open_chain(sb, &chain, entry->stream.start, entry->stream.flags & STREAM_CONTIGUOUS,
                              entry->stream.size))
            exfat_cut_chain(sb, &chain, 0, false);

        exfat_close_chain(&chain);
    }
}

// Takes the name away, but the file stays as long as somebody uses it
static int remove_name(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct exfat_set* set = kmalloc(sizeof(*set));
    int error = set ? exfat_load_set(sb, &EXFAT_I(inode)->place, set) : -ENOMEM;

    if (!error) {
        detach(inode);
        error = exfat_remove_set(sb, &set->place);

        if (error) {
            attach(inode, &set->place);
        } else {
            free_vendor_clusters(sb, set);
            inode->nlink = 0;
        }
    }

    kfree(set);

    return error;
}

static int exfat_unlink(struct inode* dir, cstr name, struct inode* inode) {
    (void)name;
    EXFAT_I(dir)->first_free = 0;

    return remove_name(inode);
}

static int exfat_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    (void)name;

    if (!exfat_dir_is_empty(inode)) return -ENOTEMPTY;

    EXFAT_I(dir)->first_free = 0;

    int error = remove_name(inode);

    if (!error)
        dir->nlink--;

    return error;
}

// Moves the entries of an inode. The new ones come first, unless they are for the same name.
static int move_entries(struct inode* inode, struct inode* old_dir, struct inode* new_dir, cstr new_name,
                        bool same, struct exfat_set* old, struct exfat_set* new) {
    struct super_block* sb = inode->sb;
    int error = exfat_load_set(sb, &EXFAT_I(inode)->place, old);

    if (error) return error;

    new->entries[0] = old->entries[0];
    new->entries[1] = old->entries[1];
    error = exfat_set_name(sb, new, new_name);

    if (error) return error;

    if (same) {
        detach(inode);
        error = exfat_remove_set(sb, &old->place);
    }

    if (!error)
        error = exfat_add_set(new_dir, new);

    if (error) {
        // The old ones fit where they have been
        if (same && !exfat_add_set(old_dir, old))
            attach(inode, &old->place);

        return error;
    }

    attach(inode, &new->place);

    if (!same)
        error = exfat_remove_set(sb, &old->place);

    if (!error)
        free_vendor_clusters(sb, old);

    return error;
}

static int exfat_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                        struct inode* inode, struct inode* replaced) {
    struct exfat_set* sets = kcalloc(2, sizeof(*sets));
    bool directory = S_ISDIR(inode->mode);
    // Both spellings cannot exist at the same time
    bool same = old_dir == new_dir && !replaced && exfat_same_name(old_dir->sb, old_name, new_name);

    if (!sets) return -ENOMEM;

    if (replaced && S_ISDIR(replaced->mode) && !exfat_dir_is_empty(replaced)) {
        kfree(sets);
        return -ENOTEMPTY;
    }

    EXFAT_I(old_dir)->first_free = EXFAT_I(new_dir)->first_free = 0;

    // The entries on the disk are copied, so they have to be up to date
    exfat_write_inode(inode);

    int error = move_entries(inode, old_dir, new_dir, new_name, same, &sets[0], &sets[1]);

    kfree(sets);

    if (error) return error;

    if (replaced) {
        error = remove_name(replaced);

        if (!error && directory)
            new_dir->nlink--;
    }

    if (directory) {
        old_dir->nlink--;
        new_dir->nlink++;
    }

    return error;
}

static const struct inode_operations exfat_dir_iops = {
    .lookup = exfat_lookup,
    .create = exfat_create,
    .mkdir = exfat_mkdir,
    .unlink = exfat_unlink,
    .rmdir = exfat_rmdir,
    .rename = exfat_rename,
    .setattr = exfat_setattr,
};

static const struct inode_operations exfat_file_iops = {
    .truncate = generic_truncate,
    .setattr = exfat_setattr,
};

// Attributes for programs -----------------------------------------------------------

#define FAT_IOCTL_GET_ATTRIBUTES 0x80047210
#define FAT_IOCTL_SET_ATTRIBUTES 0x40047211

static int set_attributes(struct file* file, u32 attrs) {
    struct inode* inode = file->inode;
    bool directory = S_ISDIR(inode->mode);

    if ((inode->sb->flags & SB_RDONLY) || (file->path.mnt->flags & MS_RDONLY)) return -EROFS;
    if (current->cred.euid && current->cred.euid != inode->uid) return -EPERM;
    if (inode == inode->sb->root->inode) return -EINVAL;

    attrs = (attrs & (ATTR_RO | ATTR_HIDDEN | ATTR_SYS | ATTR_ARCH)) | (directory ? ATTR_DIR : 0);

    mutex_lock(&inode->lock);
    inode->mode = make_mode(EXFAT_SB(inode->sb), attrs, directory ? 0777 : 0666 | (inode->mode & 0111));
    save_attrs(inode, attrs);
    inode->ctime = ktime_get_real_ns();
    mark_inode_dirty(inode);
    mutex_unlock(&inode->lock);

    return 0;
}

int exfat_ioctl(struct file* file, u64 cmd, void* arg) {
    u32 attrs;

    switch (cmd) {
    case FAT_IOCTL_GET_ATTRIBUTES:
        return put_user((u32)make_attrs(file->inode), (u32*)arg) ? -EFAULT : 0;
    case FAT_IOCTL_SET_ATTRIBUTES:
        return get_user(attrs, (u32*)arg) ? -EFAULT : set_attributes(file, attrs);
    default:
        return -ENOTTY;
    }
}

static const struct file_operations exfat_file_fops = {
    .open = exfat_open,
    .read = generic_file_read,
    .write = generic_file_write,
    .get_page = generic_file_get_page,
    .fsync = generic_file_fsync,
    .ioctl = exfat_ioctl,
};
