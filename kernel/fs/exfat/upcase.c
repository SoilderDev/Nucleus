#include <nucleus/mem/vmalloc.h>
#include "exfat.h"

// The table of capital letters, which every volume brings along so that all systems agree
// on which names are the same

#define CHARACTERS 65536
#define SKIP 0xFFFF                 // so many characters as the next number says are unchanged

static void use_default(u16* table) {
    for (u32 i = 0; i < CHARACTERS; i++)
        table[i] = (i >= 'a' && i <= 'z') || (i >= 0xE0 && i <= 0xFE && i != 0xF7) ? i - 0x20 : i;
}

static int read_table(struct super_block* sb, const union exfat_entry* entry, u16* table) {
    struct exfat_chain chain = { 0 };
    u64 size = entry->upcase.size;
    u32 sum = 0, at = 0;
    bool skips = false;

    if (!size || size > CHARACTERS * sizeof(u16) || size % 2) return -EINVAL;

    int error = exfat_open_chain(sb, &chain, entry->upcase.start, false, size);

    for (u64 position = 0; !error && position < size; position += sb->blocksize) {
        u32 cluster, count, in_cluster = position % EXFAT_SB(sb)->cluster_size;
        struct buffer b;

        error = exfat_find_cluster(sb, &chain, position >> EXFAT_SB(sb)->cluster_bits, &cluster, &count);

        if (!error)
            error = sb_bread(sb, exfat_cluster_block(EXFAT_SB(sb), cluster) + (in_cluster >> sb->blkbits), &b);

        if (error) break;

        for (u32 i = 0; i < sb->blocksize && position + i < size; i++)
            sum = (sum << 31 | sum >> 1) + b.data[i];

        for (u32 i = 0; i < sb->blocksize / 2 && position + i * 2 < size && at < CHARACTERS; i++) {
            u16 value = ((u16*)b.data)[i];

            if (skips) {
                at += value;
                skips = false;
            } else if (value == SKIP && at != SKIP) {
                skips = true;
            } else {
                table[at++] = value;
            }
        }

        brelse(&b);
    }

    exfat_close_chain(&chain);

    return error ? error : sum == entry->upcase.checksum ? 0 : -EINVAL;
}

int exfat_load_upcase(struct super_block* sb, const union exfat_entry* entry) {
    u16* table = kvzalloc(CHARACTERS * sizeof(u16));

    if (!table) return -ENOMEM;

    for (u32 i = 0; i < CHARACTERS; i++)
        table[i] = i;

    if (!entry || read_table(sb, entry, table)) {
        pr_warn("exfat: %s: the table of capital letters is damaged\n", sb->bdev->dev.name);
        use_default(table);
    }

    EXFAT_SB(sb)->upcase = table;

    return 0;
}
