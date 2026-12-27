#include "isofs.h"

// Rock Ridge: what POSIX needs, in entries behind the names. Each begins with two letters,
// its length and a version. They can go on somewhere else on the disc.

#define MAX_AREAS 32                // so that a bad disc cannot keep us busy forever

#define NM_CONTINUE 1
#define NM_CURRENT  2
#define NM_PARENT   4

#define SL_CONTINUE 1
#define SL_CURRENT  2
#define SL_PARENT   4
#define SL_ROOT     8

#define TF_CREATE   0x01
#define TF_MODIFY   0x02
#define TF_ACCESS   0x04
#define TF_ATTRIBUTES 0x08
#define TF_LONG     0x80

struct link {
    char* text;
    usize space;
    u32 size;
    bool component_open;            // the next piece continues this component
};

static u32 number(const u8* p) {
    return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static void add_text(struct link* link, const char* text, usize length) {
    if (link->text && link->size + length < link->space)
        memcpy(link->text + link->size, text, length);

    link->size += length;
}

static void parse_link(struct link* link, const u8* entry, u8 length) {
    for (u32 at = 5; at + 2 <= length;) {
        u8 flags = entry[at], size = entry[at + 1];

        if (at + 2 + size > length) return;

        bool at_root = link->size == 1 && link->text && link->space && link->text[0] == '/';

        if (link->size && !link->component_open && !at_root)
            add_text(link, "/", 1);

        if (flags & SL_ROOT)
            link->size = 0;

        if (flags & SL_ROOT)
            add_text(link, "/", 1);
        else if (flags & SL_CURRENT)
            add_text(link, ".", 1);
        else if (flags & SL_PARENT)
            add_text(link, "..", 2);
        else
            add_text(link, (const char*)entry + at + 2, size);

        link->component_open = flags & SL_CONTINUE;
        at += 2 + size;
    }
}

static void parse_times(struct iso_rock* rock, const u8* entry, u8 length) {
    u8 flags = entry[4];
    u32 size = flags & TF_LONG ? 17 : 7, at = 5;

    // In the order of the bits
    for (u8 bit = 1; bit && bit != TF_LONG; bit <<= 1) {
        if (!(flags & bit)) continue;
        if (at + size > length) return;

        i64 time = flags & TF_LONG ? iso_long_time(entry + at) : iso_time(entry + at);

        if (bit == TF_MODIFY)
            rock->mtime = time;
        else if (bit == TF_ACCESS)
            rock->atime = time;
        else if (bit == TF_ATTRIBUTES)
            rock->ctime = time;

        at += size;
    }
}

static void parse_name(struct iso_rock* rock, const u8* entry, u8 length) {
    if (entry[4] & (NM_CURRENT | NM_PARENT)) return;

    usize size = length - 5;

    if (rock->name_length + size >= sizeof(rock->name))
        size = sizeof(rock->name) - 1 - rock->name_length;

    memcpy(rock->name + rock->name_length, entry + 5, size);
    rock->name_length += size;
    rock->name[rock->name_length] = '\0';
}

int iso_parse_rock(struct super_block* sb, const struct iso_record* record, struct iso_rock* rock, char* target,
                   usize space) {
    struct iso_sb* sbi = ISO_SB(sb);
    // The name is padded so that this starts at an even place
    u32 start = 33 + record->name_length + !(record->name_length & 1);
    const u8* area = (const u8*)record + start;
    u32 size = start < record->length ? record->length - start : 0;
    struct link link = { .text = target, .space = space };
    u8* memory = NULL;
    int error = 0;

    memset(rock, 0, sizeof(*rock));

    if (!sbi->rock) return 0;

    if (size > sbi->rock_skip) {
        area += sbi->rock_skip;
        size -= sbi->rock_skip;
    } else {
        size = 0;
    }

    for (int areas = 0; areas < MAX_AREAS && !error; areas++) {
        u64 next = 0;
        u32 next_size = 0;

        while (size >= 4) {
            u8 length = area[2];

            if (length < 4 || length > size) break;

            u16 name = area[0] << 8 | area[1];

            if (name == ('S' << 8 | 'T')) break;

            if (name == ('C' << 8 | 'E') && length >= 28) {
                next = ((u64)number(area + 4) << sb->blkbits) + number(area + 12);
                next_size = number(area + 20);
            } else if (name == ('P' << 8 | 'X') && length >= 36) {
                rock->has_mode = true;
                rock->mode = number(area + 4);
                rock->nlink = number(area + 12);
                rock->uid = number(area + 20);
                rock->gid = number(area + 28);
            } else if (name == ('P' << 8 | 'N') && length >= 20) {
                u32 high = number(area + 4), low = number(area + 12);

                // Some programs put both numbers into the lower half
                rock->rdev = !high && low > 0xFF ? MKDEV(low >> 8, low & 0xFF) : MKDEV(high, low & MINORMASK);
            } else if (name == ('N' << 8 | 'M') && length > 5) {
                parse_name(rock, area, length);
            } else if (name == ('S' << 8 | 'L') && length > 5) {
                parse_link(&link, area, length);
            } else if (name == ('T' << 8 | 'F') && length > 5) {
                parse_times(rock, area, length);
            } else if (name == ('C' << 8 | 'L') && length >= 12) {
                rock->child = number(area + 4);
            } else if (name == ('R' << 8 | 'E')) {
                rock->hidden = true;
            }

            area += length;
            size -= length;
        }

        if (!next || !next_size) break;

        if (!memory)
            memory = kmalloc(ISO_SECTOR);

        size = next_size < ISO_SECTOR ? next_size : ISO_SECTOR;
        error = memory ? iso_read(sb, next, memory, size) : -ENOMEM;
        area = memory;
    }

    kfree(memory);
    rock->link_size = link.size;

    if (target && space)
        target[link.size < space ? link.size : space - 1] = '\0';

    return error;
}

bool iso_find_rock(struct super_block* sb, const struct iso_record* root) {
    // The first entry of the root directory is itself, and its name is one byte
    const u8* area = (const u8*)root + 34;

    if (root->length < 34 + 7) return false;

    // CD-ROM XA has 14 bytes of its own there
    for (int skip = 0; skip <= 14 && 34 + skip + 7 <= root->length; skip += 14) {
        const u8* p = area + skip;

        if (p[0] == 'S' && p[1] == 'P' && p[2] >= 7 && p[4] == 0xBE && p[5] == 0xEF) {
            ISO_SB(sb)->rock_skip = p[6];
            return true;
        }
    }

    return false;
}
