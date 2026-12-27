#include <nucleus/init.h>
#include <nucleus/time/timer.h>
#include "fat.h"

// Long names, as Windows 95 brought them: they are in extra slots before the
// entry, which also gets a short name for older programs

// Dots at the end do not count
static usize name_length(cstr name) {
    usize length = strlen(name);

    while (length && name[length - 1] == '.')
        length--;

    return length;
}

static u8 fold(u8 c) {
    return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
}

static bool vfat_same(struct super_block* sb, cstr a, cstr b) {
    usize length = name_length(a);

    (void)sb;

    if (name_length(b) != length) return false;

    for (usize i = 0; i < length; i++) {
        if (fold(a[i]) != fold(b[i])) return false;
    }

    return true;
}

static int vfat_find(struct inode* dir, cstr name, struct fat_found* out) {
    if (!name_length(name)) return -ENOENT;

    struct fat_reader* r = fat_reader_open(dir);
    off_t offset = 0;
    int result = -ENOMEM;

    while (r && (result = fat_read_entry(r, &offset, out)) == 1) {
        if (vfat_same(dir->sb, fat_long_name(r), name) || vfat_same(dir->sb, fat_short_name(r), name)) break;
    }

    fat_reader_close(r);

    return result == 1 ? 0 : result ? result : -ENOENT;
}

// Short names ---------------------------------------------------------------------

struct short_info {
    bool lower, upper;              // all letters are
    bool valid;                     // nothing had to be replaced
};

// The byte for a character, or 0 to leave it out
static u8 to_short_char(struct fat_sb* sbi, u16 c, struct short_info* info) {
    if (c == '.' || c == ' ') {
        info->valid = false;
        return 0;
    }

    int byte = c < 0x80 && strchr("[];,+=", c) ? -1 : fat_to_codepage(sbi->codepage, c);

    if (byte < 0) {
        info->valid = false;
        return '_';
    }

    if (byte >= 0x7F)
        info->lower = info->upper = false;

    u8 upper = fat_upper(sbi->codepage, byte);

    if (upper >= 'A' && upper <= 'Z') {
        if (upper == byte)
            info->lower = false;
        else
            info->upper = false;
    }

    return upper;
}

static bool exists(struct inode* dir, const u8* name, int* error) {
    struct fat_found found;
    int result = fat_find_raw(dir, name, &found);

    if (result && result != -ENOENT)
        *error = result;

    return !result;
}

// Chooses a free short name like Windows does: LONGNA~1.TXT. Returns 1 if it says
// everything, so that no long one is necessary.
static int create_short_name(struct inode* dir, const u16* name, usize length, u8* out, u8* lcase) {
    struct fat_sb* sbi = FAT_SB(dir->sb);
    struct short_info base = { true, true, true }, ext = { true, true, true };
    usize dot = length, base_end = length;
    int base_length = 0, ext_length = 0;
    bool fits = true;
    int error = 0;

    while (dot && name[dot - 1] != '.')
        dot--;

    // Now it is where the extension starts, or 0. Names like "..test" have none.
    if (dot && dot < length) {
        usize i = 0;

        while (i < dot - 1 && (name[i] == '.' || name[i] == ' '))
            i++;

        if (i < dot - 1)
            base_end = dot - 1;
    }

    memset(out, ' ', FAT_NAME);
    *lcase = 0;

    for (usize i = 0; i < base_end; i++) {
        u8 c = to_short_char(sbi, name[i], &base);

        if (!c) continue;

        out[base_length++] = c;

        if (base_length == 8) {
            fits = i + 1 == base_end;
            break;
        }
    }

    if (!base_length) return -EINVAL;

    for (usize i = base_end + 1; i < length; i++) {
        u8 c = to_short_char(sbi, name[i], &ext);

        if (!c) continue;

        out[8 + ext_length++] = c;

        if (ext_length == 3) {
            fits = fits && i + 1 == length;
            break;
        }
    }

    if (out[0] == DELETED)
        out[0] = 0x05;

    if (fits && base.valid && ext.valid) {
        if (exists(dir, out, &error)) return -EEXIST;
        if (error) return error;
        if (sbi->shortname & SHORT_CREATE_WIN95) return base.upper && ext.upper;

        if ((base.upper || base.lower) && (ext.upper || ext.lower)) {
            *lcase = (base.upper ? 0 : LCASE_BASE) | (ext.upper ? 0 : LCASE_EXT);
            return 1;
        }

        return 0;
    }

    if (!sbi->numtail && !exists(dir, out, &error)) return error;

    if (base_length > 6) {
        base_length = 6;
        out[7] = ' ';
    }

    out[base_length] = '~';

    for (int i = 1; i < 10; i++) {
        out[base_length + 1] = '0' + i;

        if (!exists(dir, out, &error)) return error;
    }

    // Trying the numbers in order would take long with many similar names
    u32 number = timer_ticks();

    if (base_length > 2) {
        base_length = 2;
        out[7] = ' ';
    }

    out[base_length + 4] = '~';
    out[base_length + 5] = '1' + (number >> 16 & 7);

    for (u32 tries = 0; tries < 0x10000; tries++, number -= 11) {
        for (int i = 0; i < 4; i++)
            out[base_length + i] = "0123456789ABCDEF"[number >> (12 - i * 4) & 15];

        if (!exists(dir, out, &error)) return error;
    }

    return -EEXIST;
}

