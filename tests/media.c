// CD drives, USB sticks and NVMe disks. What is needed for it comes from run.sh, and is
// recognized by its contents. Anything that is not there is skipped.

#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/cdrom.h>
#include <linux/fs.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/statfs.h>

#define MB (1024 * 1024L)

static void fill(unsigned char* buf, size_t size, unsigned seed) {
    for (size_t i = 0; i < size; i++) {
        seed = seed * 1103515245 + 12345;
        buf[i] = seed >> 16;
    }
}

// Finds a device in /sys/block with this at a position, and writes its path
static int find_disk(const char* prefix, off_t pos, const char* text, char* path) {
    for (int wait = 0; wait < 50; wait++) {
        struct dirent* entry;
        DIR* list = opendir("/sys/block");
        int found = 0;

        while (list && !found && (entry = readdir(list))) {
            char buf[64] = "";

            if (strncmp(entry->d_name, prefix, strlen(prefix))) continue;

            snprintf(path, 300, "/dev/%s", entry->d_name);
            int fd = open(path, O_RDONLY);
            found = pread(fd, buf, strlen(text), pos) == (ssize_t)strlen(text) && !strcmp(buf, text);
            close(fd);
        }

        if (list) closedir(list);
        if (found) return 1;
        if (getuid()) break;        // not on the system for tests

        // USB devices take a moment
        sleep_ms(100);
    }

    dprintf(1, "%s: no test device %s*, skipped\n", kind, prefix);

    return 0;
}

// Several programs write and read different parts at once
static void check_disk(const char* path, int direct) {
    enum { PARTS = 4, PIECE = 192 * 1024 + 4096 };
    pid_t pids[PARTS];

    for (int part = 0; part < PARTS; part++) {
        fflush(NULL);
        pids[part] = fork();
        if (pids[part]) continue;

        unsigned char* data;
        unsigned char* copy;
        int fd = open(path, O_RDWR | (direct ? O_DIRECT : 0));

        failures = 0;
        CHECK(fd >= 0 && !posix_memalign((void**)&data, 4096, PIECE) && !posix_memalign((void**)&copy, 4096, PIECE));

        for (int i = 0; i < 20; i++) {
            fill(data, PIECE, part * 100 + i);
            CHECK(pwrite(fd, data, PIECE, 8 * MB + part * 6 * MB + i * PIECE) == PIECE);
        }

        CHECK(!fsync(fd));

        for (int i = 0; i < 20; i++) {
            fill(data, PIECE, part * 100 + i);
            CHECK(pread(fd, copy, PIECE, 8 * MB + part * 6 * MB + i * PIECE) == PIECE && !memcmp(data, copy, PIECE));
        }

        _exit(failures ? 99 : 0);
    }

    for (int part = 0; part < PARTS; part++) {
        int status = -1;
        CHECK(waitpid(pids[part], &status, 0) == pids[part] && EXITED(status, 0));
    }

    // Whatever the cache says, it has to be on the disk
    unsigned char* data;
    unsigned char* copy;
    int fd = open(path, O_RDONLY | O_DIRECT);

    CHECK(!posix_memalign((void**)&data, 4096, PIECE) && !posix_memalign((void**)&copy, 4096, PIECE));
    fill(data, PIECE, 307);
    CHECK(pread(fd, copy, PIECE, 8 * MB + 18 * MB + 7 * PIECE) == PIECE && !memcmp(data, copy, PIECE));
    close(fd);
    free(data);
    free(copy);
}

static void test_usb_stick(void) {
    char path[300], file[400], text[64] = "";

    if (!find_disk("sd", 0, "NUCLEUS USB STICK", path)) return;

    check_disk(path, 0);
    check_disk(path, 1);

    snprintf(file, sizeof(file), "/sys/block/%s/device/vendor", path + 5);
    int fd = open(file, O_RDONLY);
    CHECK(read(fd, text, sizeof(text) - 1) == 9 && !strcmp(text, "QEMU    \n"));
    close(fd);
}

