// /sys. Most of this is the same on every Linux. The rest needs the machine that
// tests/run.sh starts.

#include "check.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/blkpg.h>
#include <linux/fs.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/utsname.h>

#define NULL_DIR "/sys/devices/virtual/mem/null"
#define DISK     "sdb"
#define MARKER   "NUCLEUS FS TESTS"
#define MB       (1024 * 1024LL)

static int nucleus;

static const char* text(const char* path) {
    static char buf[4][4200];
    static int next;
    char* out = buf[next++ % 4];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, out, 4199);

    out[n > 0 ? n : 0] = 0;
    if (fd >= 0) close(fd);

    return out;
}

static int resolves(const char* path, const char* wanted) {
    char real[PATH_MAX];
    return realpath(path, real) && !strcmp(real, wanted);
}

static void test_tree(void) {
    static const char* dirs[] = { "block", "bus", "class", "dev/block", "dev/char", "devices/virtual", "firmware", "fs",
                                  "kernel", "module", "power", "devices/system/cpu", "bus/platform/drivers" };
    char path[300], link[PATH_MAX];
    struct statfs s;
    struct stat st;

    CHECK(!statfs("/sys", &s) && s.f_type == 0x62656572);
    CHECK(!stat("/sys", &st) && S_ISDIR(st.st_mode));

    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "/sys/%s", dirs[i]);
        CHECK(!stat(path, &st) && S_ISDIR(st.st_mode));
    }

    // The same device from several places
    CHECK(resolves("/sys/class/mem/null", NULL_DIR) && resolves("/sys/dev/char/1:3", NULL_DIR));
    CHECK(resolves(NULL_DIR "/subsystem", "/sys/class/mem"));
    ssize_t n = readlink("/sys/class/mem/null", link, sizeof(link));
    CHECK(n > 0 && !strncmp(link, "../../devices/virtual/mem/null", n) && n == 30);
    CHECK(!lstat("/sys/class/mem/null", &st) && S_ISLNK(st.st_mode) && (st.st_mode & 0777) == 0777);

    // Listing a directory agrees with looking up its entries
    DIR* d = opendir(NULL_DIR);
    struct dirent* entry;
    int seen = 0;
    while (d && (entry = readdir(d))) {
        snprintf(path, sizeof(path), NULL_DIR "/%s", entry->d_name);
        CHECK(!lstat(path, &st) && (st.st_mode & S_IFMT) >> 12 == entry->d_type);
        seen += !strcmp(entry->d_name, "dev") || !strcmp(entry->d_name, "uevent") || !strcmp(entry->d_name, "subsystem");
    }
    if (d) closedir(d);
    CHECK(seen == 3);

    FAILS(stat("/sys/class/mem/nothing", &st), ENOENT);
}

static void test_files(void) {
    struct stat st;
    char buf[32];

    CHECK(!strcmp(text(NULL_DIR "/dev"), "1:3\n"));
    CHECK(strstr(text(NULL_DIR "/uevent"), "MAJOR=1\nMINOR=3\nDEVNAME=null\n"));
    CHECK(!stat(NULL_DIR "/dev", &st) && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0444 && st.st_size == 4096);
    CHECK(!stat(NULL_DIR "/uevent", &st) && (st.st_mode & 0777) == 0644);

    // In pieces, and again from the start
    int fd = open(NULL_DIR "/dev", O_RDONLY);
    CHECK(read(fd, buf, 1) == 1 && buf[0] == '1' && read(fd, buf, 10) == 3 && !memcmp(buf, ":3\n", 3));
    CHECK(read(fd, buf, 10) == 0 && lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, 10) == 4);
    CHECK(pread(fd, buf, 10, 2) == 2 && buf[0] == '3');
    FAILS(write(fd, "x", 1), EBADF);
    close(fd);

    // Nobody can write to it, and nobody can make files
    FAILS(open(NULL_DIR "/dev", O_WRONLY), EACCES);
    FAILS(open("/sys/kernel/new", O_CREAT | O_WRONLY, 0644), EACCES);
    CHECK(mkdir("/sys/kernel/new", 0755) == -1 && (errno == EPERM || errno == EACCES));
    CHECK(unlink(NULL_DIR "/dev") == -1 && (errno == EPERM || errno == EACCES));

    CHECK(atoll(text("/sys/kernel/uevent_seqnum")) > 0);
}

