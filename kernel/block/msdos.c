#include "internal.h"

// The partition table that started with MS-DOS. Four entries are in the first
// sector. One of them can be an extended partition, a chain of further tables
// that each describe one logical partition. Those are numbered from 5 on.

#define TABLE_OFFSET 446
#define MAX_LOGICAL  100

#define TYPE_EXTENDED     0x05
#define TYPE_EXTENDED_LBA 0x0F
#define TYPE_EXTENDED_LINUX 0x85

struct msdos_entry {
    u8 boot;
    u8 chs_start[3];
    u8 type;
    u8 chs_end[3];
    u32 start;                      // in logical blocks
    u32 size;
} __attribute__((packed));

static bool is_table(const u8* sector) {
    return sector[510] == 0x55 && sector[511] == 0xAA;
}

static bool is_extended(const struct msdos_entry* entry) {
    return entry->type == TYPE_EXTENDED || entry->type == TYPE_EXTENDED_LBA || entry->type == TYPE_EXTENDED_LINUX;
}

static void set_uuid(struct parsed_partitions* state, u32 partno, u32 disk) {
    if (partno < state->limit)
        snprintf(state->parts[partno].info.uuid, sizeof(state->parts[partno].info.uuid), "%08x-%02x", disk, partno);
}

static int parse_extended(struct parsed_partitions* state, sector_t first, sector_t size, u32 disk) {
    u32 blocks = bdev_logical_block_size(state->bdev) / SECTOR_SIZE;
    sector_t here = first, here_size = size;
    u32 next = 5;

    for (int i = 0; i < MAX_LOGICAL; i++) {
        struct msdos_entry entries[4];
        u8* sector = read_part_sector(state, here);

        if (!sector) return -EIO;
        if (!is_table(sector)) return 0;

        memcpy(entries, sector + TABLE_OFFSET, sizeof(entries));

        // Usually one logical partition and the link to the next table, but some
        // programs filled in all four
        for (int j = 0; j < 4; j++) {
            sector_t start = (sector_t)entries[j].start * blocks;
            sector_t length = (sector_t)entries[j].size * blocks;

            if (!length || is_extended(&entries[j])) continue;

            // The last two may be garbage
            if (j >= 2 && (start + length > here_size || here + start < first ||
                           here + start + length > first + size)) continue;

            put_partition(state, next, here + start, length);
            set_uuid(state, next, disk);
            next++;
        }

        int link = 0;

        while (link < 4 && !(entries[link].size && is_extended(&entries[link])))
            link++;

        if (link == 4) return 0;

        here = first + (sector_t)entries[link].start * blocks;
        here_size = (sector_t)entries[link].size * blocks;
    }

    return 0;
}

// A FAT file system without partitions has the same signature
static bool is_fat(const u8* sector) {
    u32 sector_size = sector[11] | sector[12] << 8;
    u8 cluster = sector[13];
    u8 media = sector[21];

    return (sector_size == 512 || sector_size == 1024 || sector_size == 2048 || sector_size == 4096) &&
           cluster && !(cluster & (cluster - 1)) && (sector[14] | sector[15]) && sector[16] &&
           (media >= 0xF8 || media == 0xF0);
}

int msdos_partition(struct parsed_partitions* state) {
    struct msdos_entry entries[4];
    u32 blocks = bdev_logical_block_size(state->bdev) / SECTOR_SIZE;
    u32 disk;
    u8* sector = read_part_sector(state, 0);

    if (!sector) return -EIO;
    if (!is_table(sector)) return 0;

    memcpy(entries, sector + TABLE_OFFSET, sizeof(entries));
    memcpy(&disk, sector + 440, sizeof(disk));

    for (int i = 0; i < 4; i++) {
        // Not a table but code
        if (entries[i].boot != 0 && entries[i].boot != 0x80) return is_fat(sector) ? 1 : 0;
    }

#ifdef CONFIG_EFI_PARTITION
    for (int i = 0; i < 4; i++) {
        // This table only protects a GPT, which was found to be damaged
        if (entries[i].type == 0xEE) return 0;
    }
#endif

    for (int i = 0; i < 4; i++) {
        sector_t start = (sector_t)entries[i].start * blocks;
        sector_t size = (sector_t)entries[i].size * blocks;

        if (!size) continue;

        if (is_extended(&entries[i])) {
            // Large enough for a boot loader, but not for a file system that
            // would destroy the logical partitions
            sector_t shown = blocks > 2 ? blocks : 2;

            put_partition(state, i + 1, start, size < shown ? size : shown);
            set_uuid(state, i + 1, disk);
            part_print(state, " <");

            if (parse_extended(state, start, size, disk) < 0)
                pr_warn("%s: cannot read the extended partition\n", state->bdev->dev.name);

            part_print(state, " >");
            continue;
        }

        put_partition(state, i + 1, start, size);
        set_uuid(state, i + 1, disk);
    }

    return 1;
}