struct passthru {
    uint8_t opcode, flags;
    uint16_t reserved;
    uint32_t nsid, cdw2, cdw3;
    uint64_t metadata, addr;
    uint32_t metadata_len, data_len, cdw10, cdw11, cdw12, cdw13, cdw14, cdw15, timeout, result;
};

#define NVME_ID    _IO('N', 0x40)
#define NVME_ADMIN _IOWR('N', 0x41, struct passthru)
#define NVME_RESET _IO('N', 0x44)

static void test_nvme(void) {
    char path[300], part[320];

    if (access("/dev/nvme0", F_OK) || !find_disk("nvme", 0, "NUCLEUS NVME DISK", path)) return;

    check_disk(path, 0);
    check_disk(path, 1);

    // The controller, with and without the number of the namespace
    static unsigned char id[4096];
    struct passthru cmd = { .opcode = 6, .addr = (uintptr_t)id, .data_len = sizeof(id), .cdw10 = 1 };
    int disk = open(path, O_RDWR), ctrl = open("/dev/nvme0", O_RDWR);

    CHECK(ioctl(disk, NVME_ID) == 1);
    FAILS(ioctl(ctrl, NVME_ID), ENOTTY);
    CHECK(!ioctl(ctrl, NVME_ADMIN, &cmd) && !memcmp(id + 4, "nucleus-test ", 13));
    memset(id, 0, sizeof(id));
    CHECK(!ioctl(disk, NVME_ADMIN, &cmd) && !memcmp(id + 4, "nucleus-test ", 13));
    cmd.cdw10 = 0x77;
    CHECK(ioctl(ctrl, NVME_ADMIN, &cmd) > 0);
    cmd.opcode = 0;                 // would delete a queue
    FAILS(ioctl(ctrl, NVME_ADMIN, &cmd), EINVAL);

    // Resets while it is busy go unnoticed
    pid_t pid = fork();

    if (!pid) {
        for (int i = 0; i < 20; i++) {
            ioctl(ctrl, NVME_RESET);
            sleep_ms(10);
        }

        _exit(0);
    }

    check_disk(path, 1);
    waitpid(pid, NULL, 0);

    // The names of partitions
    unsigned char table[512] = { 0 };
    uint32_t start = 2048, size = 4096;
    struct stat st;

    table[446 + 4] = 0x83;
    memcpy(table + 446 + 8, &start, 4);
    memcpy(table + 446 + 12, &size, 4);
    table[510] = 0x55;
    table[511] = 0xAA;
    CHECK(pwrite(disk, table, 512, 0) == 512 && !fsync(disk) && !ioctl(disk, BLKRRPART));
    snprintf(part, sizeof(part), "%sp1", path);
    CHECK(!stat(part, &st) && S_ISBLK(st.st_mode));
    close(disk);
    close(ctrl);
}

static int read_text(const char* path, char* buf, size_t size) {
    int fd = open(path, O_RDONLY);
    ssize_t n = read(fd, buf, size - 1);

    buf[n > 0 ? n : 0] = 0;
    close(fd);

    return n;
}