static void test_cpu(void) {
    char expected[32], path[80];
    int count = sysconf(_SC_NPROCESSORS_ONLN);

    // Also what the C library uses
    CHECK(count >= 1 && access("/sys/devices/system/cpu/cpu0/topology/core_id", R_OK) == 0);
    CHECK(strlen(text("/sys/devices/system/cpu/possible")) > 1 && strlen(text("/sys/devices/system/cpu/present")) > 1);

    if (!nucleus) return;

    snprintf(expected, sizeof(expected), count > 1 ? "0-%d\n" : "0\n", count - 1);
    CHECK(!strcmp(text("/sys/devices/system/cpu/online"), expected));
    CHECK(!strcmp(text("/sys/devices/system/cpu/offline"), "\n"));
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_id", count - 1);
    CHECK(atoi(text(path)) == count - 1);
}

static int has_line(const char* message, ssize_t size, const char* line) {
    for (const char* c = message; c < message + size; c += strlen(c) + 1)
        if (!strcmp(c, line)) return 1;
    return 0;
}

static int write_uevent(const char* what) {
    int fd = open(NULL_DIR "/uevent", O_WRONLY);
    int result = write(fd, what, strlen(what)), error = errno;
    close(fd);
    errno = error;
    return result < 0 ? -1 : 0;
}

// Messages about devices, on request
static void test_uevent(void) {
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    char message[4096];

    if (!nucleus) return;

    int events = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (events < 0) return;

    CHECK(!bind(events, (void*)&addr, sizeof(addr)));
    long before = atol(text("/sys/kernel/uevent_seqnum"));
    CHECK(!write_uevent("change\n"));
    CHECK(!write_uevent("add 01234567-89ab-cdef-0123-456789abcdef A=1 B=xyz"));
    FAILS(write_uevent("nonsense"), EINVAL);
    FAILS(write_uevent("add 0123"), EINVAL);
    FAILS(write_uevent("add 01234567-89ab-cdef-0123-456789abcdef =1"), EINVAL);
    CHECK(atol(text("/sys/kernel/uevent_seqnum")) >= before + 2);

    int found = 0;
    for (ssize_t n; (n = recv(events, message, sizeof(message), 0)) > 0;) {
        if (!strcmp(message, "change@/devices/virtual/mem/null")) {
            found |= 1;
            CHECK(has_line(message, n, "SYNTH_UUID=0") && has_line(message, n, "DEVPATH=/devices/virtual/mem/null"));
            CHECK(has_line(message, n, "ACTION=change") && has_line(message, n, "SUBSYSTEM=mem"));
            CHECK(has_line(message, n, "MAJOR=1") && has_line(message, n, "MINOR=3") && has_line(message, n, "DEVNAME=null"));
        } else if (!strcmp(message, "add@/devices/virtual/mem/null")) {
            found |= 2;
            CHECK(has_line(message, n, "SYNTH_UUID=01234567-89ab-cdef-0123-456789abcdef"));
            CHECK(has_line(message, n, "SYNTH_ARG_A=1") && has_line(message, n, "SYNTH_ARG_B=xyz"));
        }
    }
    CHECK(found == 3);
    close(events);
}

// Reads every file below a directory
static int read_all(const char* path) {
    char name[PATH_MAX], buf[4096];
    DIR* d = opendir(path);
    struct dirent* entry;
    int count = 0;

    while (d && (entry = readdir(d))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(name, sizeof(name), "%s/%s", path, entry->d_name);

        if (entry->d_type == DT_DIR) {
            count += read_all(name);
        } else if (entry->d_type == DT_REG) {
            int fd = open(name, O_RDONLY);
            if (fd < 0) continue;
            while (read(fd, buf, sizeof(buf)) > 0) count++;
            close(fd);
        }
    }

    if (d) closedir(d);

    return count;
}

static int blkpg(int fd, int op, int number, long long start, long long size) {
    struct blkpg_partition p = { .start = start, .length = size, .pno = number };
    struct blkpg_ioctl_arg arg = { .op = op, .datalen = sizeof(p), .data = &p };

    return ioctl(fd, BLKPG, &arg);
}