static int vfat_add(struct inode* dir, cstr name, struct fat_dirent* entry, struct fat_found* out) {
    usize bytes = name_length(name);

    if (!bytes) return -ENOENT;

    u16* units = kmalloc((FAT_MAX_LONG + 1) * sizeof(u16));
    char* copy = kstrdup(name);
    struct fat_dirent* slots = kcalloc(FAT_LONG_SLOTS + 1, sizeof(*slots));
    int length = -ENOMEM;

    if (units && copy && slots) {
        copy[bytes] = '\0';
        length = fat_name_to_utf16(FAT_SB(dir->sb), copy, units, FAT_MAX_LONG);
    }

    int result = length < 0 ? length : 0;

    for (int i = 0; i < length; i++) {
        if (units[i] < 0x20 || (units[i] < 0x80 && strchr("*?<>|\":/\\", units[i])))
            result = -EINVAL;
    }

    if (!result && units[length - 1] == ' ')
        result = -EINVAL;

    if (!result)
        result = create_short_name(dir, units, length, entry->name, &entry->lcase);

    if (result >= 0) {
        u32 count = result ? 0 : (length + FAT_CHARS_PER_SLOT - 1) / FAT_CHARS_PER_SLOT;
        u8 checksum = fat_checksum(entry->name);

        for (u32 i = 0; i < count; i++) {
            struct fat_long* slot = (struct fat_long*)&slots[count - 1 - i];
            u16 part[FAT_CHARS_PER_SLOT];

            for (int j = 0; j < FAT_CHARS_PER_SLOT; j++) {
                int at = i * FAT_CHARS_PER_SLOT + j;

                part[j] = at < length ? units[at] : at == length ? 0 : 0xFFFF;
            }

            slot->id = (i + 1) | (i + 1 == count ? 0x40 : 0);
            slot->attr = ATTR_LONG;
            slot->checksum = checksum;
            memcpy(slot->name0_4, part, sizeof(slot->name0_4));
            memcpy(slot->name5_10, part + 5, sizeof(slot->name5_10));
            memcpy(slot->name11_12, part + 11, sizeof(slot->name11_12));
        }

        slots[count] = *entry;
        result = fat_add_entries(dir, slots, count + 1, out);
    }

    kfree(slots);
    kfree(copy);
    kfree(units);

    return result;
}

static const struct fat_names vfat_names = { .find = vfat_find, .add = vfat_add, .same = vfat_same };

static int fill_super(struct super_block* sb, cstr options) {
    return fat_fill_super(sb, options, &vfat_names, true);
}

static int vfat_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, fill_super, out);
}

static struct file_system_type vfat_type = { .name = "vfat", .mount = vfat_mount };

static int vfat_init(void) {
    return register_filesystem(&vfat_type);
}

fs_initcall(vfat_init);
