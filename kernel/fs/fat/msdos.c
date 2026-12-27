#include <nucleus/init.h>
#include "fat.h"

// Names of 8 and 3 characters, without a difference between capitals and small
// letters

static bool is_bad(u8 c) {
    return c < ' ' || strchr("*?<>|\":\\", c);
}

static u8 to_upper(u8 c) {
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

// Longer names are cut off, as DOS does it
static int format_name(cstr name, u8* out) {
    const u8* in = (const u8*)name;
    int used = 0;
    bool space = true;

    memset(out, ' ', FAT_NAME);

    for (; *in && *in != '.'; in++) {
        if (is_bad(*in)) return -EINVAL;
        if (used == 8) continue;

        space = *in == ' ';
        out[used++] = to_upper(*in);
    }

    if (space) return -EINVAL;

    if (out[0] == DELETED)
        out[0] = 0x05;

    if (!*in) return 0;

    for (in++, used = 8; *in && *in != '.' && used < FAT_NAME; in++) {
        if (is_bad(*in)) return -EINVAL;

        space = *in == ' ';
        out[used++] = to_upper(*in);
    }

    return space ? -EINVAL : 0;
}

static int msdos_find(struct inode* dir, cstr name, struct fat_found* out) {
    u8 raw[FAT_NAME];

    // Such a file cannot exist
    if (format_name(name, raw)) return -ENOENT;

    return fat_find_raw(dir, raw, out);
}

static int msdos_add(struct inode* dir, cstr name, struct fat_dirent* entry, struct fat_found* out) {
    int error = format_name(name, entry->name);

    entry->lcase = 0;

    return error ? error : fat_add_entries(dir, entry, 1, out);
}

static bool msdos_same(struct super_block* sb, cstr a, cstr b) {
    u8 raw_a[FAT_NAME], raw_b[FAT_NAME];

    (void)sb;

    return !strcmp(a, b) || (!format_name(a, raw_a) && !format_name(b, raw_b) && !memcmp(raw_a, raw_b, FAT_NAME));
}

static const struct fat_names msdos_names = { .find = msdos_find, .add = msdos_add, .same = msdos_same };

static int fill_super(struct super_block* sb, cstr options) {
    return fat_fill_super(sb, options, &msdos_names, false);
}

static int msdos_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, fill_super, out);
}

static struct file_system_type msdos_type = { .name = "msdos", .mount = msdos_mount };

static int msdos_init(void) {
    return register_filesystem(&msdos_type);
}

fs_initcall(msdos_init);
