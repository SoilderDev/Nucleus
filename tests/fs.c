// File systems on disks. This formats nothing, but writes to all partitions of
// /dev/sdb, so it does nothing unless the disk starts with the marker that
// tests/run.sh puts there.

#include "check.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/msdos_fs.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/time.h>

#define DISK   "/dev/sdb"
#define MARKER "NUCLEUS FS TESTS"
#define KB     1024L
#define MB     (1024 * 1024L)

static const char* device;
static const char* type;
static char root[64];
static int is_ext, is_ext1, is_msdos, is_exfat;
static struct statfs empty;         // the file system before the tests

static const char* at(const char* name) {
    static char paths[8][512];
    static int next;
    char* path = paths[next++ % 8];

    snprintf(path, sizeof(paths[0]), "%s/%s", root, name);

    return path;
}

static void fill(unsigned char* buf, size_t size, unsigned seed) {
    for (size_t i = 0; i < size; i++) {
        seed = seed * 1103515245 + 12345;
        buf[i] = seed >> 16;
    }
}

static int write_file(const char* path, size_t size, unsigned seed, size_t step) {
    unsigned char* data = malloc(size + 1);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    size_t done = 0;

    fill(data, size, seed);

    while (fd >= 0 && done < size) {
        ssize_t n = write(fd, data + done, size - done < step ? size - done : step);
        if (n <= 0) break;
        done += n;
    }

    free(data);

    return !close(fd) && done == size;
}

static int has_data(const char* path, size_t size, unsigned seed) {
    unsigned char* data = malloc(size + 1);
    unsigned char* found = malloc(size + 1);
    int fd = open(path, O_RDONLY);
    size_t done = 0;
    ssize_t n;

    fill(data, size, seed);

    while (fd >= 0 && (n = read(fd, found + done, size + 1 - done)) > 0)
        done += n;

    int same = fd >= 0 && done == size && !memcmp(data, found, size);

    close(fd);
    free(data);
    free(found);

    return same;
}

static int count_entries(const char* path) {
    DIR* dir = opendir(path);
    int count = 0;

    while (dir && readdir(dir))
        count++;

    if (dir) closedir(dir);

    return dir ? count : -1;
}

static void mount_it(unsigned long flags, const char* options) {
    CHECK(!mount(device, root, type, flags, options));
}

// Whoever reads /proc/<pid>/maps of this process, as tests/dev.c does, uses its
// files for a moment
static int unmount(const char* path) {
    int result;

    for (int i = 0; (result = umount(path)) && errno == EBUSY && i < 100; i++)
        sleep_ms(10);

    return result;
}

static void mount_again(void) {
    CHECK(!unmount(root));
    mount_it(0, NULL);
}

static int has_option(const char* wanted) {
    char line[512];
    int found = 0;
    FILE* f = fopen("/proc/mounts", "r");

    while (f && fgets(line, sizeof(line), f)) {
        char* place = strstr(line, root);
        if (place && place[strlen(root)] == ' ' && strstr(place, wanted)) found = 1;
    }

    if (f) fclose(f);

    return found;
}

static int known(const char* fs) {
    char line[64], name[32];
    int found = 0;
    FILE* f = fopen("/proc/filesystems", "r");

    // Without /proc, assume that everything is there
    if (!f) return 1;

    snprintf(name, sizeof(name), "\t%s\n", fs);
    while (fgets(line, sizeof(line), f)) found |= !strcmp(line, name);
    fclose(f);

    return found;
}

