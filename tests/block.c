// Block devices and partitions. This overwrites /dev/sda, so it does nothing
// unless the disk starts with the marker that tests/run.sh puts there.

#include "check.h"

#include <fcntl.h>
#include <linux/blkpg.h>
#include <linux/fs.h>
#include <linux/hdreg.h>
#include <linux/netlink.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>

#define DISK   "/dev/sda"
#define MARKER "NUCLEUS TEST DISK"
#define SECTOR 512
#define MB     (1024 * 1024L)

static uint64_t disk_size;

static void read_file(const char* path, char* buf, size_t size) {
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, buf, size - 1);

    CHECK(fd >= 0);
    buf[n > 0 ? n : 0] = 0;
    close(fd);
}

static void* direct_buffer(size_t size) {
    void* p = NULL;
    CHECK(!posix_memalign(&p, 4096, size));
    memset(p, 0, size);
    return p;
}

// Whether the disk itself has these bytes
static int on_disk(const char* path, off_t pos, const void* data, size_t size) {
    int fd = open(path, O_RDONLY | O_DIRECT);
    off_t start = pos / 4096 * 4096;
    size_t length = (pos - start + size + 4095) / 4096 * 4096;
    char* buf = direct_buffer(length);
    int same = pread(fd, buf, length, start) == (ssize_t)length && !memcmp(buf + (pos - start), data, size);

    free(buf);
    close(fd);

    return same;
}

static void fill(unsigned char* buf, size_t size, unsigned seed) {
    for (size_t i = 0; i < size; i++) {
        seed = seed * 1103515245 + 12345;
        buf[i] = seed >> 16;
    }
}

// Start and size of a partition in sectors, or 0
static int partition(int number, long* start, long* size) {
    char path[32];
    unsigned long sectors = 0;
    struct hd_geometry geo = { 0 };

    snprintf(path, sizeof(path), DISK "%d", number);

    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;

    CHECK(!ioctl(fd, BLKGETSIZE, &sectors));
    CHECK(!ioctl(fd, HDIO_GETGEO, &geo));
    close(fd);
    *start = geo.start;
    *size = sectors;

    return 1;
}

static int is_partition(int number, long start, long size) {
    long at, length;
    return partition(number, &at, &length) && at == start && length == size;
}

static int rescan(void) {
    int fd = open(DISK, O_RDONLY);
    int result = ioctl(fd, BLKRRPART);
    int error = errno;

    close(fd);
    errno = error;

    return result;
}

static void test_info(void) {
    char text[8192], line[64];
    struct stat st;
    int fd = open(DISK, O_RDONLY);
    int value = 0;
    unsigned int block = 0;
    unsigned long sectors = 0;
    unsigned short words[256];
    struct hd_geometry geo;

    CHECK(!fstat(fd, &st) && S_ISBLK(st.st_mode) && st.st_rdev == makedev(8, 0) && st.st_size == 0);
    CHECK(disk_size % MB == 0 && lseek(fd, 0, SEEK_END) == (off_t)disk_size);
    FAILS(lseek(fd, 1, SEEK_END), EINVAL);
    FAILS(lseek(fd, -1, SEEK_SET), EINVAL);
    CHECK(!ioctl(fd, BLKGETSIZE, &sectors) && sectors == disk_size / SECTOR);
    CHECK(!ioctl(fd, BLKSSZGET, &value) && value == SECTOR);
    CHECK(!ioctl(fd, BLKPBSZGET, &block) && block >= SECTOR);
    CHECK(!ioctl(fd, BLKIOMIN, &block) && block >= SECTOR);
    CHECK(!ioctl(fd, BLKBSZGET, &value) && value == 4096);
    CHECK(!ioctl(fd, BLKROGET, &value) && value == 0);
    CHECK(!ioctl(fd, BLKALIGNOFF, &value) && value == 0);
    CHECK(!ioctl(fd, BLKSECTGET, words) && words[0] >= 8);
    CHECK(!ioctl(fd, BLKRAGET, &sectors) && sectors == 256);
    CHECK(!ioctl(fd, BLKROTATIONAL, words) && words[0] <= 1);
    CHECK(!ioctl(fd, HDIO_GETGEO, &geo) && geo.heads == 255 && geo.sectors == 63 && geo.start == 0);
    CHECK(!ioctl(fd, HDIO_GET_IDENTITY, words) && (words[60] | words[61] << 16) == (long)(disk_size / SECTOR));
    FAILS(ioctl(fd, 0x12FF, 0), ENOTTY);
    FAILS(ioctl(fd, BLKGETSIZE64, 1), EFAULT);
    FAILS(ioctl(fd, BLKDISCARD, 0), EBADF);
    FAILS(write(fd, text, 1), EBADF);
    CHECK(!ioctl(fd, BLKFLSBUF, 0));
    close(fd);

    read_file("/proc/partitions", text, sizeof(text));
    snprintf(line, sizeof(line), "   8        0 %10lu sda\n", (long)disk_size / 1024);
    CHECK(!strncmp(text, "major minor  #blocks  name\n\n", 28) && strstr(text, line));
    read_file("/proc/devices", text, sizeof(text));
    CHECK(strstr(text, "\nBlock devices:\n") && strstr(text, "\n  8 sd\n") && strstr(text, "\n259 blkext\n"));
    read_file("/proc/diskstats", text, sizeof(text));

    char* stats = strstr(text, "   8       0 sda ");
    unsigned long ios = 0, merges, read_sectors = 0;

    CHECK(stats && sscanf(stats + 17, "%lu %lu %lu", &ios, &merges, &read_sectors) == 3 && ios && read_sectors);

    FAILS(open(DISK "/x", O_RDONLY), ENOTDIR);
    CHECK(!mknod("none", S_IFBLK | 0600, makedev(8, 255)));
    FAILS(open("none", O_RDONLY), ENXIO);
    unlink("none");
}

