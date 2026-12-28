// Makes and checks file systems of the original "ext" from 1992. There are no programs for it
// any more. Written from the headers of Linux 1.0, and shares nothing with the driver.
//
//   ext1 mkfs FILE     the file has its final size already
//   ext1 fsck FILE     1 if anything is wrong

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

typedef uint32_t u32;
typedef uint16_t u16;

struct super {
    u32 ninodes, nzones, firstfreeblock, freeblockscount, firstfreeinode, freeinodescount;
    u32 firstdatazone, log_zone_size, max_size, reserved[5];
    u16 magic;
};

struct inode { u16 mode, uid; u32 size, time; u16 gid, nlinks; u32 zone[12]; };
struct free_inode { u32 count, free[14], next; };
struct free_block { u32 count, free[254], next; };
struct entry { u32 inode; u16 rec_len, name_len; char name[]; };

static char* image;
static struct super* super;
static int errors;
static unsigned char* used;
static u32 *links, *subdirs;

#define BAD(...) (errors++, printf(__VA_ARGS__), putchar('\n'))

static void* block(u32 number) { return image + number * 1024L; }
static struct inode* inode(u32 number) { return (struct inode*)block(2) + number - 1; }

static void mkfs(u32 blocks) {
    u32 inodes = blocks / 4 / 16 * 16;

    memset(block(1), 0, (1 + inodes / 16) * 1024L);
    super->ninodes = inodes;
    super->nzones = blocks;
    super->firstdatazone = 2 + inodes / 16;
    super->max_size = INT32_MAX;
    super->magic = 0x137D;

    // From the end, so that the first ones are used first. The first three have contents.
    for (u32 number = blocks - 1; number >= super->firstdatazone + 2; number--) {
        struct free_block* list = super->firstfreeblock ? block(super->firstfreeblock) : NULL;

        if (list && list->count < 254) {
            list->free[list->count++] = number;
        } else {
            memset(block(number), 0, 1024);
            ((struct free_block*)block(number))->next = super->firstfreeblock;
            super->firstfreeblock = number;
        }
        super->freeblockscount++;
    }

    for (u32 number = inodes; number > 2; number--) {
        struct free_inode* list = super->firstfreeinode ? (void*)inode(super->firstfreeinode) : NULL;

        if (list && list->count < 14) {
            list->free[list->count++] = number;
        } else {
            ((struct free_inode*)inode(number))->next = super->firstfreeinode;
            super->firstfreeinode = number;
        }
        super->freeinodescount++;
    }

    for (u32 i = 0; i < 2; i++) {
        char* data = block(super->firstdatazone + i);
        const char* names[] = { ".", "..", "lost+found" };
        u32 numbers[] = { i + 1, 1, 2 }, lengths[] = { 16, 16, 24 };

        *inode(i + 1) = (struct inode) { .mode = S_IFDIR | (i ? 0700 : 0755), .time = time(NULL), .nlinks = i ? 2 : 3 };
        inode(i + 1)->zone[0] = super->firstdatazone + i;
        memset(data, 0, 1024);

        for (u32 j = 0; j < 3 - i; j++) {
            struct entry* entry = (struct entry*)(data + inode(i + 1)->size);

            *entry = (struct entry) { numbers[j], lengths[j], strlen(names[j]) };
            strcpy(entry->name, names[j]);
            inode(i + 1)->size += lengths[j];
        }
    }
}

static int use(u32 number, const char* what, u32 who) {
    if (number < super->firstdatazone || number >= super->nzones)
        return BAD("%s %u: bad block %u", what, who, number), 0;
    if (used[number]++)
        return BAD("%s %u: block %u is in use twice", what, who, number), 0;

    return 1;
}

// Calls use() for all blocks and stores the numbers of those with data
static void walk(u32 number, int depth, u32 who, u32* map, u32* at, u32 max) {
    u32 span = 1;

    for (int i = 0; i < depth; i++) span *= 256;

    if (!number || !use(number, "inode", who)) {
        *at += span;
        return;
    }

    if (!depth) {
        if (*at >= max) BAD("inode %u: has block %u behind its end", who, *at);
        else map[*at] = number;
        ++*at;
        return;
    }

    for (u32 i = 0; i < 256; i++) walk(((u32*)block(number))[i], depth - 1, who, map, at, max);
}