static void test_mount(void) {
    struct statfs s;
    struct stat a, b;
    char other[80];
    const char* other_type = is_ext ? "vfat" : "ext2";

    CHECK(!statfs(root, &s) && s.f_type == (is_ext1 ? 0x137D : is_ext ? 0xEF53 : is_exfat ? 0x2011BAB0 : 0x4D44));
    CHECK(s.f_bfree && s.f_bfree <= s.f_blocks && s.f_bavail <= s.f_bfree && s.f_bsize >= 512);
    CHECK(!stat(root, &a) && !stat("/", &b) && a.st_dev != b.st_dev && S_ISDIR(a.st_mode) && a.st_nlink >= 2);
    CHECK(!stat(device, &b) && a.st_dev == b.st_rdev);
    CHECK(has_option(type) && has_option(is_ext ? "rw" : is_exfat ? "iocharset=utf8" : "codepage=437"));
    CHECK(count_entries(root) == (is_ext ? 3 : 2));

    // The same file system in a second place
    snprintf(other, sizeof(other), "%s-2", root);
    mkdir(other, 0755);
    CHECK(!mount(device, other, type, 0, NULL));
    CHECK(write_file(at("both"), 10, 1, 10));
    strcat(other, "/both");
    CHECK(has_data(other, 10, 1) && !unlink(other));
    FAILS(open(at("both"), O_RDONLY), ENOENT);
    *strrchr(other, '/') = 0;
    CHECK(!unmount(other) && !rmdir(other));
    if (known(other_type)) FAILS(mount(device, root, other_type, 0, NULL), EBUSY);
    FAILS(mount(device, root, type, 0, "nonsense=1"), EBUSY);

    // Not while something uses it
    int fd = open(at("busy"), O_CREAT | O_RDWR, 0644);

    FAILS(umount(root), EBUSY);
    FAILS(mount(NULL, root, NULL, MS_REMOUNT | MS_RDONLY, NULL), EBUSY);
    close(fd);

    CHECK(!mount(NULL, root, NULL, MS_REMOUNT | MS_RDONLY, NULL) && has_option("ro"));
    FAILS(open(at("busy"), O_RDWR), EROFS);
    FAILS(open(at("new"), O_CREAT | O_RDWR, 0644), EROFS);
    FAILS(unlink(at("busy")), EROFS);
    FAILS(mkdir(at("new"), 0755), EROFS);
    CHECK(!mount(NULL, root, NULL, MS_REMOUNT, NULL) && has_option("rw") && !unlink(at("busy")));

    CHECK(!unmount(root));
    FAILS(mount(device, root, type, 0, "nonsense=1"), EINVAL);
    if (known(other_type)) FAILS(mount(device, root, other_type, 0, NULL), EINVAL);
    FAILS(mount("/dev/null", root, type, 0, NULL), ENOTBLK);
    FAILS(mount("/dev/missing", root, type, 0, NULL), ENOENT);
    mount_it(MS_RDONLY, NULL);
    FAILS(open(at("new"), O_CREAT | O_RDWR, 0644), EROFS);
    mount_again();
}

static void test_files(void) {
    static const size_t sizes[] = { 0, 1, 511, 512, 513, 1023, 1024, 1025, 4095, 4096, 4097, 12 * KB, 12 * KB + 1,
                                    48 * KB, 49 * KB, 268 * KB, 269 * KB + 7, 3 * MB + 5 };
    const int count = sizeof(sizes) / sizeof(sizes[0]);
    char name[32];
    struct stat st;

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < count; i++) {
            snprintf(name, sizeof(name), "size%d", i);

            if (!pass) CHECK(write_file(at(name), sizes[i], i, i % 2 ? 1000 : 100000));

            CHECK(has_data(at(name), sizes[i], i));
            CHECK(!stat(at(name), &st) && st.st_size == (off_t)sizes[i] && st.st_blocks * 512 >= st.st_size);
        }

        if (!pass) mount_again();
    }

    for (int i = 0; i < count; i++) {
        snprintf(name, sizeof(name), "size%d", i);
        CHECK(!unlink(at(name)));
    }

    // Appending, and O_DIRECT
    int fd = open(at("append"), O_CREAT | O_RDWR | O_APPEND, 0644);

    CHECK(write(fd, "one", 3) == 3 && pwrite(fd, "two", 3, 0) == 3 && lseek(fd, 0, SEEK_END) == 6);
    CHECK(!fsync(fd) && !fdatasync(fd) && !syncfs(fd));
    close(fd);

    void* direct = NULL;
    CHECK(!posix_memalign(&direct, 4096, 8192));
    memset(direct, 'd', 8192);
    fd = open(at("append"), O_RDWR | O_DIRECT);
    CHECK(write(fd, direct, 8192) == 8192 && pread(fd, direct, 4096, 4096) == 4096 && *(char*)direct == 'd');
    close(fd);
    free(direct);
    CHECK(!unlink(at("append")));
}

static int all_zero(int fd, off_t from, size_t size) {
    char* buf = malloc(size);
    int zero = pread(fd, buf, size, from) == (ssize_t)size;

    for (size_t i = 0; i < size; i++)
        zero = zero && !buf[i];

    free(buf);

    return zero;
}

