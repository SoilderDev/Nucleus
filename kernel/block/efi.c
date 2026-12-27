#include "internal.h"

// GUID partition tables. The header is in the second block of the disk, with a
// copy in the last one, and both it and the entries have a checksum.

#define GPT_SIGNATURE 0x5452415020494645ULL     // "EFI PART"
#define GPT_HEADER_MIN 92
#define GPT_ENTRY_SIZE 128
#define GPT_MAX_BYTES  (1024 * 1024)

#define MSDOS_TABLE   446
#define TYPE_EFI_GPT  0xEE

struct gpt_header {
    u64 signature;
    u32 revision;
    u32 header_size;
    u32 header_crc;
    u32 reserved;
    u64 my_lba;
    u64 alternate_lba;
    u64 first_usable;
    u64 last_usable;
    u8 disk_guid[16];
    u64 entries_lba;
    u32 entry_count;
    u32 entry_size;
    u32 entries_crc;
} __attribute__((packed));

struct gpt_entry {
    u8 type[16];
    u8 guid[16];
    u64 first;
    u64 last;                       // inclusive
    u64 attributes;
    u16 name[36];                   // UTF-16
} __attribute__((packed));

_Static_assert(sizeof(struct gpt_header) == GPT_HEADER_MIN, "bad gpt_header layout");
_Static_assert(sizeof(struct gpt_entry) == GPT_ENTRY_SIZE, "bad gpt_entry layout");

static u32 crc32(const void* data, usize size) {
    const u8* p = data;
    u32 crc = ~0U;

    while (size--) {
        crc ^= *p++;

        for (int bit = 0; bit < 8; bit++)
            crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320 : 0);
    }

    return ~crc;
}

static u64 last_lba(struct parsed_partitions* state) {
    return bdev_nr_bytes(state->bdev) / bdev_logical_block_size(state->bdev) - 1;
}

static bool read_lba(struct parsed_partitions* state, u64 lba, void* buf, usize size) {
    u64 pos = lba * bdev_logical_block_size(state->bdev);

    return lba <= last_lba(state) && bdev_read(state->bdev, pos, buf, size) == (ssize_t)size;
}

// Whether the old partition table says that there is a new one
static bool has_protective_mbr(struct parsed_partitions* state) {
    u8* sector = read_part_sector(state, 0);

    if (!sector || sector[510] != 0x55 || sector[511] != 0xAA) return false;

    for (int i = 0; i < 4; i++) {
        const u8* entry = sector + MSDOS_TABLE + i * 16;
        u32 start;

        memcpy(&start, entry + 8, sizeof(start));

        if (entry[4] == TYPE_EFI_GPT && start == 1) return true;
    }

    return false;
}

// Reads the header at a block and its entries, which the caller has to free
static struct gpt_entry* read_table(struct parsed_partitions* state, u64 lba, struct gpt_header* header) {
    u32 block = bdev_logical_block_size(state->bdev);
    u8* sector = kmalloc(block);
    bool valid = sector && read_lba(state, lba, sector, block);

    if (valid) {
        memcpy(header, sector, sizeof(*header));
        valid = header->signature == GPT_SIGNATURE && header->header_size >= GPT_HEADER_MIN &&
                header->header_size <= block;
    }

    if (valid) {
        memset(sector + __builtin_offsetof(struct gpt_header, header_crc), 0, sizeof(header->header_crc));
        valid = crc32(sector, header->header_size) == header->header_crc && header->my_lba == lba &&
                header->first_usable <= last_lba(state) && header->last_usable <= last_lba(state) &&
                header->last_usable >= header->first_usable && header->entry_size == GPT_ENTRY_SIZE;
    }

    kfree(sector);

    u64 size = valid ? (u64)header->entry_count * GPT_ENTRY_SIZE : 0;

    if (!size || size > GPT_MAX_BYTES) return NULL;

    struct gpt_entry* entries = kvmalloc(size);

    if (entries && read_lba(state, header->entries_lba, entries, size) &&
        crc32(entries, size) == header->entries_crc) return entries;

    kvfree(entries);

    return NULL;
}

static struct gpt_entry* find_table(struct parsed_partitions* state, struct gpt_header* header) {
    cstr name = state->bdev->dev.name;
    struct gpt_entry* entries = read_table(state, 1, header);

    if (entries) {
        // Common after a disk image was made larger, and harmless
        if (header->alternate_lba != last_lba(state))
            pr_warn("%s: the backup GPT is not at the end of the disk\n", name);

        return entries;
    }

    // Try where the damaged header says the copy is, and then the usual place
    if (header->signature == GPT_SIGNATURE)
        entries = read_table(state, header->alternate_lba, header);

    if (!entries)
        entries = read_table(state, last_lba(state), header);

    if (entries)
        pr_warn("%s: the primary GPT is damaged, using the backup\n", name);

    return entries;
}

static void format_guid(const u8 guid[16], char* out, usize size) {
    // The first three groups are little-endian numbers
    static const u8 order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    usize pos = 0;

    for (int i = 0; i < 16; i++)
        pos += snprintf(out + pos, size - pos, i == 4 || i == 6 || i == 8 || i == 10 ? "-%02x" : "%02x",
                        guid[order[i]]);
}

static void format_name(const struct gpt_entry* entry, char* out, usize size) {
    usize pos = 0;

    for (int i = 0; i < 36 && pos + 3 < size; i++) {
        u16 c;

        memcpy(&c, (const u8*)entry + __builtin_offsetof(struct gpt_entry, name) + i * 2, sizeof(c));

        if (!c) break;

        if (c < 0x20 || c == 0x7F) {
            out[pos++] = '!';
        } else if (c < 0x80) {
            out[pos++] = c;
        } else if (c < 0x800) {
            out[pos++] = 0xC0 | c >> 6;
            out[pos++] = 0x80 | (c & 0x3F);
        } else if (c >= 0xD800 && c < 0xE000) {
            out[pos++] = '!';       // half of a character outside the common ones
        } else {
            out[pos++] = 0xE0 | c >> 12;
            out[pos++] = 0x80 | (c >> 6 & 0x3F);
            out[pos++] = 0x80 | (c & 0x3F);
        }
    }

    out[pos] = '\0';
}

int efi_partition(struct parsed_partitions* state) {
    static const u8 unused[16] = { 0 };
    struct gpt_header header = { 0 };

    if (!has_protective_mbr(state)) return 0;

    struct gpt_entry* entries = find_table(state, &header);
    if (!entries) return 0;

    u32 blocks = bdev_logical_block_size(state->bdev) / SECTOR_SIZE;

    for (u32 i = 0; i < header.entry_count && i + 1 < state->limit; i++) {
        const struct gpt_entry* entry = &entries[i];

        if (!memcmp(entry->type, unused, sizeof(unused)) || entry->first > last_lba(state) ||
            entry->last > last_lba(state) || entry->last < entry->first) continue;

        put_partition(state, i + 1, entry->first * blocks, (entry->last - entry->first + 1) * blocks);
        format_guid(entry->guid, state->parts[i + 1].info.uuid, sizeof(state->parts[i + 1].info.uuid));
        format_name(entry, state->parts[i + 1].info.name, sizeof(state->parts[i + 1].info.name));
    }

    kvfree(entries);

    return 1;
}