static void check_dir(u32 number, const u32* map) {
    u32 size = inode(number)->size;
    int count = 0;

    for (u32 at = 0; at < size;) {
        struct entry* entry = (struct entry*)((char*)block(map[at / 1024]) + at % 1024);

        if (!map[at / 1024]) return (void)BAD("directory %u: hole", number);
        if (entry->rec_len < 8 || entry->rec_len % 8 || entry->rec_len < entry->name_len + 8 ||
            at % 1024 + entry->rec_len > 1024 || at + entry->rec_len > size)
            return (void)BAD("directory %u: bad entry at %u", number, at);

        if (entry->inode > super->ninodes) return (void)BAD("directory %u: bad inode %u", number, entry->inode);

        if (entry->inode) {
            struct inode* target = inode(entry->inode);

            if (!target->nlinks) BAD("directory %u: %.*s is deleted", number, entry->name_len, entry->name);
            if (count == 0 && (entry->name_len != 1 || strcmp(entry->name, ".") || entry->inode != number))
                BAD("directory %u: no .", number);
            if (count == 1 && (entry->name_len != 2 || strcmp(entry->name, ".."))) BAD("directory %u: no ..", number);
            if (count > 1 && S_ISDIR(target->mode)) subdirs[number]++;
            links[entry->inode]++;
        }
        count++;
        at += entry->rec_len;
    }
}

static void fsck(u32 blocks) {
    u32 free_blocks = 0, free_inodes = 0;
    unsigned char* free_list;

    if (super->magic != 0x137D || super->nzones > blocks || super->firstdatazone != 2 + (super->ninodes + 15) / 16) {
        BAD("bad superblock");
        return;
    }

    used = calloc(super->nzones, 1);
    free_list = calloc(super->ninodes + 1, 1);
    links = calloc(super->ninodes + 1, 4);
    subdirs = calloc(super->ninodes + 1, 4);

    for (u32 at = super->firstfreeblock; at && use(at, "free list", at); at = ((struct free_block*)block(at))->next) {
        struct free_block* list = block(at);

        if (list->count > 254) { BAD("bad list of free blocks"); break; }
        for (u32 i = 0; i < list->count; i++) use(list->free[i], "free list", at);
        free_blocks += 1 + list->count;
    }

    for (u32 at = super->firstfreeinode; at;) {
        struct free_inode* list = (void*)inode(at);

        if (at > super->ninodes || list->count > 14 || free_list[at]++) { BAD("bad list of free inodes"); break; }
        for (u32 i = 0; i < list->count; i++) {
            u32 number = list->free[i];

            if (!number || number > super->ninodes || free_list[number]++) BAD("bad free inode %u", number);
            else if (inode(number)->nlinks) BAD("free inode %u is in use", number);
        }
        free_inodes += 1 + list->count;
        at = list->next;
    }

    if (free_blocks != super->freeblockscount) BAD("%u free blocks, not %u", free_blocks, super->freeblockscount);
    if (free_inodes != super->freeinodescount) BAD("%u free inodes, not %u", free_inodes, super->freeinodescount);

    for (u32 number = 1; number <= super->ninodes; number++) {
        struct inode* i = inode(number);
        u32 count = (i->size + 1023L) / 1024, at = 0;

        if (free_list[number]) continue;
        if (!i->nlinks) { BAD("inode %u is lost", number); continue; }
        if (!S_ISREG(i->mode) && !S_ISDIR(i->mode) && !S_ISLNK(i->mode)) continue;

        u32* map = calloc(count + 1, 4);
        for (int j = 0; j < 12; j++) walk(i->zone[j], j < 9 ? 0 : j - 8, number, map, &at, count);
        if (S_ISDIR(i->mode)) check_dir(number, map);
        if (S_ISLNK(i->mode) && (!map[0] || strnlen(block(map[0]), 1024) != i->size)) BAD("bad link %u", number);
        free(map);
    }

    for (u32 number = 1; number <= super->ninodes; number++) {
        struct inode* i = inode(number);

        if (free_list[number]) continue;
        if (i->nlinks != links[number]) BAD("inode %u: %u links, not %u", number, links[number], i->nlinks);
        if (S_ISDIR(i->mode) && i->nlinks != subdirs[number] + 2) BAD("directory %u: wrong number of links", number);
    }

    for (u32 number = super->firstdatazone; number < super->nzones; number++)
        if (!used[number]) BAD("block %u is lost", number);
}

int main(int argc, char** argv) {
    struct stat st;
    int fd = argc == 3 ? open(argv[2], O_RDWR) : -1;

    if (fd < 0 || fstat(fd, &st)) return 2;

    image = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (image == MAP_FAILED) return 2;
    super = block(1);

    if (!strcmp(argv[1], "mkfs")) mkfs(st.st_size / 1024);
    else fsck(st.st_size / 1024);

    return errors != 0;
}
