#include <nucleus/fs/seq_file.h>
#include <nucleus/init.h>
#include "isofs.h"

#define ISOFS_MAGIC 0x9660

#define FIRST_DESCRIPTOR 16         // sector of the session
#define MAX_DESCRIPTORS  100

#define DESCRIPTOR_PRIMARY   1
#define DESCRIPTOR_SECONDARY 2      // with other names, for example Joliet
#define DESCRIPTOR_END       255

struct descriptor {
    u8 type;
    char id[5];                     // "CD001"
    u8 version;
    u8 flags;
    char system[32], volume[32];
    u8 unused[8];
    u32 blocks, blocks_be;
    u8 escapes[32];                 // the character set
    u16 set_size, set_size_be;
    u16 number, number_be;
    u16 block_size, block_size_be;
    u32 path_table_size, path_table_size_be;
    u32 path_tables[4];
    u8 root[34];
} __attribute__((packed));

_Static_assert(__builtin_offsetof(struct descriptor, root) == 156, "bad descriptor layout");

int iso_read(struct super_block* sb, u64 pos, void* buf, usize size) {
    u8* out = buf;

    while (size) {
        u32 offset = pos & (sb->blocksize - 1);
        usize part = sb->blocksize - offset < size ? sb->blocksize - offset : size;
        struct buffer b;
        int error = sb_bread(sb, pos >> sb->blkbits, &b);

        if (error) return error;

        memcpy(out, b.data + offset, part);
        brelse(&b);
        out += part;
        pos += part;
        size -= part;
    }

    return 0;
}

bool iso_same_name(struct super_block* sb, cstr a, cstr b) {
    if (!ISO_SB(sb)->relaxed) return !strcmp(a, b);

    for (;; a++, b++) {
        u8 x = *a, y = *b;

        x += x >= 'A' && x <= 'Z' ? 'a' - 'A' : 0;
        y += y >= 'A' && y <= 'Z' ? 'a' - 'A' : 0;

        if (x != y) return false;
        if (!x) return true;
    }
}

// Options ---------------------------------------------------------------------

static bool set_number(cstr option, cstr name, int base, u32* value, bool* given) {
    usize length = strlen(name);

    if (strncmp(option, name, length) || option[length] != '=' || !parse_u32(option + length + 1, base, value))
        return false;

    *given = true;

    return true;
}

static bool parse_option(struct iso_sb* sbi, cstr option) {
    // What Linux knows, but what makes no difference here
    static const cstr ignored[] = { "cruft", "nocompress", "map=o", "block=2048" };
    static const struct {
        cstr name;
        usize offset;
        bool value;
    } flags[] = {
        { "norock", __builtin_offsetof(struct iso_sb, use_rock), false },
        { "nojoliet", __builtin_offsetof(struct iso_sb, use_joliet), false },
        { "unhide", __builtin_offsetof(struct iso_sb, unhide), true },
        { "showassoc", __builtin_offsetof(struct iso_sb, show_associated), true },
        { "utf8", __builtin_offsetof(struct iso_sb, utf8), true },
        { "iocharset=utf8", __builtin_offsetof(struct iso_sb, utf8), true },
        { "iocharset=iso8859-1", __builtin_offsetof(struct iso_sb, utf8), false },
        { "overriderockperm", __builtin_offsetof(struct iso_sb, override_perm), true },
        { "map=n", __builtin_offsetof(struct iso_sb, map), true },
        { "map=normal", __builtin_offsetof(struct iso_sb, map), true },
        { "map=off", __builtin_offsetof(struct iso_sb, map), false },
        { "check=r", __builtin_offsetof(struct iso_sb, relaxed), true },
        { "check=relaxed", __builtin_offsetof(struct iso_sb, relaxed), true },
        { "check=s", __builtin_offsetof(struct iso_sb, strict), true },
        { "check=strict", __builtin_offsetof(struct iso_sb, strict), true },
    };

    if (set_number(option, "uid", 10, &sbi->uid, &sbi->has_uid) ||
        set_number(option, "gid", 10, &sbi->gid, &sbi->has_gid) ||
        set_number(option, "sbsector", 10, &sbi->session, &sbi->has_session)) return true;

    if (set_number(option, "mode", 8, &sbi->mode, &sbi->has_mode)) {
        sbi->mode &= 0777;
        return true;
    }

    if (set_number(option, "dmode", 8, &sbi->dmode, &sbi->has_dmode)) {
        sbi->dmode &= 0777;
        return true;
    }

    for (usize i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (!strcmp(option, flags[i].name)) {
            *(bool*)((u8*)sbi + flags[i].offset) = flags[i].value;
            return true;
        }
    }

    for (usize i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (!strcmp(option, ignored[i])) return true;
    }

    return false;
}

