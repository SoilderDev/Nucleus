#include <nucleus/time/timer.h>
#include <nucleus/uaccess.h>
#include "fat.h"

#define DETACHED (1ULL << 63)       // keys of inodes without an entry

// Times ---------------------------------------------------------------------------

#define SECONDS_PER_DAY (24 * 60 * 60)

static const u16 days_before_month[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };

#define DAYS_UNTIL_1980 3652
#define LAST_DAY 46750              // 2107-12-31, counted from 1980

// Days since 1980. No year up to 2107 breaks the simple rule, except 2100.
static u32 days_to_year(u32 year) {
    return year * 365 + (year + 3) / 4 - (year > 120);
}

static bool is_leap(u32 year) {
    return !(year % 4) && year != 120;
}

static i64 time_from_disk(struct fat_sb* sbi, u16 time, u16 date) {
    u32 year = date >> 9, month = date >> 5 & 15, day = date & 31;

    month = month < 1 ? 1 : month > 12 ? 12 : month;
    day = day ? day : 1;

    u64 days = DAYS_UNTIL_1980 + days_to_year(year) + days_before_month[month - 1] + (month > 2 && is_leap(year)) + day - 1;
    i64 seconds = days * SECONDS_PER_DAY + (time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;

    return seconds * NSEC_PER_SEC - sbi->time_offset;
}

void fat_time_to_disk(struct fat_sb* sbi, i64 ns, u16* time, u16* date, u8* cs) {
    i64 since_1980 = ns + sbi->time_offset - DAYS_UNTIL_1980 * (i64)SECONDS_PER_DAY * NSEC_PER_SEC;
    i64 seconds = since_1980 < 0 ? 0 : since_1980 / NSEC_PER_SEC;
    i64 days = seconds / SECONDS_PER_DAY;
    u32 rest = seconds % SECONDS_PER_DAY;

    if (days > LAST_DAY) {
        days = LAST_DAY;
        rest = SECONDS_PER_DAY - 2;
    }

    u32 year = days / 365;

    while (days_to_year(year) > days)
        year--;

    days -= days_to_year(year);

    u32 month = 12;

    while (days_before_month[month - 1] + (month > 2 && is_leap(year)) > days)
        month--;

    days -= days_before_month[month - 1] + (month > 2 && is_leap(year));

    if (time)
        *time = rest / 3600 << 11 | rest / 60 % 60 << 5 | rest % 60 / 2;

    if (date)
        *date = year << 9 | month << 5 | (days + 1);

    if (cs)
        *cs = since_1980 < 0 ? 0 : seconds % 2 * 100 + since_1980 % NSEC_PER_SEC / 10000000;
}

// Attributes ------------------------------------------------------------------------

// There is only one bit for "read-only", and Windows uses it for something else on
// directories
static bool can_hold_ro(struct inode* inode) {
    struct fat_sb* sbi = FAT_SB(inode->sb);

    if (S_ISDIR(inode->mode)) return sbi->rodir && (~sbi->dmask & 0222);

    return ~sbi->fmask & 0222;
}

mode_t fat_make_mode(struct fat_sb* sbi, u8 attrs, mode_t mode) {
    bool directory = attrs & ATTR_DIR;

    if ((attrs & ATTR_RO) && !(directory && !sbi->rodir))
        mode &= ~0222;

    return directory ? S_IFDIR | (mode & ~sbi->dmask) : S_IFREG | (mode & ~sbi->fmask);
}

static u8 make_attrs(struct inode* inode) {
    u8 attrs = FAT_I(inode)->attrs;

    if (S_ISDIR(inode->mode))
        attrs |= ATTR_DIR;

    if (can_hold_ro(inode) && !(inode->mode & 0222))
        attrs |= ATTR_RO;

    return attrs;
}

static void save_attrs(struct inode* inode, u8 attrs) {
    u8 mask = ATTR_HIDDEN | ATTR_SYS | ATTR_ARCH | (can_hold_ro(inode) ? 0 : ATTR_RO);

    FAT_I(inode)->attrs = attrs & mask;
    inode->flags = (attrs & ATTR_SYS) && FAT_SB(inode->sb)->sys_immutable ? S_IMMUTABLE : 0;
}

static bool is_program(const u8* extension) {
    return !memcmp(extension, "EXE", 3) || !memcmp(extension, "COM", 3) || !memcmp(extension, "BAT", 3);
}

int fat_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    struct fat_sb* sbi = FAT_SB(inode->sb);
    mode_t mask = S_ISDIR(inode->mode) ? sbi->dmask : sbi->fmask;
    mode_t wanted = mode & 0777 & ~mask, writable = 0222 & ~mask;

    if (uid != sbi->uid || gid != sbi->gid || (mode & 07000)) return sbi->quiet ? 1 : -EPERM;

    // As on Linux, a mode that cannot be stored is ignored
    if ((wanted & 0555) != (inode->mode & 0555)) return 1;
    if ((wanted & 0222) != writable && ((wanted & 0222) || !can_hold_ro(inode))) return 1;

    inode->mode = (inode->mode & S_IFMT) | wanted;
    inode->ctime = ktime_get_real_ns();
    mark_inode_dirty(inode);

    return 1;
}

