#include <nucleus/time/timer.h>
#include "isofs.h"

// Times -----------------------------------------------------------------------

static i64 days_since_1970(i64 year, u32 month, u32 day) {
    // Years that begin in March have the leap day at their end
    year -= month <= 2;

    i64 era = (year >= 0 ? year : year - 399) / 400;
    u32 of_era = year - era * 400;
    u32 of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;

    return era * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719468;
}

static i64 make_time(i64 year, u32 month, u32 day, u32 hour, u32 minute, u32 second, i8 zone) {
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;

    i64 seconds = days_since_1970(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;

    // In quarters of an hour. Other values are not valid.
    if (zone >= -52 && zone <= 52)
        seconds -= zone * 15 * 60;

    return seconds * NSEC_PER_SEC;
}

i64 iso_time(const u8* d) {
    return make_time(1900 + d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
}

i64 iso_long_time(const u8* d) {
    u32 value[7] = { 0 };           // the first is the century

    for (int i = 0; i < 14; i++) {
        if (d[i] < '0' || d[i] > '9') return 0;

        value[i / 2] = value[i / 2] * 10 + d[i] - '0';
    }

    return make_time(value[0] * 100 + value[1], value[2], value[3], value[4], value[5], value[6], d[16]);
}

// Files -----------------------------------------------------------------------

int iso_map_blocks(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map) {
    struct iso_inode* ii = ISO_I(inode);

    (void)create;

    for (u32 i = 0; i < ii->count; i++) {
        const struct iso_section* section = &ii->sections[i];

        if (block < section->blocks) {
            map->phys = section->start + block;
            map->count = section->blocks - block < max ? section->blocks - block : max;
            map->created = false;
            return 0;
        }

        block -= section->blocks;
    }

    return -EIO;
}

static ssize_t iso_readlink(struct inode* inode, char* buf, usize size) {
    struct {
        struct iso_record record;
        struct iso_rock rock;
    }* work = kmalloc(sizeof(*work));
    char* target = kmalloc(VFS_PATH_MAX);
    u64 pos = ISO_I(inode)->pos, found;
    ssize_t result = -ENOMEM;

    if (work && target) {
        result = iso_next_record(inode->sb, &pos, pos + 1, &work->record, &found);
        result = result == 1 ? iso_parse_rock(inode->sb, &work->record, &work->rock, target, VFS_PATH_MAX)
                             : result ? result : -EIO;

        if (!result) {
            usize length = strlen(target);

            result = length < size ? length : size;
            memcpy(buf, target, result);
        }
    }

    kfree(target);
    kfree(work);

    return result;
}

static const struct inode_operations iso_file_iops = { 0 };
static const struct inode_operations iso_link_iops = { .readlink = iso_readlink };
static const struct file_operations iso_file_fops = {
    .read = generic_file_read,
    .get_page = generic_file_get_page,
};

void iso_evict_inode(struct inode* inode) {
    kfree(ISO_I(inode));
}

// Finds all pieces of a file, whose records follow each other. The first is in `record`.
static int read_sections(struct super_block* sb, u64 pos, struct iso_record* record, struct iso_inode** out, u64* size) {
    struct iso_inode* ii = NULL;
    u32 room = 0, count = 0;
    bool more;

    *size = 0;

    for (;;) {
        if (count == room) {
            room = room ? room * 2 : 1;

            struct iso_inode* larger = kzalloc(sizeof(*ii) + room * sizeof(struct iso_section));

            if (larger && ii)
                memcpy(larger, ii, sizeof(*ii) + count * sizeof(struct iso_section));

            kfree(ii);
            ii = larger;
            if (!ii) return -ENOMEM;
        }

        more = record->flags & ISO_MORE;

        // Only the last piece can end inside of a block
        if (record->unit_size || record->gap || (more && (record->size & (sb->blocksize - 1)))) {
            pr_err("isofs: %s: files with gaps are not supported\n", sb->bdev->dev.name);
            kfree(ii);
            return -EIO;
        }

        ii->sections[count++] = (struct iso_section) {
            .start = (u64)record->extent + record->ext_attr_length,
            .blocks = ((u64)record->size + sb->blocksize - 1) >> sb->blkbits,
        };
        *size += record->size;

        if (!more) break;

        u64 found;

        // The next one can be in the next sector
        pos += record->length;

        if (iso_next_record(sb, &pos, pos + ISO_SECTOR, record, &found) != 1) {
            kfree(ii);
            return -EIO;
        }

        pos = found;
    }

    ii->count = count;
    *out = ii;

    return 0;
}

static struct inode* make_inode(struct super_block* sb, u64 pos, const struct iso_record* record,
                                const struct iso_rock* rock, struct iso_inode* ii, u64 size) {
    struct iso_sb* sbi = ISO_SB(sb);
    bool directory = record->flags & ISO_DIRECTORY;
    mode_t mode = rock->has_mode ? rock->mode : directory ? S_IFDIR | 0555 : S_IFREG | 0555;

    // What the directory says about the data counts
    if (directory != S_ISDIR(mode))
        mode = (directory ? S_IFDIR : S_IFREG) | (mode & 0777);

    bool given = directory ? sbi->has_dmode : sbi->has_mode;

    if (given && (!rock->has_mode || sbi->override_perm) && (directory || S_ISREG(mode)))
        mode = (mode & S_IFMT) | (directory ? sbi->dmode : sbi->mode);

    struct inode* inode = new_inode(sb, mode);
    if (!inode) return NULL;

    ii->pos = pos;
    inode->private_data = ii;
    inode->ino = pos / 32;
    inode->uid = sbi->has_uid ? sbi->uid : rock->uid;
    inode->gid = sbi->has_gid ? sbi->gid : rock->gid;
    inode->nlink = rock->nlink ? rock->nlink : directory ? 2 : 1;
    inode->mtime = rock->mtime ? rock->mtime : iso_time(record->date);
    inode->atime = rock->atime ? rock->atime : inode->mtime;
    inode->ctime = rock->ctime ? rock->ctime : inode->mtime;
    inode->size = size;
    inode->blocks = (size + SECTOR_SIZE - 1) / SECTOR_SIZE;

    if (directory) {
        inode->i_op = &iso_dir_iops;
        inode->i_fop = &iso_dir_fops;
    } else if (S_ISREG(mode)) {
        page_mapping_init(&ii->mapping, &generic_mapping_ops);
        ii->mapping.host = inode;
        ii->mapping.size = size;
        inode->mapping = &ii->mapping;
        inode->i_op = &iso_file_iops;
        inode->i_fop = &iso_file_fops;
    } else if (S_ISLNK(mode)) {
        inode->i_op = &iso_link_iops;
        inode->size = rock->link_size;
    } else {
        inode->i_op = &iso_file_iops;
        inode->rdev = rock->rdev;
    }

    return inode;
}

int iso_iget(struct super_block* sb, u64 pos, struct inode** out) {
    struct {
        struct iso_record record;
        struct iso_rock rock;
    }* work;
    struct iso_inode* ii = NULL;
    u64 at = pos, found, size;

    *out = ilookup(sb, pos);

    if (*out) return 0;

    work = kmalloc(sizeof(*work));
    if (!work) return -ENOMEM;

    int result = iso_next_record(sb, &at, pos + 1, &work->record, &found);

    result = result == 1 ? iso_parse_rock(sb, &work->record, &work->rock, NULL, 0) : result ? result : -EIO;

    // Old rules only allow 8 levels, so deeper directories are somewhere else. Their first
    // entry describes them.
    if (!result && work->rock.child && work->rock.child < ISO_SB(sb)->blocks) {
        u64 child = (u64)work->rock.child << sb->blkbits;

        kfree(work);

        return child == pos ? -EIO : iso_iget(sb, child, out);
    }

    if (!result) {
        // Reading the other records overwrites this one
        struct iso_record first = work->record;

        result = read_sections(sb, pos, &work->record, &ii, &size);
        work->record = first;
    }

    if (!result) {
        *out = make_inode(sb, pos, &work->record, &work->rock, ii, size);

        if (*out) {
            insert_inode_hash(*out, pos);
        } else {
            kfree(ii);
            result = -ENOMEM;
        }
    }

    kfree(work);

    return result;
}