static void test_rw(void) {
    size_t size = 3 * MB + 777;
    unsigned char* data = malloc(size);
    unsigned char* back = malloc(size);
    int fd = open(DISK, O_RDWR);
    off_t pos = 5 * MB + 123;

    fill(data, size, 1);
    CHECK(pwrite(fd, data, size, pos) == (ssize_t)size);
    CHECK(pread(fd, back, size, pos) == (ssize_t)size && !memcmp(data, back, size));
    CHECK(!fsync(fd));
    CHECK(on_disk(DISK, pos, data, size));

    // Dropped from the cache and read again
    CHECK(!ioctl(fd, BLKFLSBUF, 0));
    memset(back, 0, size);
    CHECK(pread(fd, back, size, pos) == (ssize_t)size && !memcmp(data, back, size));

    // One byte leaves its neighbours alone
    unsigned char c = data[9999] ^ 0xFF;
    CHECK(!ioctl(fd, BLKFLSBUF, 0));
    CHECK(pwrite(fd, &c, 1, pos + 9999) == 1);
    data[9999] = c;
    CHECK(!fdatasync(fd) && on_disk(DISK, pos, data, size));

    // The end
    CHECK(pread(fd, back, 100, disk_size) == 0);
    CHECK(pread(fd, back, 100, disk_size - 10) == 10);
    CHECK(pwrite(fd, data, 100, disk_size - 10) == 10);
    FAILS(pwrite(fd, data, 1, disk_size), ENOSPC);
    CHECK(pwrite(fd, data, 0, disk_size) == 0);
    close(fd);

    // Past the cache
    unsigned char* direct = direct_buffer(MB);
    int raw = open(DISK, O_RDWR | O_DIRECT);

    CHECK(raw >= 0 && (fcntl(raw, F_GETFL) & O_DIRECT));
    CHECK(pread(raw, direct, 65536, pos / 4096 * 4096 + 4096) == 65536);
    CHECK(!memcmp(direct, data + 4096 - pos % 4096, 65536));
    FAILS(pread(raw, direct, 100, 0), EINVAL);
    FAILS(pread(raw, direct, 512, 100), EINVAL);
    CHECK(pread(raw, direct, 4096, disk_size - 512) == 512);

    fd = open(DISK, O_RDWR);
    CHECK(pread(fd, back, MB, 20 * MB) == MB);
    fill(direct, MB, 2);
    CHECK(pwrite(raw, direct, MB, 20 * MB) == MB);
    CHECK(pread(fd, back, MB, 20 * MB) == MB && !memcmp(back, direct, MB));

    // Changes in the cache are visible past it
    CHECK(pwrite(fd, "cached", 6, 20 * MB) == 6);
    CHECK(pread(raw, direct, 512, 20 * MB) == 512 && !memcmp(direct, "cached", 6));
    CHECK(!fcntl(raw, F_SETFL, 0) && pread(raw, direct, 100, 100) == 100);

    int through = open(DISK, O_WRONLY | O_SYNC);
    CHECK(pwrite(through, "synced", 6, 21 * MB) == 6 && on_disk(DISK, 21 * MB, "synced", 6));
    close(through);

    uint64_t range[2] = { 20 * MB + 512, 128 * 1024 };
    memset(back, 0, MB);
    CHECK(!ioctl(fd, BLKZEROOUT, range));
    CHECK(pread(fd, direct, 128 * 1024, 20 * MB + 512) == 128 * 1024 && !memcmp(direct, back, 128 * 1024));
    CHECK(on_disk(DISK, 20 * MB + 512, back, 128 * 1024));
    range[0] = 100;
    FAILS(ioctl(fd, BLKZEROOUT, range), EINVAL);
    FAILS(ioctl(fd, BLKDISCARD, range), EOPNOTSUPP);

    int on = 1, off = 0;
    CHECK(!ioctl(fd, BLKROSET, &on) && !ioctl(fd, BLKROGET, &range[0]) && (int)range[0] == 1);
    FAILS(pwrite(fd, "x", 1, 0), EPERM);
    CHECK(!ioctl(fd, BLKROSET, &off) && pwrite(fd, "N", 1, 0) == 1);

    FAILS(open("/dev/null", O_RDONLY | O_DIRECT), EINVAL);
    close(raw);
    close(fd);
    sync();
    free(direct);
    free(data);
    free(back);
}