static void test_disk(void) {
    char marker[sizeof(MARKER)] = "", buf[8];
    int fd = open("/dev/" DISK, O_RDONLY);
    struct stat st;
    uint64_t size;

    if (!nucleus || fd < 0 || read(fd, marker, sizeof(marker) - 1) != sizeof(marker) - 1 || strcmp(marker, MARKER)) {
        close(fd);
        return;
    }

    CHECK(!ioctl(fd, BLKGETSIZE64, &size) && strtoull(text("/sys/block/" DISK "/size"), NULL, 10) == size / 512);
    CHECK(!strcmp(text("/sys/block/" DISK "/ro"), "0\n") && !strcmp(text("/sys/block/" DISK "/queue/logical_block_size"), "512\n"));
    CHECK(!strcmp(text("/sys/class/block/" DISK "1/partition"), "1\n") && !strcmp(text("/sys/class/block/" DISK "1/start"), "2048\n"));
    CHECK(access("/sys/block/" DISK "1", F_OK) && !access("/sys/block/" DISK "/" DISK "1/dev", F_OK));
    CHECK(strstr(text("/sys/class/block/" DISK "1/uevent"), "DEVTYPE=partition\n"));
    CHECK(!strcmp(text("/sys/block/" DISK "/device/vendor"), "ATA     \n") && !strcmp(text("/sys/block/" DISK "/device/type"), "0\n"));

    // A partition that comes and goes while others look at it
    pid_t pids[3];
    for (int i = 0; i < 3; i++) {
        pids[i] = fork();
        if (!pids[i]) {
            for (int j = 0; j < 60; j++) if (!read_all("/sys/block/" DISK "/")) _exit(1);
            _exit(0);
        }
    }

    for (int i = 0; i < 200; i++) {
        CHECK(!blkpg(fd, BLKPG_ADD_PARTITION, 50, 500 * MB, 5 * MB));
        CHECK(!strcmp(text("/sys/class/block/" DISK "50/start"), "1024000\n"));

        // An open file does not keep the device, but fails
        int old = open("/sys/class/block/" DISK "50/size", O_RDONLY);
        CHECK(old >= 0 && read(old, buf, 2) == 2);
        CHECK(!blkpg(fd, BLKPG_DEL_PARTITION, 50, 0, 0));
        FAILS(pread(old, buf, 2, 0), ENODEV);
        close(old);
        CHECK(stat("/sys/class/block/" DISK "50", &st) == -1 && stat("/sys/block/" DISK "/" DISK "50", &st) == -1);
    }

    for (int i = 0; i < 3; i++) {
        int status;
        CHECK(waitpid(pids[i], &status, 0) == pids[i] && !status);
    }

    close(fd);
}

static void test_devices(void) {
    if (!nucleus) return;

    // The display adapter, whichever slot it is in
    DIR* d = opendir("/sys/bus/pci/devices");
    struct dirent* entry;
    char path[PATH_MAX], wanted[PATH_MAX];
    int displays = 0;

    while (d && (entry = readdir(d))) {
        unsigned char config[300];
        unsigned vendor;

        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/class", entry->d_name);
        if (strcmp(text(path), "0x030000\n")) continue;

        displays++;
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s", entry->d_name);
        snprintf(wanted, sizeof(wanted), "/sys/devices/pci0000:00/%s", entry->d_name);
        CHECK(resolves(path, wanted));

        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", entry->d_name);
        CHECK(sscanf(text(path), "0x%4x\n", &vendor) == 1);

        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", entry->d_name);
        int fd = open(path, O_RDONLY);
        CHECK(read(fd, config, sizeof(config)) == 256 && (config[0] | config[1] << 8) == vendor && config[11] == 3);
        close(fd);
    }

    if (d) closedir(d);
    CHECK(displays);

    if (!access("/sys/class/graphics/fb0", F_OK)) {
        unsigned x = 0, y = 0;
        CHECK(sscanf(text("/sys/class/graphics/fb0/virtual_size"), "%u,%u", &x, &y) == 2 && x && y);

        // The bus of the graphics card, or "platform" for a screen from the bootloader
        char bus[256] = "";
        CHECK(readlink("/sys/class/graphics/fb0/device/subsystem", bus, sizeof(bus) - 1) > 0);
        CHECK(strstr(bus, "/bus/pci") || strstr(bus, "/bus/platform"));
    }

    if (!access("/sys/class/input/input0", F_OK)) {
        CHECK(strstr(text("/sys/class/input/input0/uevent"), "PRODUCT=11/1/1/ab41\n"));
        CHECK(!strcmp(text("/sys/class/input/input0/id/bustype"), "0011\n"));
        CHECK(!strcmp(text("/sys/class/input/input0/event0/dev"), "13:64\n"));
    }

    CHECK(strstr(text("/sys/class/tty/console/active"), "ttyS0"));
    CHECK(read_all("/sys") > 300);
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "tree", test_tree }, { "files", test_files }, { "cpu", test_cpu }, { "uevent", test_uevent },
        { "disk", test_disk }, { "devices", test_devices },
    };
    struct utsname u;
    struct statfs s;

    uname(&u);
    nucleus = !strcmp(u.sysname, "Nucleus");

    if (statfs("/sys", &s) || s.f_type != 0x62656572) {
        dprintf(1, "sysfs: skipped, /sys is not there\n");
        return 0;
    }

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