static void test_truncate(void) {
    struct stat st;
    char c;

    CHECK(write_file(at("cut"), 300 * KB, 9, 300 * KB));
    int fd = open(at("cut"), O_RDWR);

    // What was cut off must not come back
    CHECK(!ftruncate(fd, 5000) && !ftruncate(fd, 20000) && all_zero(fd, 5000, 15000));
    CHECK(pread(fd, &c, 1, 20000) == 0 && !fstat(fd, &st) && st.st_size == 20000);
    CHECK(pwrite(fd, "x", 1, 70001) == 1 && all_zero(fd, 20000, 50001) && pread(fd, &c, 1, 70001) == 1 && c == 'x');
    close(fd);
    mount_again();
    fd = open(at("cut"), O_RDWR);
    CHECK(all_zero(fd, 5000, 65001) && pread(fd, &c, 1, 70001) == 1 && c == 'x');
    CHECK(!ftruncate(fd, 0) && !fstat(fd, &st) && !st.st_size && !st.st_blocks);
    close(fd);
    CHECK(!truncate(at("cut"), 100) && !stat(at("cut"), &st) && st.st_size == 100);

    fd = open(at("cut"), O_RDWR);

    if (is_ext) {
        // Holes, up to where three levels of tables are necessary
        static const off_t places[] = { 13 * KB, 300 * KB, 5 * MB, 70 * MB, 1000 * MB, 5000 * MB };
        int count = is_ext1 ? 5 : 6;

        for (int i = 0; i < count; i++)
            CHECK(pwrite(fd, "hole", 4, places[i]) == 4);

        CHECK(!fstat(fd, &st) && st.st_size == places[count - 1] + 4 && st.st_blocks < 400);
        close(fd);
        mount_again();
        fd = open(at("cut"), O_RDWR);

        for (int i = 0; i < count; i++) {
            char text[4];
            CHECK(pread(fd, text, 4, places[i]) == 4 && !memcmp(text, "hole", 4) && all_zero(fd, places[i] - 100, 100));
        }

        CHECK(!ftruncate(fd, 71 * MB) && !ftruncate(fd, 400 * KB) && pread(fd, &c, 1, 300 * KB) == 1 && c == 'h');
        FAILS(ftruncate(fd, 1L << 50), EFBIG);
    } else {
        FAILS(ftruncate(fd, 4096 * MB), EFBIG);
        FAILS(pwrite(fd, "x", 1, 4096 * MB), EFBIG);
        // A file on exFAT cannot be larger than the whole volume
        FAILS(pwrite(fd, "x", 1, 1024 * MB), is_exfat ? EFBIG : ENOSPC);
        CHECK(!fstat(fd, &st) && st.st_size == 100);
    }

    close(fd);
    CHECK(!unlink(at("cut")));
}

static void test_mmap(void) {
    CHECK(write_file(at("map"), 10000, 3, 10000));

    int fd = open(at("map"), O_RDWR);
    char* map = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char text[8];

    CHECK(map != MAP_FAILED);
    memcpy(map + 5000, "mapped", 6);
    CHECK(pread(fd, text, 6, 5000) == 6 && !memcmp(text, "mapped", 6));
    CHECK(pwrite(fd, "write", 5, 9000) == 5 && !memcmp(map + 9000, "write", 5));
    map[10001] = 'z';               // behind the end, must not be stored
    CHECK(!msync(map, 12288, MS_SYNC) && !munmap(map, 12288));
    CHECK(!ftruncate(fd, 10010) && all_zero(fd, 10000, 10));
    close(fd);
    mount_again();
    fd = open(at("map"), O_RDONLY);
    CHECK(pread(fd, text, 6, 5000) == 6 && !memcmp(text, "mapped", 6) && all_zero(fd, 10000, 10));
    close(fd);
    CHECK(!unlink(at("map")));
}