static void test_map(void) {
    int fd = open(DISK, O_RDWR);
    char c[8];
    off_t pos = 24 * MB;
    char* map = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pos);
    char* copy = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, pos);

    CHECK(map != MAP_FAILED && copy != MAP_FAILED);
    CHECK(pwrite(fd, "written", 7, pos) == 7 && !memcmp(map, "written", 7) && !memcmp(copy, "written", 7));
    strcpy(map + 5000, "mapped");
    copy[0] = 'X';
    CHECK(pread(fd, c, 6, pos + 5000) == 6 && !memcmp(c, "mapped", 6));
    CHECK(map[0] == 'w');
    CHECK(!msync(map, 65536, MS_SYNC) && on_disk(DISK, pos + 5000, "mapped", 6));

    // Changes after the page was written back count too
    strcpy(map + 5000, "again!");
    CHECK(!fsync(fd) && on_disk(DISK, pos + 5000, "again!", 6));
    strcpy(map + 5000, "atlast");
    munmap(map, 65536);
    munmap(copy, 4096);
    close(fd);
    CHECK(on_disk(DISK, pos + 5000, "atlast", 6) && on_disk(DISK, pos, "written", 7));

    CHECK(KILLED(CHILD(
        int f = open(DISK, O_RDONLY);
        volatile char* p = mmap(NULL, 8192, PROT_READ, MAP_SHARED, f, disk_size - 4096);
        (void)p[4095];
        (void)p[4096]), SIGBUS));
    CHECK(EXITED(CHILD(
        int f = open(DISK, O_RDONLY);
        FAILS(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0), EACCES)), 0));
}

// MBR -------------------------------------------------------------------------