// Inodes ----------------------------------------------------------------------

struct inode* fat_new_inode(struct super_block* sb, const struct fat_dirent* entry) {
    struct fat_sb* sbi = FAT_SB(sb);
    bool runnable = !sbi->showexec || (entry->attr & ATTR_DIR) || is_program(entry->name + 8);
    struct inode* inode = new_inode(sb, fat_make_mode(sbi, entry->attr, runnable ? 0777 : 0666));
    struct fat_inode* fi = kzalloc(sizeof(*fi));

    if (!inode || !fi) {
        kfree(inode);
        kfree(fi);
        return NULL;
    }

    mutex_init(&fi->lock);
    inode->private_data = fi;
    inode->uid = sbi->uid;
    inode->gid = sbi->gid;
    inode->mtime = inode->ctime = time_from_disk(sbi, entry->time, entry->date);
    inode->atime = sbi->vfat && entry->adate ? time_from_disk(sbi, 0, entry->adate) : inode->mtime;
    fi->ctime = entry->ctime;
    fi->cdate = entry->cdate;
    fi->ctime_cs = entry->ctime_cs;
    fi->start = fat_entry_start(sbi, entry);
    fat_forget_runs(inode);
    save_attrs(inode, entry->attr);

    if (entry->attr & ATTR_DIR) {
        inode->i_op = &fat_dir_iops;
        inode->i_fop = &fat_dir_fops;
    } else {
        page_mapping_init(&fi->mapping, &generic_mapping_ops);
        fi->mapping.host = inode;
        fi->mapping.size = inode->size = entry->size;
        inode->mapping = &fi->mapping;
        inode->i_op = &fat_file_iops;
        inode->i_fop = &fat_file_fops;
        inode->blocks = (inode->size + sbi->cluster_size - 1) / sbi->cluster_size * (sbi->cluster_size / SECTOR_SIZE);
    }

    return inode;
}

static int size_directory(struct inode* dir) {
    struct fat_sb* sbi = FAT_SB(dir->sb);
    u32 clusters;
    int error = fat_count_clusters(dir, &clusters);

    if (!error && (!clusters || (u64)clusters * sbi->cluster_size > FAT_MAX_DIR_SIZE)) {
        fat_error(dir->sb, "a directory has the bad size of %u clusters", clusters);
        error = -EIO;
    }

    if (error) return error;

    dir->size = (u64)clusters * sbi->cluster_size;
    dir->blocks = dir->size / SECTOR_SIZE;

    return 0;
}

int fat_iget(struct super_block* sb, const struct fat_found* found, struct inode** out) {
    *out = ilookup(sb, found->pos);

    if (*out) return 0;

    struct inode* inode = fat_new_inode(sb, &found->entry);
    if (!inode) return -ENOMEM;

    if (S_ISDIR(inode->mode)) {
        int error = size_directory(inode);

        if (error) {
            iput(inode);
            return error;
        }

        inode->nlink = 2 + fat_count_subdirs(inode);
    }

    FAT_I(inode)->pos = found->pos;
    insert_inode_hash(inode, found->pos);
    *out = inode;

    return 0;
}

int fat_make_root(struct super_block* sb, struct inode** out) {
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_dirent entry = { .attr = ATTR_DIR };
    int error = 0;

    if (sbi->bits == 32)
        fat_set_start(&entry, sbi->root_cluster);

    struct inode* inode = fat_new_inode(sb, &entry);
    if (!inode) return -ENOMEM;

    inode->atime = inode->mtime = inode->ctime = 0;

    if (sbi->bits == 32) {
        error = size_directory(inode);
    } else {
        FAT_I(inode)->fixed = true;
        inode->size = sbi->root_entries * sizeof(struct fat_dirent);
        inode->blocks = inode->size / SECTOR_SIZE;
    }

    if (error) {
        iput(inode);
        return error;
    }

    inode->nlink = 2 + fat_count_subdirs(inode);
    insert_inode_hash(inode, 0);
    *out = inode;

    return 0;
}

// With the lock, so that fat_write_inode() never writes to a place that belongs to
// another file by now
static void set_position(struct inode* inode, u64 pos, u64 key) {
    struct fat_inode* fi = FAT_I(inode);

    mutex_lock(&fi->lock);
    fi->pos = pos;
    mutex_unlock(&fi->lock);
    rehash_inode(inode, key);
}