static void test_cd(void) {
    static unsigned char data[300001], copy[300002];
    char path[300], text[400], name[256];
    struct stat st;
    struct statfs fs;

    if (!find_disk("sr", 16 * 2048 + 40, "NUCLEUS_CD", path)) return;

    // The drive
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    int block = 0;

    CHECK(fd >= 0 && ioctl(fd, CDROM_DRIVE_STATUS, CDSL_CURRENT) == CDS_DISC_OK);
    CHECK(!ioctl(fd, BLKSSZGET, &block) && block == 2048);
    close(fd);
    FAILS(open(path, O_RDWR), EROFS);
    FAILS(mount(path, "/tmp", "iso9660", 0, NULL), EROFS);

    // Names and attributes of Rock Ridge
    mkdir("cd", 0755);
    CHECK(!mount(path, "cd", "iso9660", MS_RDONLY, NULL));
    CHECK(!statfs("cd", &fs) && fs.f_type == 0x9660 && fs.f_bsize == 2048);
    CHECK(read_text("cd/A long name.txt", text, sizeof(text)) == 6 && !strcmp(text, "hello\n"));
    CHECK(!stat("cd/A long name.txt", &st) && (st.st_mode & 07777) == 0640 && st.st_mtime == 1000000000);
    CHECK(readlink("cd/link", text, sizeof(text)) == 7 && !memcmp(text, "d/../d/", 7));
    CHECK(read_text("cd/d/1/2/3/4/5/6/7/8/9/deep", text, sizeof(text)) == 5 && !strcmp(text, "deep\n"));
    memset(name, 'n', 250);
    name[250] = 0;
    snprintf(text, sizeof(text), "cd/%s", name);
    CHECK(!stat(text, &st) && st.st_size == 0);

    fill(data, sizeof(data), 42);
    fd = open("cd/link/random", O_RDONLY);
    CHECK(fd >= 0 && read(fd, copy, sizeof(copy)) == sizeof(data) && !memcmp(data, copy, sizeof(data)));
    close(fd);

    // Every file of a directory with many
    DIR* list = opendir("cd/many");
    struct dirent* entry;
    int count = 0;

    while (list && (entry = readdir(list))) {
        snprintf(text, sizeof(text), "cd/many/%s", entry->d_name);
        CHECK(!stat(text, &st) && (st.st_ino == entry->d_ino));
        count++;
    }

    CHECK(list && count == 302);
    if (list) closedir(list);

    // Nothing can be changed, and the disc stays in the drive
    FAILS(open("cd/new", O_CREAT | O_WRONLY, 0644), EROFS);
    FAILS(unlink("cd/link"), EROFS);
    fd = open(path, O_RDONLY | O_NONBLOCK);
    FAILS(ioctl(fd, CDROMEJECT), EBUSY);
    CHECK(!umount("cd"));

    // Without Rock Ridge there are the names of Joliet, and without those only short ones
    CHECK(!mount(path, "cd", "iso9660", MS_RDONLY, "norock"));
    CHECK(read_text("cd/a LONG name.txt", text, sizeof(text)) == 6 && !strcmp(text, "hello\n"));
    CHECK(!umount("cd"));
    CHECK(!mount(path, "cd", "iso9660", MS_RDONLY, "norock,nojoliet,uid=5,mode=0604"));
    CHECK(stat("cd/A long name.txt", &st) == -1 && !stat("cd/d/random", &st));
    CHECK(st.st_uid == 5 && (st.st_mode & 07777) == 0604 && st.st_size == sizeof(data));
    CHECK(!umount("cd"));
    FAILS(mount(path, "cd", "iso9660", MS_RDONLY, "nonsense"), EINVAL);

    // Out and in again
    CHECK(!ioctl(fd, CDROMEJECT) && ioctl(fd, CDROM_DRIVE_STATUS, CDSL_CURRENT) != CDS_DISC_OK);
    FAILS(open(path, O_RDONLY), ENOMEDIUM);
    CHECK(!ioctl(fd, CDROMCLOSETRAY));
    CHECK(!mount(path, "cd", "iso9660", MS_RDONLY, NULL) && !access("cd/link", F_OK) && !umount("cd"));
    close(fd);
    rmdir("cd");
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "usb_stick", test_usb_stick }, { "nvme", test_nvme }, { "cd", test_cd },
    };

    // run.sh needs the same contents
    if (argc > 1 && !strcmp(argv[1], "--random")) {
        static unsigned char data[300001];

        fill(data, sizeof(data), 42);
        return write(1, data, sizeof(data)) != sizeof(data);
    }

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