static void mbr_entry(unsigned char* sector, int index, int type, uint32_t start, uint32_t size) {
    unsigned char* e = sector + 446 + index * 16;

    memset(e, 0, 16);
    e[4] = type;
    memcpy(e + 8, &start, 4);
    memcpy(e + 12, &size, 4);
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

static void put_sector(long sector, const void* data) {
    int fd = open(DISK, O_WRONLY);
    CHECK(pwrite(fd, data, SECTOR, sector * SECTOR) == SECTOR);
    close(fd);
}

static void test_mbr(void) {
    unsigned char s[SECTOR] = { 0 };
    char text[8192];
    long end = disk_size / SECTOR;
    struct stat st;

    memcpy(s + 440, "\x78\x56\x34\x12", 4);
    mbr_entry(s, 0, 0x83, 2048, 20480);
    mbr_entry(s, 1, 0x05, 40960, 40960);
    mbr_entry(s, 2, 0x0C, 81920, 1 << 30);          // too long, so it is cut
    mbr_entry(s, 3, 0x83, end + 5, 100);            // not on the disk
    put_sector(0, s);

    // Two logical partitions; the links are relative to the first table
    memset(s, 0, sizeof(s));
    mbr_entry(s, 0, 0x83, 2048, 8192);
    mbr_entry(s, 1, 0x05, 16384, 16384);
    put_sector(40960, s);
    memset(s, 0, sizeof(s));
    mbr_entry(s, 0, 0x82, 63, 1000);
    put_sector(40960 + 16384, s);

    CHECK(!rescan());
    CHECK(is_partition(1, 2048, 20480));
    CHECK(is_partition(2, 40960, 2));
    CHECK(is_partition(3, 81920, end - 81920));
    CHECK(access(DISK "4", F_OK));
    CHECK(is_partition(5, 40960 + 2048, 8192));
    CHECK(is_partition(6, 40960 + 16384 + 63, 1000));
    CHECK(access(DISK "7", F_OK));
    CHECK(!stat(DISK "5", &st) && st.st_rdev == makedev(8, 5) && (st.st_mode & 07777) == 0600);
    read_file("/proc/partitions", text, sizeof(text));
    CHECK(strstr(text, "   8        1      10240 sda1\n   8        2          1 sda2\n"));

    // A partition is a window on the disk. Its cache is not that of the disk.
    int fd = open(DISK "1", O_RDWR);
    CHECK(pwrite(fd, "inside", 6, 4096) == 6 && !fsync(fd));
    CHECK(on_disk(DISK, 2048L * SECTOR + 4096, "inside", 6));
    CHECK(lseek(fd, 0, SEEK_END) == 20480L * SECTOR);
    FAILS(pwrite(fd, "x", 1, 20480L * SECTOR), ENOSPC);
    FAILS(ioctl(fd, BLKRRPART), EINVAL);

    // In use
    FAILS(rescan(), EBUSY);
    close(fd);
    CHECK(!rescan());

    // A FAT file system without partitions: its code is no table
    memset(s, 0, sizeof(s));
    memcpy(s + 11, "\x00\x02\x04\x01\x00\x02", 6);
    s[21] = 0xF8;
    memset(s + 446, 0x33, 64);
    s[510] = 0x55;
    s[511] = 0xAA;
    put_sector(0, s);
    CHECK(!rescan() && access(DISK "1", F_OK));

    memset(s, 0, sizeof(s));
    put_sector(0, s);
    CHECK(!rescan() && access(DISK "1", F_OK));
}

// GPT -------------------------------------------------------------------------

#define ENTRIES 128

static uint32_t crc32(const void* data, size_t size) {
    uint32_t crc = ~0U;
    for (const unsigned char* p = data; size--; p++) {
        crc ^= *p;
        for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320 : 0);
    }
    return ~crc;
}