void fat_attach(struct inode* inode, u64 pos) {
    set_position(inode, pos, pos);
    mark_inode_dirty(inode);
}

void fat_detach(struct inode* inode) {
    set_position(inode, 0, DETACHED | inode->ino);
}

void fat_write_inode(struct inode* inode) {
    struct super_block* sb = inode->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_inode* fi = FAT_I(inode);
    struct fat_dirent* entry;
    struct buffer b;
    u16 time, date;

    mutex_lock(&fi->lock);

    // The root directory has no entry, and neither has a deleted file
    if (!fi->pos || fat_entry_at(sb, fi->pos, &b, &entry)) {
        mutex_unlock(&fi->lock);
        return;
    }

    fat_time_to_disk(sbi, inode->mtime, &time, &date, NULL);

    // For backup programs
    if (S_ISREG(inode->mode) && (entry->time != time || entry->date != date))
        fi->attrs |= ATTR_ARCH;

    entry->size = S_ISREG(inode->mode) ? inode->size : 0;
    entry->attr = make_attrs(inode);
    entry->time = time;
    entry->date = date;
    fat_set_start(entry, fi->start);

    if (sbi->vfat) {
        fat_time_to_disk(sbi, inode->atime, NULL, &entry->adate, NULL);
        entry->ctime = fi->ctime;
        entry->cdate = fi->cdate;
        entry->ctime_cs = fi->ctime_cs;
    }

    mark_buffer_dirty(sb, &b);
    brelse(&b);
    mutex_unlock(&fi->lock);
}

void fat_evict_inode(struct inode* inode) {
    struct fat_inode* fi = FAT_I(inode);

    if (!inode->nlink && !(inode->sb->flags & SB_RDONLY))
        fat_trim(inode);

    kfree(fi->runs);
    kfree(fi);
}

// Names -----------------------------------------------------------------------

static int fat_lookup(struct inode* dir, cstr name, struct inode** out) {
    struct fat_found found;
    int error = FAT_SB(dir->sb)->names->find(dir, name, &found);

    return error ? error : fat_iget(dir->sb, &found, out);
}

static int make_entry(struct inode* dir, cstr name, u8 attrs, struct inode** out) {
    struct super_block* sb = dir->sb;
    struct fat_sb* sbi = FAT_SB(sb);
    struct fat_dirent entry = { .attr = attrs };
    struct fat_found found;
    int error = 0;

    fat_time_to_disk(sbi, ktime_get_real_ns(), &entry.time, &entry.date, &entry.ctime_cs);

    if (sbi->vfat) {
        entry.ctime = entry.time;
        entry.cdate = entry.adate = entry.date;
    } else {
        entry.ctime_cs = 0;
    }

    struct inode* inode = fat_new_inode(sb, &entry);
    if (!inode) return -ENOMEM;

    if (attrs & ATTR_DIR) {
        error = fat_init_dir(inode, dir, &entry);
        fat_set_start(&entry, FAT_I(inode)->start);
    }

    if (!error)
        error = sbi->names->add(dir, name, &entry, &found);

    if (error) {
        inode->nlink = 0;
        iput(inode);
        return error;
    }

    FAT_I(inode)->pos = found.pos;
    insert_inode_hash(inode, found.pos);

    if (attrs & ATTR_DIR)
        dir->nlink++;

    *out = inode;

    return 0;
}

static int fat_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    // Without any permission to write, it is read-only
    u8 read_only = !(mode & 0222) && (~FAT_SB(dir->sb)->fmask & 0222) ? ATTR_RO : 0;

    return make_entry(dir, name, ATTR_ARCH | read_only, out);
}

static int fat_mkdir(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    (void)mode;

    return make_entry(dir, name, ATTR_DIR, out);
}

static int remove_name(struct inode* dir, cstr name, struct inode* inode) {
    struct fat_found found;
    int error = FAT_SB(dir->sb)->names->find(dir, name, &found);

    if (error) return error;

    u64 pos = FAT_I(inode)->pos;

    fat_detach(inode);
    error = fat_remove_entries(dir, &found);

    if (error) {
        fat_attach(inode, pos);
        return error;
    }

    inode->nlink = 0;

    return 0;
}

static int fat_unlink(struct inode* dir, cstr name, struct inode* inode) {
    return remove_name(dir, name, inode);
}

static int fat_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    if (!fat_dir_is_empty(inode)) return -ENOTEMPTY;

    int error = remove_name(dir, name, inode);

    if (!error)
        dir->nlink--;

    return error;
}

// Gives the entry of a file that is replaced to the one that takes its name
static int take_entry(struct inode* inode, struct inode* replaced, const struct fat_dirent* from) {
    u64 pos = FAT_I(replaced)->pos;
    struct fat_dirent* entry;
    struct buffer b;
    int error = fat_entry_at(inode->sb, pos, &b, &entry);

    if (error) return error;

    fat_detach(replaced);

    struct fat_dirent new = *from;

    memcpy(new.name, entry->name, FAT_NAME);
    new.lcase = entry->lcase;
    *entry = new;
    mark_buffer_dirty(inode->sb, &b);
    brelse(&b);
    fat_attach(inode, pos);

    return 0;
}