static int parse_options(struct iso_sb* sbi, cstr text) {
    char* copy = text ? kstrdup(text) : NULL;
    char* save = NULL;
    int error = 0;

    if (!copy) return text ? -ENOMEM : 0;

    for (char* option = strtok_r(copy, ",", &save); option; option = strtok_r(NULL, ",", &save)) {
        if (parse_option(sbi, option)) continue;

        pr_err("isofs: unknown mount option or bad value: %s\n", option);
        error = -EINVAL;
        break;
    }

    kfree(copy);

    return error;
}

static void iso_show_options(struct seq_file* m, struct super_block* sb) {
    struct iso_sb* sbi = ISO_SB(sb);

    if (!sbi->use_rock)
        seq_puts(m, ",norock");
    if (!sbi->use_joliet)
        seq_puts(m, ",nojoliet");

    seq_printf(m, ",check=%s", sbi->relaxed ? "relaxed" : "strict");

    if (!sbi->map)
        seq_puts(m, ",map=off");
    if (sbi->unhide)
        seq_puts(m, ",unhide");
    if (sbi->show_associated)
        seq_puts(m, ",showassoc");
    if (sbi->has_session)
        seq_printf(m, ",sbsector=%u", sbi->session);
    if (sbi->has_uid)
        seq_printf(m, ",uid=%u", sbi->uid);
    if (sbi->has_gid)
        seq_printf(m, ",gid=%u", sbi->gid);
    if (sbi->has_mode)
        seq_printf(m, ",mode=%o", sbi->mode);
    if (sbi->has_dmode)
        seq_printf(m, ",dmode=%o", sbi->dmode);
    if (sbi->override_perm)
        seq_puts(m, ",overriderockperm");

    seq_printf(m, ",iocharset=%s", sbi->utf8 ? "utf8" : "iso8859-1");
}

// Mounting --------------------------------------------------------------------

static void iso_statfs(struct super_block* sb, struct kstatfs* st) {
    st->bsize = sb->blocksize;
    st->blocks = ISO_SB(sb)->blocks;
    st->fsid = sb->dev;
    st->namelen = VFS_NAME_MAX;
}

static void iso_put_super(struct super_block* sb) {
    kfree(ISO_SB(sb));
}

static int iso_remount(struct super_block* sb, u32 flags, cstr text) {
    struct iso_sb unused = *ISO_SB(sb);

    if (!(flags & MS_RDONLY)) return -EROFS;

    return parse_options(&unused, text);
}

static const struct super_operations iso_sops = {
    .evict_inode = iso_evict_inode,
    .put_super = iso_put_super,
    .map_blocks = iso_map_blocks,
    .remount = iso_remount,
    .statfs = iso_statfs,
    .show_options = iso_show_options,
    .same_name = iso_same_name,
};

static bool is_joliet(const struct descriptor* d) {
    return d->escapes[0] == '%' && d->escapes[1] == '/' &&
           (d->escapes[2] == '@' || d->escapes[2] == 'C' || d->escapes[2] == 'E');
}

