#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/boot/initramfs.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/fs/vfs.h>

#define CPIO_MAGIC "070701"
#define CPIO_MAGIC_CRC "070702"
#define CPIO_END "TRAILER!!!"
#define HEADER_SIZE 110

// Fields of a "newc" header: eight hexadecimal digits each, after the magic
enum {
    C_INO, C_MODE, C_UID, C_GID, C_NLINK, C_MTIME, C_FILESIZE,
    C_MAJ, C_MIN, C_RMAJ, C_RMIN, C_NAMESIZE, C_CHKSUM, C_FIELDS
};

static bool parse_header(const u8* data, u32 out[C_FIELDS]) {
    if (memcmp(data, CPIO_MAGIC, 6) && memcmp(data, CPIO_MAGIC_CRC, 6)) return false;

    for (int i = 0; i < C_FIELDS; i++) {
        out[i] = 0;

        for (int j = 0; j < 8; j++) {
            u8 c = data[6 + i * 8 + j];
            int digit = c >= '0' && c <= '9' ? c - '0' :
                        c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                        c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;

            if (digit < 0) return false;

            out[i] = out[i] << 4 | digit;
        }
    }

    return true;
}

static int write_file(cstr path, const u8* data, usize size, bool create) {
    int fd = vfs_open(path, O_WRONLY | (create ? O_CREAT | O_TRUNC : 0), 0600);
    if (fd < 0) return fd;

    int result = 0;

    while (size && !result) {
        ssize_t written = vfs_write(fd, data, size);

        if (written <= 0) {
            result = written ? written : -ENOSPC;
        } else {
            data += written;
            size -= written;
        }
    }

    vfs_close(fd);

    return result;
}

// Names of files with several links: the archive repeats them with the same
// inode number, and the contents only once
#define LINK_SLOTS 64

static struct {
    u32 ino, maj, min;
    cstr path;
} links[LINK_SLOTS];

static cstr find_link(const u32 h[C_FIELDS], cstr path) {
    if (h[C_NLINK] < 2) return NULL;

    for (int i = 0; i < LINK_SLOTS; i++) {
        if (!links[i].path) {
            links[i].ino = h[C_INO];
            links[i].maj = h[C_MAJ];
            links[i].min = h[C_MIN];
            links[i].path = path;
            return NULL;
        }

        if (links[i].ino == h[C_INO] && links[i].maj == h[C_MAJ] && links[i].min == h[C_MIN])
            return links[i].path;
    }

    return NULL;
}

static int unpack_entry(cstr path, const u32 h[C_FIELDS], const u8* data) {
    mode_t mode = h[C_MODE];
    int result;

    if (S_ISREG(mode)) {
        cstr first = find_link(h, path);

        if (first) {
            result = vfs_link(first, path);
            return result || !h[C_FILESIZE] ? result : write_file(path, data, h[C_FILESIZE], false);
        }

        result = write_file(path, data, h[C_FILESIZE], true);
    } else if (S_ISDIR(mode)) {
        result = vfs_mkdir(path, 0700);

        if (result == -EEXIST)
            result = 0;
    } else if (S_ISLNK(mode)) {
        char target[VFS_NAME_MAX + 1];

        if (h[C_FILESIZE] > VFS_NAME_MAX) return -ENAMETOOLONG;

        memcpy(target, data, h[C_FILESIZE]);
        target[h[C_FILESIZE]] = '\0';

        return vfs_symlink(target, path);
    } else {
        result = vfs_mknod(path, (mode & S_IFMT) | 0600, MKDEV(h[C_RMAJ], h[C_RMIN]));

        // devtmpfs has created most of them already
        if (result == -EEXIST) return 0;
    }

    if (!result)
        result = vfs_chown(path, h[C_UID], h[C_GID]);

    if (!result)
        result = vfs_chmod(path, mode & 07777);

    return result;
}

int unpack_initramfs(const void* start, usize size) {
    const u8* data = start;
    usize pos = 0;
    int count = 0;

    while (pos + HEADER_SIZE <= size) {
        u32 h[C_FIELDS];

        if (!parse_header(data + pos, h)) {
            pr_err("initramfs: bad header at %llu\n", (u64)pos);
            return -EINVAL;
        }

        usize name = pos + HEADER_SIZE;
        usize contents = (name + h[C_NAMESIZE] + 3) & ~3ULL;
        usize end = contents + h[C_FILESIZE];

        if (!h[C_NAMESIZE] || end > size || data[name + h[C_NAMESIZE] - 1]) {
            pr_err("initramfs: truncated\n");
            return -EINVAL;
        }

        cstr path = (cstr)(data + name);

        if (!strcmp(path, CPIO_END)) return count;

        // The root directory itself
        if (strcmp(path, ".")) {
            int result = unpack_entry(path, h, data + contents);

            if (result < 0)
                pr_err("initramfs: cannot create %s: %d\n", path, result);
            else
                count++;
        }

        pos = (end + 3) & ~3ULL;
    }

    pr_err("initramfs: no end marker\n");

    return -EINVAL;
}