static void put32(unsigned char* p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(unsigned char* p, uint64_t v) { memcpy(p, &v, 8); }

static void gpt_header(unsigned char* s, uint64_t here, uint64_t other, uint64_t entries, uint32_t crc) {
    uint64_t last = disk_size / SECTOR - 1;

    memset(s, 0, SECTOR);
    memcpy(s, "EFI PART\0\0\1\0", 12);
    put32(s + 12, 92);
    put64(s + 24, here);
    put64(s + 32, other);
    put64(s + 40, 34);
    put64(s + 48, last - 33);
    memset(s + 56, 0xD1, 16);
    put64(s + 72, entries);
    put32(s + 80, ENTRIES);
    put32(s + 84, 128);
    put32(s + 88, crc);
    put32(s + 16, crc32(s, 92));
}

static void write_gpt(int count) {
    static unsigned char entries[ENTRIES * 128];
    unsigned char s[SECTOR] = { 0 };
    uint64_t last = disk_size / SECTOR - 1;
    int fd = open(DISK, O_WRONLY);

    mbr_entry(s, 0, 0xEE, 1, last);
    CHECK(pwrite(fd, s, SECTOR, 0) == SECTOR);
    memset(entries, 0, sizeof(entries));

    for (int i = 0; i < count; i++) {
        unsigned char* e = entries + i * 128;

        memset(e, 0xAF, 16);
        for (int j = 0; j < 16; j++) e[16 + j] = j + i;
        put64(e + 32, 2048 + i * 2048);
        put64(e + 40, 2048 + i * 2048 + 2047);
        e[56] = 'p'; e[58] = 'a' + i; e[60] = 0xE9;     // é
    }

    uint32_t crc = crc32(entries, sizeof(entries));

    gpt_header(s, 1, last, 2, crc);
    CHECK(pwrite(fd, s, SECTOR, SECTOR) == SECTOR);
    CHECK(pwrite(fd, entries, sizeof(entries), 2 * SECTOR) == sizeof(entries));
    gpt_header(s, last, 1, last - 32, crc);
    CHECK(pwrite(fd, s, SECTOR, last * SECTOR) == SECTOR);
    CHECK(pwrite(fd, entries, sizeof(entries), (last - 32) * SECTOR) == sizeof(entries));
    close(fd);
}

static int has_line(const char* buf, ssize_t size, const char* line) {
    for (const char* p = buf; p < buf + size; p += strlen(p) + 1) {
        if (!strcmp(p, line)) return 1;
    }
    return 0;
}

static void test_gpt(void) {
    unsigned char s[SECTOR];
    char message[4096];
    struct stat st;
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    int events = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);

    write_gpt(20);
    if (events >= 0) CHECK(!bind(events, (void*)&addr, sizeof(addr)));
    CHECK(!rescan());

    for (int i = 0; i < 20; i++) CHECK(is_partition(i + 1, 2048 + i * 2048, 2048));

    // The disk has 16 numbers of its own
    CHECK(!stat(DISK "15", &st) && st.st_rdev == makedev(8, 15));
    CHECK(!stat(DISK "16", &st) && major(st.st_rdev) == 259);

    int found = 0;
    for (ssize_t n; events >= 0 && (n = recv(events, message, sizeof(message), 0)) > 0;) {
        char* disk = strstr(message, "/block/sda/");
        if (strncmp(message, "add@/devices/", 13) || !disk || strcmp(disk, "/block/sda/sda2")) continue;
        found++;
        CHECK(has_line(message, n, "SUBSYSTEM=block") && has_line(message, n, "DEVTYPE=partition"));
        CHECK(has_line(message, n, "PARTN=2") && has_line(message, n, "PARTNAME=pb\u00e9"));
        CHECK(has_line(message, n, "PARTUUID=04030201-0605-0807-090a-0b0c0d0e0f10"));
        CHECK(has_line(message, n, "MAJOR=8") && has_line(message, n, "MINOR=2") && has_line(message, n, "DEVNAME=sda2"));
    }
    if (events >= 0) CHECK(found == 1);
    close(events);

    // The copy at the end is used if the header or the entries are damaged
    memset(s, 0x5A, sizeof(s));
    put_sector(5, s);
    CHECK(!rescan() && is_partition(20, 2048 + 19 * 2048, 2048));
    put_sector(1, s);
    CHECK(!rescan() && is_partition(20, 2048 + 19 * 2048, 2048));
    put_sector(disk_size / SECTOR - 1, s);
    CHECK(!rescan() && access(DISK "1", F_OK));

    // Fewer than before
    write_gpt(3);
    CHECK(!rescan() && is_partition(3, 2048 + 2 * 2048, 2048) && access(DISK "4", F_OK) && access(DISK "20", F_OK));
}

// Changing partitions without a table -----------------------------------------

static int blkpg(int fd, int op, int number, long start, long size) {
    struct blkpg_partition p = { .start = start * SECTOR, .length = size * SECTOR, .pno = number };
    struct blkpg_ioctl_arg arg = { .op = op, .datalen = sizeof(p), .data = &p };

    return ioctl(fd, BLKPG, &arg);
}