// Looks for the two root directories
static int read_descriptors(struct super_block* sb, u64* primary, u64* joliet) {
    struct iso_sb* sbi = ISO_SB(sb);
    struct descriptor d;

    for (u32 i = 0; i < MAX_DESCRIPTORS; i++) {
        u64 pos = ((u64)sbi->session + FIRST_DESCRIPTOR + i) * ISO_SECTOR;
        ssize_t length = bdev_read(sb->bdev, pos, &d, sizeof(d));

        if (length < 0) return length;
        if (length != sizeof(d) || memcmp(d.id, "CD001", 5) || d.type == DESCRIPTOR_END) break;

        u64 root = pos + __builtin_offsetof(struct descriptor, root);

        if (d.type == DESCRIPTOR_PRIMARY && !*primary) {
            int error = sb_set_blocksize(sb, d.block_size);

            if (error || d.block_size > ISO_SECTOR) {
                pr_err("isofs: %s: the device cannot do blocks of %u bytes\n", sb->bdev->dev.name, d.block_size);
                return -EINVAL;
            }

            sbi->blocks = d.blocks;
            *primary = root;
        } else if (d.type == DESCRIPTOR_SECONDARY && is_joliet(&d) && !*joliet) {
            *joliet = root;
        }
    }

    return *primary ? 0 : -EINVAL;
}

// Rock Ridge is better than Joliet, which cannot store permissions
static int choose_names(struct super_block* sb, u64 primary, u64 joliet) {
    struct iso_sb* sbi = ISO_SB(sb);
    struct iso_record* record = kmalloc(sizeof(*record));
    u64 pos = primary, found;

    if (!record) return -ENOMEM;

    int result = iso_next_record(sb, &pos, primary + 1, record, &found);

    if (result == 1 && sbi->use_rock) {
        pos = (u64)(record->extent + record->ext_attr_length) << sb->blkbits;
        result = iso_next_record(sb, &pos, pos + 1, record, &found);
        sbi->rock = result == 1 && iso_find_rock(sb, record);
        pos = found;
    }

    kfree(record);

    if (result != 1) return result ? result : -EINVAL;

    sbi->joliet = !sbi->rock && sbi->use_joliet && joliet;
    // The descriptor has no room for permissions, but the first entry of the directory has
    sbi->root = sbi->rock ? pos : sbi->joliet ? joliet : primary;

    // As on Linux, names from Windows are found with any spelling
    if (sbi->joliet && !sbi->strict)
        sbi->relaxed = true;

    return 0;
}

static int fill_super(struct super_block* sb, cstr options) {
    struct gendisk* disk = sb->bdev->disk;
    u64 primary = 0, joliet = 0;
    struct inode* root = NULL;

    // Programs then try again without writing
    if (!(sb->flags & SB_RDONLY)) return -EACCES;

    struct iso_sb* sbi = kzalloc(sizeof(*sbi));
    if (!sbi) return -ENOMEM;

    sb->private_data = sbi;
    sbi->use_rock = sbi->use_joliet = sbi->map = sbi->utf8 = true;

    int error = parse_options(sbi, options);

    if (!error && !sbi->has_session && !sb->bdev->partno && disk->fops->last_session)
        sbi->session = disk->fops->last_session(disk);

    if (!error) {
        error = read_descriptors(sb, &primary, &joliet);

        if (error == -EINVAL && !(sb->flags & SB_SILENT))
            pr_err("isofs: %s: no ISO 9660 file system found\n", sb->bdev->dev.name);
    }

    if (!error)
        error = choose_names(sb, primary, joliet);

    if (!error) {
        sb->s_op = &iso_sops;
        sb->magic = ISOFS_MAGIC;
        sb->max_bytes = INT64_MAX;
        error = iso_iget(sb, sbi->root, &root);
    }

    if (!error && !S_ISDIR(root->mode)) {
        iput(root);
        error = -EINVAL;
    }

    if (!error) {
        sb->root = d_make_root(root);

        if (!sb->root) {
            iput(root);
            error = -ENOMEM;
        }
    }

    if (error) {
        kfree(sbi);
        return error;
    }

    pr_info("isofs: %s: %s\n", sb->bdev->dev.name, sbi->rock ? "Rock Ridge names" : sbi->joliet ? "Joliet names" :
            "plain names");

    return 0;
}

static int iso_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    return mount_bdev(type, flags, source, data, fill_super, out);
}

static struct file_system_type iso_type = { .name = "iso9660", .mount = iso_mount };

static int iso_init(void) {
    return register_filesystem(&iso_type);
}

fs_initcall(iso_init);