static void test_directories(void) {
    const int count = 400;
    char name[64];
    struct stat st;

    CHECK(!mkdir(at("dir"), 0755) && !mkdir(at("dir/a"), 0755) && !mkdir(at("dir/b"), 0755));
    CHECK(!stat(at("dir"), &st) && st.st_nlink == 4 && S_ISDIR(st.st_mode));
    CHECK(count_entries(at("dir")) == 4);
    FAILS(mkdir(at("dir"), 0755), EEXIST);
    FAILS(rmdir(at("dir")), ENOTEMPTY);
    FAILS(unlink(at("dir")), EISDIR);

    for (int i = 0; i < count; i++) {
        snprintf(name, sizeof(name), is_msdos ? "dir/a/f%d.txt" : "dir/a/a longer name for file %d.txt", i);
        int fd = open(at(name), O_CREAT | O_EXCL | O_WRONLY, 0644);
        CHECK(fd >= 0 && write(fd, name, 20) == 20);
        close(fd);
    }

    CHECK(count_entries(at("dir/a")) == count + 2);
    FAILS(open(at(name), O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
    mount_again();
    CHECK(count_entries(at("dir/a")) == count + 2);

    // Deleting and creating while it is read
    DIR* dir = opendir(at("dir/a"));
    struct dirent* entry;
    int seen = 0;

    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(name, sizeof(name), "dir/a/%s", entry->d_name);
        CHECK(entry->d_type == (is_ext1 ? DT_UNKNOWN : DT_REG) && !unlink(at(name)));
        seen++;
    }

    closedir(dir);
    CHECK(seen == count && count_entries(at("dir/a")) == 2);

    // Moving
    CHECK(write_file(at("dir/a/one"), 3000, 1, 3000) && write_file(at("dir/b/two"), 500, 2, 500));
    CHECK(!rename(at("dir/a/one"), at("dir/b/two")) && has_data(at("dir/b/two"), 3000, 1));
    FAILS(stat(at("dir/a/one"), &st), ENOENT);
    CHECK(!rename(at("dir/a"), at("dir/b/moved")) && !stat(at("dir"), &st) && st.st_nlink == 3);
    CHECK(!stat(at("dir/b"), &st) && st.st_nlink == 3);
    FAILS(rename(at("dir/b"), at("dir/b/moved/x")), EINVAL);
    mount_again();
    CHECK(!stat(at("dir/b"), &st) && st.st_nlink == 3);

    ino_t parent = st.st_ino;

    CHECK(!stat(at("dir/b/moved/.."), &st) && st.st_ino == parent);
    CHECK(!mkdir(at("dir/empty"), 0755) && !rename(at("dir/b/moved"), at("dir/empty")));
    FAILS(rename(at("dir/empty"), at("dir/b")), ENOTEMPTY);
    FAILS(rename(at("dir/empty"), at("dir/b/two")), ENOTDIR);
    FAILS(rename(at("dir/b/two"), at("dir/empty")), EISDIR);
    CHECK(!rename(at("dir/b/two"), at("two")) && has_data(at("two"), 3000, 1) && !unlink(at("two")));
    CHECK(!rmdir(at("dir/b")) && !rmdir(at("dir/empty")) && !stat(at("dir"), &st) && st.st_nlink == 2);
    CHECK(!rmdir(at("dir")));
    FAILS(stat(at("dir"), &st), ENOENT);
}

static void test_deleted(void) {
    struct stat st;
    char text[4];

    CHECK(write_file(at("gone"), 100 * KB, 4, 100 * KB));
    int fd = open(at("gone"), O_RDWR);

    CHECK(!unlink(at("gone")) && !fstat(fd, &st) && st.st_nlink == 0);
    CHECK(write_file(at("gone"), 2000, 5, 2000));
    CHECK(pwrite(fd, "late", 4, 90 * KB) == 4 && !fsync(fd) && pread(fd, text, 4, 90 * KB) == 4 && !memcmp(text, "late", 4));
    FAILS(umount(root), EBUSY);
    FAILS(mount(NULL, root, NULL, MS_REMOUNT | MS_RDONLY, NULL), EBUSY);
    close(fd);
    CHECK(has_data(at("gone"), 2000, 5) && !unlink(at("gone")));
}

static void test_times(void) {
    struct timespec times[2] = { { 1000000000, 0 }, { 1234567890, 500000000 } };
    struct stat a, b;

    CHECK(write_file(at("times"), 10, 0, 10) && !stat(at("times"), &a) && labs(a.st_mtime - time(NULL)) < 5);
    CHECK(!utimensat(AT_FDCWD, at("times"), times, 0) && !stat(at("times"), &a) && a.st_mtime == 1234567890);
    mount_again();
    CHECK(!stat(at("times"), &b) && b.st_mtime == a.st_mtime && b.st_mtim.tv_nsec == a.st_mtim.tv_nsec);
    CHECK(!is_ext || is_ext1 || b.st_atime == 1000000000);
    CHECK(!unlink(at("times")));
}

static void test_full(void) {
    struct statfs before, s;
    char* block = malloc(MB);
    int fd = open(at("full"), O_CREAT | O_WRONLY, 0644);
    ssize_t n;
    off_t size = 0;
    struct stat st;

    memset(block, 7, MB);
    CHECK(!statfs(root, &before));

    // The last blocks may be fewer than a page needs
    while ((n = write(fd, block, MB)) > 0 || (n = write(fd, block, 512)) > 0)
        size += n;

    CHECK(n < 0 && errno == ENOSPC && !fstat(fd, &st) && st.st_size == size);
    CHECK(!statfs(root, &s) && s.f_bfree * s.f_bsize < 16 * KB);
    FAILS(mkdir(at("no room"), 0755), ENOSPC);
    CHECK(!fsync(fd));
    close(fd);
    CHECK(!unlink(at("full")) && !statfs(root, &s) && s.f_bfree == before.f_bfree);
    free(block);
}

// The room of a deleted file is free at once, even if it is just being written back
static void test_delete_during_sync(void) {
    struct statfs before, s;
    int late = 0;

    CHECK(write_file(at("short"), 200 * KB, 1, 200 * KB) && !unlink(at("short")) && !statfs(root, &before));

    pid_t pid = fork();

    if (!pid) {
        for (;;)
            sync();
    }

    for (int i = 0; i < 100; i++) {
        CHECK(write_file(at("short"), 200 * KB, i, 200 * KB));
        usleep(i * 37 % 3000);
        CHECK(!unlink(at("short")) && !statfs(root, &s));
        late += s.f_bfree != before.f_bfree;
    }

    CHECK(late == 0);
    CHECK(!kill(pid, SIGKILL) && waitpid(pid, NULL, 0) == pid);
}

// Several programs at once, that write, move and delete
static void test_parallel(void) {
    pid_t pids[6];

    for (int i = 0; i < 6; i++) {
        if ((pids[i] = fork())) continue;

        char dir[16], a[40], b[40];
        int ok;

        snprintf(dir, sizeof(dir), "par%d", i);
        ok = !mkdir(at(dir), 0755);

        for (int round = 0; ok && round < 25; round++) {
            size_t size = (round * 7919 + i * 104729) % 90000;

            snprintf(a, sizeof(a), "%s/a%d", dir, round);
            snprintf(b, sizeof(b), "%s/b%d", dir, round % 5);
            ok = write_file(at(a), size, round, 3000) && !rename(at(a), at(b)) && has_data(at(b), size, round);

            if (round % 8 == i) sync();
            if (ok && round % 3 == 0) ok = !unlink(at(b));
        }

        for (int j = 0; j < 5; j++) {
            snprintf(b, sizeof(b), "%s/b%d", dir, j);
            unlink(at(b));
        }

        _exit(!ok || rmdir(at(dir)));
    }

    for (int i = 0; i < 6; i++) {
        int status;
        CHECK(waitpid(pids[i], &status, 0) == pids[i] && !status);
    }
}

// The attributes of chattr
static void test_flags(void) {
    int fd = open(at("hard"), O_RDONLY), flags = 0;

    CHECK(!ioctl(fd, FS_IOC_GETFLAGS, &flags) && !(flags & FS_IMMUTABLE_FL));
    flags |= FS_IMMUTABLE_FL;
    CHECK(!ioctl(fd, FS_IOC_SETFLAGS, &flags));
    FAILS(open(at("hard"), O_RDWR), EPERM);
    FAILS(unlink(at("hard")), EPERM);
    FAILS(chmod(at("hard"), 0600), EPERM);
    FAILS(rename(at("hard"), at("other")), EPERM);
    FAILS(link(at("hard"), at("other")), EPERM);
    flags ^= FS_IMMUTABLE_FL | FS_APPEND_FL;
    CHECK(!ioctl(fd, FS_IOC_SETFLAGS, &flags));
    FAILS(open(at("hard"), O_WRONLY), EPERM);
    FAILS(truncate(at("hard"), 0), EPERM);
    int append = open(at("hard"), O_WRONLY | O_APPEND);
    CHECK(append >= 0 && write(append, "x", 1) == 1);
    close(append);
    flags ^= FS_APPEND_FL;
    CHECK(!ioctl(fd, FS_IOC_SETFLAGS, &flags));
    close(fd);
}

static void test_ext(void) {
    char target[700], text[1024];
    struct stat st, other;
    // The first ext has only 16 bits for owners, and 8 for each half of a device number
    int owner = is_ext1 ? 7000 : 70000, minor = is_ext1 ? 70 : 70000, major = is_ext1 ? 25 : 259;

    // Links
    CHECK(write_file(at("file"), 100, 1, 100) && !link(at("file"), at("hard")));
    CHECK(!stat(at("file"), &st) && !stat(at("hard"), &other) && st.st_ino == other.st_ino && st.st_nlink == 2);
    CHECK(!unlink(at("file")) && has_data(at("hard"), 100, 1) && !stat(at("hard"), &st) && st.st_nlink == 1);
    memset(target, 't', sizeof(target));
    target[699] = 0;
    CHECK(!symlink("hard", at("short")) && !symlink(target, at("long")));
    CHECK(!mknod(at("fifo"), S_IFIFO | 0600, 0) && !mknod(at("null"), S_IFCHR | 0666, makedev(1, 3)));
    CHECK(!mknod(at("big"), S_IFBLK | 0600, makedev(major, minor)));
    CHECK(!chmod(at("hard"), 04751) && !chown(at("hard"), owner, owner + 1) && !chmod(at("hard"), 02751));
    mount_again();
    CHECK(has_data(at("short"), 100, 1) && readlink(at("long"), text, sizeof(text)) == 699 && !memcmp(text, target, 699));
    CHECK(!lstat(at("short"), &st) && S_ISLNK(st.st_mode) && st.st_size == 4);
    CHECK(!stat(at("fifo"), &st) && S_ISFIFO(st.st_mode));
    CHECK(!stat(at("null"), &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3));
    CHECK(!stat(at("big"), &st) && S_ISBLK(st.st_mode) && st.st_rdev == makedev(major, minor));
    CHECK(!stat(at("hard"), &st) && st.st_mode == (S_IFREG | 02751) && st.st_uid == owner);
    CHECK(st.st_gid == owner + 1);

    // A FIFO keeps its data in memory, also when its inode comes from a disk
    int fd = open(at("fifo"), O_RDWR);
    CHECK(write(fd, "pipe", 4) == 4 && read(fd, text, 10) == 4 && !memcmp(text, "pipe", 4));
    close(fd);

    if (is_ext1) {
        FAILS(chown(at("hard"), 70000, 0), EOVERFLOW);
        FAILS(mknod(at("bigger"), S_IFBLK | 0600, makedev(259, 70000)), EINVAL);
    } else {
        test_flags();
    }

    // Directories pass on their group
    CHECK(!mkdir(at("group"), 0755) && !chown(at("group"), 0, 1234) && !chmod(at("group"), 02775));
    CHECK(!mkdir(at("group/sub"), 0755) && !stat(at("group/sub"), &st) && st.st_gid == 1234 && (st.st_mode & S_ISGID));
    CHECK(!rmdir(at("group/sub")) && !rmdir(at("group")));

    static const char* names[] = { "hard", "short", "long", "fifo", "null", "big" };
    for (int i = 0; i < 6; i++) CHECK(!unlink(at(names[i])));
}

static void test_fat(void) {
    struct stat st;
    uint32_t attrs = 0;

    FAILS(symlink("x", at("link")), EPERM);
    FAILS(mknod(at("fifo"), S_IFIFO | 0600, 0), EPERM);
    CHECK(write_file(at("File.txt"), 100, 1, 100));
    FAILS(link(at("File.txt"), at("other")), EPERM);

    // Capitals make no difference
    CHECK(has_data(at("FILE.TXT"), 100, 1) && has_data(at("file.txt"), 100, 1));
    FAILS(open(at("fILE.tXT"), O_CREAT | O_EXCL | O_RDWR, 0644), EEXIST);
    CHECK(!rename(at("File.txt"), at("FILE.txt")) && count_entries(root) == 3 && has_data(at("file.txt"), 100, 1));

    // Only "read-only" can be stored of the mode
    CHECK(!stat(at("file.txt"), &st) && (st.st_mode & 0777) == 0755);
    CHECK(!chmod(at("file.txt"), 0555) && !stat(at("file.txt"), &st) && (st.st_mode & 0777) == 0555);
    mount_again();
    CHECK(!stat(at("file.txt"), &st) && (st.st_mode & 0777) == 0555);
    CHECK(!chmod(at("file.txt"), 0600) && !stat(at("file.txt"), &st) && (st.st_mode & 0777) == 0555);
    FAILS(chmod(at("file.txt"), 04755), EPERM);
    FAILS(chown(at("file.txt"), 5, 5), EPERM);
    CHECK(!chmod(at("file.txt"), 0755) && !chown(at("file.txt"), 0, 0));

    int fd = open(at("file.txt"), O_RDONLY);
    CHECK(!ioctl(fd, FAT_IOCTL_GET_ATTRIBUTES, &attrs) && attrs == ATTR_ARCH);
    attrs = ATTR_HIDDEN | ATTR_RO;
    CHECK(!ioctl(fd, FAT_IOCTL_SET_ATTRIBUTES, &attrs) && !ioctl(fd, FAT_IOCTL_GET_ATTRIBUTES, &attrs));
    CHECK(attrs == (ATTR_HIDDEN | ATTR_RO));
    if (!is_exfat) CHECK(!ioctl(fd, FAT_IOCTL_GET_VOLUME_ID, &attrs) && attrs == 0x12345678);
    close(fd);
    CHECK(!unlink(at("file.txt")));
}

static void test_vfat(void) {
    char name[300];
    struct stat a, b;

    // Long names have a short one as well
    CHECK(write_file(at("A long name.text"), 100, 2, 100) && has_data(at("ALONGN~1.TEX"), 100, 2));
    CHECK(!stat(at("alongn~1.tex"), &a) && !stat(at("a LONG name.text"), &b) && a.st_ino == b.st_ino);
    CHECK(write_file(at("A long name.text2"), 100, 3, 100) && has_data(at("ALONGN~2.TEX"), 100, 3));
    CHECK(count_entries(root) == 4);
    CHECK(!rename(at("alongn~1.tex"), at("alongn~2.tex")) && count_entries(root) == 3);
    mount_again();
    CHECK(has_data(at("A long name.text2"), 100, 2) && !unlink(at("ALONGN~2.TEX")) && count_entries(root) == 2);

    // Other alphabets, and characters outside of the first 65536
    CHECK(write_file(at("Größe → 日本 🙂.txt"), 50, 4, 50));
    mount_again();
    DIR* dir = opendir(root);
    struct dirent* entry;
    int found = 0;
    while ((entry = readdir(dir))) found += !strcmp(entry->d_name, "Größe → 日本 🙂.txt");
    closedir(dir);
    CHECK(found == 1 && has_data(at("Größe → 日本 🙂.TXT"), 50, 4) && !unlink(at("Größe → 日本 🙂.txt")));

    memset(name, 'n', sizeof(name));
    name[255] = 0;
    CHECK(write_file(at(name), 10, 5, 10));
    mount_again();
    CHECK(has_data(at(name), 10, 5) && !unlink(at(name)));

    // Dots at the end do not count
    CHECK(write_file(at("dots..."), 10, 6, 10) && has_data(at("dots"), 10, 6) && !unlink(at("DOTS.")));

    static const char* bad[] = { "a?b", "a:b", "a*b", "a\\b", "a\"b", "a|b", "a<b", "tab\tx", "space ", "\xff\xfe" };
    for (int i = 0; i < 10; i++) FAILS(open(at(bad[i]), O_CREAT | O_RDWR, 0644), EINVAL);

    // How the names look like in small letters
    CHECK(write_file(at("lower.txt"), 1, 1, 1) && write_file(at("UPPER.TXT"), 1, 1, 1));
    CHECK(!unmount(root));
    mount_it(0, "uid=7,gid=8,fmask=0133,dmask=022,shortname=lower,showexec");
    CHECK(has_option("uid=7") && has_option("shortname=lower") && has_option("fmask=0133"));
    CHECK(!stat(at("lower.txt"), &a) && a.st_uid == 7 && a.st_gid == 8 && a.st_mode == (S_IFREG | 0644));
    dir = opendir(root);
    found = 0;
    while ((entry = readdir(dir))) found += !strcmp(entry->d_name, "upper.txt");
    closedir(dir);
    CHECK(found == 1);
    mount_again();
    CHECK(!unlink(at("lower.txt")) && !unlink(at("upper.txt")));
}

static void test_exfat(void) {
    char name[300];
    struct stat a, b;
    struct timespec times[2] = { { 1700000001, 0 }, { 1700000001, 230000000 } };

    // Capital letters of all alphabets are the same as small ones, but stay as they are
    CHECK(write_file(at("Größe → ДА 日本 🙂.txt"), 50, 4, 50));
    mount_again();
    CHECK(!stat(at("GRÖßE → да 日本 🙂.TXT"), &a) && !stat(at("Größe → ДА 日本 🙂.txt"), &b) && a.st_ino == b.st_ino);
    DIR* dir = opendir(root);
    struct dirent* entry;
    int found = 0;
    while ((entry = readdir(dir))) found += !strcmp(entry->d_name, "Größe → ДА 日本 🙂.txt");
    closedir(dir);
    CHECK(found == 1);
    CHECK(!rename(at("Größe → ДА 日本 🙂.txt"), at("größe → ДА 日本 🙂.txt")) && count_entries(root) == 3);
    mount_again();
    CHECK(has_data(at("größe → ДА 日本 🙂.txt"), 50, 4) && !unlink(at("größe → ДА 日本 🙂.txt")));

    // As many entries as possible, across clusters
    memset(name, 'n', sizeof(name));
    name[255] = 0;
    for (int i = 0; i < 40; i++) {
        name[10] = 'a' + i % 20, name[11] = 'a' + i / 20;
        CHECK(write_file(at(name), 10 + i, i, 100));
    }
    mount_again();
    for (int i = 0; i < 40; i++) {
        name[10] = 'A' + i % 20, name[11] = 'a' + i / 20;
        CHECK(has_data(at(name), 10 + i, i) && !unlink(at(name)));
    }

    CHECK(write_file(at("dots..."), 10, 6, 10) && has_data(at("dots"), 10, 6) && !unlink(at("DOTS.")));

    static const char* bad[] = { "a?b", "a:b", "a*b", "a\\b", "a\"b", "a|b", "a<b", "tab\tx", "\xff\xfe" };
    for (int i = 0; i < 9; i++) FAILS(open(at(bad[i]), O_CREAT | O_RDWR, 0644), EINVAL);

    // Two files that grow in turns are in pieces, one that is alone is not
    int one = open(at("one"), O_CREAT | O_RDWR, 0644), two = open(at("two"), O_CREAT | O_RDWR, 0644);
    static char data[40000], back[40000];
    for (int i = 0; i < 20; i++) {
        memset(data, 'a' + i, sizeof(data));
        CHECK(write(one, data, sizeof(data)) == sizeof(data) && write(two, data, sizeof(data)) == sizeof(data));
        fsync(one), fsync(two);
    }
    CHECK(!ftruncate(one, 123456) && !futimens(two, times));
    close(one), close(two);
    mount_again();
    two = open(at("two"), O_RDONLY);
    for (int i = 0; i < 20; i++) {
        memset(data, 'a' + i, sizeof(data));
        CHECK(read(two, back, sizeof(back)) == sizeof(back) && !memcmp(data, back, sizeof(data)));
    }
    close(two);
    CHECK(!stat(at("one"), &a) && a.st_size == 123456 && !stat(at("two"), &b));
    CHECK(b.st_mtim.tv_sec == 1700000001 && b.st_mtim.tv_nsec == 230000000);
    CHECK(!unlink(at("one")) && !unlink(at("two")));

    CHECK(!unmount(root));
    mount_it(0, "uid=7,gid=8,fmask=0133,dmask=022");
    CHECK(has_option("uid=7") && has_option("fmask=0133"));
    mount_again();
}

static void run(const char* partition, const char* fs) {
    struct statfs s;

    device = partition;
    type = fs;
    is_ext = !strncmp(fs, "ext", 3);
    is_ext1 = !strcmp(fs, "ext");
    is_msdos = !strcmp(fs, "msdos");
    is_exfat = !strcmp(fs, "exfat");
    snprintf(root, sizeof(root), "/tmp/fs-%s-%s", strrchr(partition, '/') + 1, fs);
    umask(022);
    CHECK(!mkdir(root, 0755));
    mount_it(0, NULL);
    // UEFI firmware may have kept its variables here
    unlink(at("NvVars"));
    CHECK(!statfs(root, &empty));

    test_mount();
    test_files();
    test_truncate();
    test_mmap();
    test_directories();
    test_deleted();
    test_times();
    test_parallel();
    test_full();
    test_delete_during_sync();

    if (is_ext) test_ext();
    else test_fat();

    if (is_exfat) test_exfat();
    else if (!is_ext && !is_msdos) test_vfat();

    // The root directories on FAT32 and ext2 may have grown
    CHECK(!statfs(root, &s) && s.f_ffree == empty.f_ffree && empty.f_bfree - s.f_bfree < 100);

    // For the check on the host afterwards
    CHECK(write_file(at("remains"), 200 * KB, 77, 5000) && !mkdir(at("sub"), 0755));
    CHECK(write_file(at("sub/data"), 5000, 78, 5000));
    CHECK(!unmount(root) && !rmdir(root));
}

int main(void) {
    static const struct {
        const char* device;
        const char* type;
    } runs[] = {
        { DISK "1", "ext2" }, { DISK "2", "ext2" }, { DISK "3", "vfat" }, { DISK "4", "vfat" }, { DISK "5", "vfat" },
        { DISK "6", "msdos" }, { DISK "7", "ext3" }, { DISK "8", "ext4" }, { DISK "9", "ext4" },
        { DISK "10", "exfat" }, { DISK "11", "exfat" }, { DISK "12", "ext" },
    };
    char marker[sizeof(MARKER)] = { 0 };
    int fd = open(DISK, O_RDONLY);
    int count = sizeof(runs) / sizeof(runs[0]), failed = 0;
    pid_t pids[16] = { 0 };

    if (fd < 0 || read(fd, marker, sizeof(marker) - 1) != sizeof(marker) - 1 || strcmp(marker, MARKER)) {
        dprintf(1, "fs: skipped, " DISK " is not a test disk\n");
        return 0;
    }

    close(fd);

    // All at once
    for (int i = 0; i < count; i++) {
        if (!known(runs[i].type)) {
            dprintf(1, "fs: skipped %s, the kernel does not have it\n", runs[i].type);
            continue;
        }

        fflush(stdout);
        pids[i] = fork();

        if (!pids[i]) {
            char label[32];
            snprintf(label, sizeof(label), "%s %s", runs[i].device, runs[i].type);
            kind = label;
            run(runs[i].device, runs[i].type);
            dprintf(1, "%s: %d checks, %d failed\n", kind, checks, failures);
            _exit(failures != 0);
        }
    }

    for (int i = 0; i < count; i++) {
        int status = 0;
        if (pids[i]) waitpid(pids[i], &status, 0);
        failed |= status;
    }

    return failed != 0;
}