static int fat_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir, cstr new_name,
                      struct inode* inode, struct inode* replaced) {
    const struct fat_names* names = FAT_SB(old_dir->sb)->names;
    bool directory = S_ISDIR(inode->mode);
    struct fat_found old, new;
    int error;

    if (replaced && S_ISDIR(replaced->mode) && !fat_dir_is_empty(replaced)) return -ENOTEMPTY;

    // The entry on the disk is copied, so it has to be up to date
    fat_write_inode(inode);
    error = names->find(old_dir, old_name, &old);

    if (error) return error;

    if (replaced) {
        error = take_entry(inode, replaced, &old.entry);
    } else if (!names->find(new_dir, new_name, &new) && new.pos == old.pos) {
        // Only another spelling. Both cannot exist at the same time.
        fat_detach(inode);
        error = fat_remove_entries(old_dir, &old);

        if (!error)
            error = names->add(new_dir, new_name, &old.entry, &new);

        if (!error) {
            fat_attach(inode, new.pos);
            return 0;
        }

        // The old one fits where it has been
        if (!names->add(old_dir, old_name, &old.entry, &new))
            fat_attach(inode, new.pos);

        return error;
    } else {
        error = names->add(new_dir, new_name, &old.entry, &new);

        if (!error)
            fat_attach(inode, new.pos);
    }

    if (!error)
        error = fat_remove_entries(old_dir, &old);

    if (error) return error;

    if (replaced) {
        replaced->nlink = 0;

        if (directory)
            new_dir->nlink--;
    }

    if (directory) {
        old_dir->nlink--;
        new_dir->nlink++;

        if (old_dir != new_dir)
            error = fat_set_dotdot(inode, new_dir);
    }

    return error;
}

const struct inode_operations fat_dir_iops = {
    .lookup = fat_lookup,
    .create = fat_create,
    .mkdir = fat_mkdir,
    .unlink = fat_unlink,
    .rmdir = fat_rmdir,
    .rename = fat_rename,
    .setattr = fat_setattr,
};

const struct inode_operations fat_file_iops = {
    .truncate = generic_truncate,
    .setattr = fat_setattr,
};

// Attributes for programs -----------------------------------------------------------

#define FAT_IOCTL_GET_ATTRIBUTES 0x80047210
#define FAT_IOCTL_SET_ATTRIBUTES 0x40047211
#define FAT_IOCTL_GET_VOLUME_ID  0x80047213

static int set_attributes(struct file* file, u32 attrs) {
    struct inode* inode = file->inode;
    struct fat_sb* sbi = FAT_SB(inode->sb);
    bool directory = S_ISDIR(inode->mode);

    if ((inode->sb->flags & SB_RDONLY) || (file->path.mnt->flags & MS_RDONLY)) return -EROFS;
    if (current->cred.euid && current->cred.euid != inode->uid) return -EPERM;
    if (inode == inode->sb->root->inode) return -EINVAL;

    attrs = (attrs & 0xFF & ~(ATTR_VOLUME | ATTR_DIR)) | (directory ? ATTR_DIR : 0);

    if (((attrs ^ make_attrs(inode)) & ATTR_SYS) && sbi->sys_immutable && !capable()) return -EPERM;

    mutex_lock(&inode->lock);
    inode->mode = fat_make_mode(sbi, attrs, directory ? 0777 : 0666 | (inode->mode & 0111));
    save_attrs(inode, attrs);
    inode->ctime = ktime_get_real_ns();
    mark_inode_dirty(inode);
    mutex_unlock(&inode->lock);

    return 0;
}

int fat_ioctl(struct file* file, u64 cmd, void* arg) {
    u32 attrs;

    switch (cmd) {
    case FAT_IOCTL_GET_ATTRIBUTES:
        return put_user((u32)make_attrs(file->inode), (u32*)arg) ? -EFAULT : 0;
    case FAT_IOCTL_SET_ATTRIBUTES:
        return get_user(attrs, (u32*)arg) ? -EFAULT : set_attributes(file, attrs);
    case FAT_IOCTL_GET_VOLUME_ID:
        return put_user(FAT_SB(file->inode->sb)->volume_id, (u32*)arg) ? -EFAULT : 0;
    default:
        return -ENOTTY;
    }
}

const struct file_operations fat_file_fops = {
    .read = generic_file_read,
    .write = generic_file_write,
    .get_page = generic_file_get_page,
    .fsync = generic_file_fsync,
    .ioctl = fat_ioctl,
};