static void test_blkpg(void) {
    int fd = open(DISK, O_RDWR);

    CHECK(!blkpg(fd, BLKPG_ADD_PARTITION, 9, 20480, 4096) && is_partition(9, 20480, 4096));
    FAILS(blkpg(fd, BLKPG_ADD_PARTITION, 9, 40960, 4096), EBUSY);
    FAILS(blkpg(fd, BLKPG_ADD_PARTITION, 10, 24575, 10), EBUSY);
    FAILS(blkpg(fd, BLKPG_ADD_PARTITION, 0, 40960, 4096), EINVAL);
    CHECK(!blkpg(fd, BLKPG_ADD_PARTITION, 10, 24576, 10));
    FAILS(blkpg(fd, BLKPG_RESIZE_PARTITION, 9, 20480, 4097), EBUSY);
    FAILS(blkpg(fd, BLKPG_RESIZE_PARTITION, 9, 20481, 100), EINVAL);
    CHECK(!blkpg(fd, BLKPG_DEL_PARTITION, 10, 0, 0));
    FAILS(blkpg(fd, BLKPG_DEL_PARTITION, 10, 0, 0), ENXIO);
    CHECK(!blkpg(fd, BLKPG_RESIZE_PARTITION, 9, 20480, 8192) && is_partition(9, 20480, 8192));

    int part = open(DISK "9", O_RDONLY);
    FAILS(blkpg(fd, BLKPG_DEL_PARTITION, 9, 0, 0), EBUSY);
    FAILS(blkpg(part, BLKPG_ADD_PARTITION, 1, 0, 10), EINVAL);
    CHECK(!blkpg(fd, BLKPG_RESIZE_PARTITION, 9, 20480, 100) && lseek(part, 0, SEEK_END) == 100 * SECTOR);
    close(part);
    CHECK(!blkpg(fd, BLKPG_DEL_PARTITION, 9, 0, 0) && access(DISK "9", F_OK));

    // Exclusive use
    int first = open(DISK "1", O_RDONLY | O_EXCL);
    CHECK(first >= 0 && !(fcntl(first, F_GETFL) & O_EXCL));
    FAILS(open(DISK "1", O_RDONLY | O_EXCL), EBUSY);
    FAILS(open(DISK, O_RDONLY | O_EXCL), EBUSY);
    int other = open(DISK "2", O_RDONLY | O_EXCL), plain = open(DISK "1", O_RDONLY);
    CHECK(other >= 0 && plain >= 0);
    close(plain);
    FAILS(open(DISK "1", O_RDONLY | O_EXCL), EBUSY);
    close(first);
    close(other);
    first = open(DISK, O_RDONLY | O_EXCL);
    CHECK(first >= 0);
    FAILS(open(DISK "1", O_RDONLY | O_EXCL), EBUSY);
    FAILS(ioctl(fd, BLKRRPART), EBUSY);
    CHECK(!ioctl(first, BLKRRPART));
    close(first);
    close(fd);

    CHECK(EXITED(CHILD(
        CHECK(!chmod(DISK, 0666) && !setuid(1000));
        int f = open(DISK, O_RDWR);
        CHECK(f >= 0);
        FAILS(ioctl(f, BLKRRPART), EACCES);
        FAILS(blkpg(f, BLKPG_DEL_PARTITION, 1, 0, 0), EACCES);
        FAILS(ioctl(f, BLKFLSBUF, 0), EACCES)), 0));
    chmod(DISK, 0600);
}

// Several programs at once ------------------------------------------------------

static void test_stress(void) {
    pid_t pids[6];

    for (int n = 0; n < 6; n++) {
        pids[n] = fork();
        if (pids[n]) continue;

        failures = 0;

        unsigned seed = n + 100;
        size_t area = 2 * MB;
        off_t base = 30 * MB + n * area + 100;      // they share pages at the ends
        unsigned char* want = malloc(area);
        unsigned char* got = malloc(area);
        int fd = open(DISK, O_RDWR);

        fill(want, area, seed);
        CHECK(pwrite(fd, want, area, base) == (ssize_t)area);

        for (int i = 0; i < 150; i++) {
            size_t size = rand_r(&seed) % 40000 + 1, at = rand_r(&seed) % (area - size);

            fill(want + at, size, i);
            CHECK(pwrite(fd, want + at, size, base + at) == (ssize_t)size);
            if (i % 20 == n) CHECK(!fsync(fd));
            if (i % 30 == n) CHECK(!ioctl(fd, BLKFLSBUF, 0));
            if (i % 50 == n) sync();

            size = rand_r(&seed) % 40000 + 1;
            at = rand_r(&seed) % (area - size);
            CHECK(pread(fd, got, size, base + at) == (ssize_t)size && !memcmp(got, want + at, size));
        }

        CHECK(!fsync(fd) && on_disk(DISK, base, want, area));
        _exit(failures ? 1 : 0);
    }

    for (int n = 0; n < 6; n++) {
        int status;
        CHECK(waitpid(pids[n], &status, 0) == pids[n] && EXITED(status, 0));
    }
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "info", test_info }, { "rw", test_rw }, { "map", test_map }, { "mbr", test_mbr }, { "gpt", test_gpt },
        { "blkpg", test_blkpg }, { "stress", test_stress },
    };
    char marker[sizeof(MARKER)] = "";
    int fd = open(DISK, O_RDONLY);

    if (fd < 0 || read(fd, marker, sizeof(marker)) != sizeof(marker) || strcmp(marker, MARKER) ||
        ioctl(fd, BLKGETSIZE64, &disk_size)) {
        dprintf(1, "block: skipped, " DISK " is not a test disk\n");
        return 0;
    }

    close(fd);

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
