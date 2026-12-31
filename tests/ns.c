// Capabilities and namespaces. Runs as user 0 and as anybody else.

#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/securebits.h>
#include <sched.h>
#include <sys/fsuid.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <grp.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>

#define ALL 0x1FFFFFFFFFFULL

struct caps { unsigned long long effective, permitted, inheritable; };

static int get_caps(int pid, struct caps* out) {
    struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, pid };
    struct __user_cap_data_struct data[2];
    int result = syscall(SYS_capget, &header, data);

    out->effective = data[0].effective | (unsigned long long)data[1].effective << 32;
    out->permitted = data[0].permitted | (unsigned long long)data[1].permitted << 32;
    out->inheritable = data[0].inheritable | (unsigned long long)data[1].inheritable << 32;
    return result;
}

static int set_caps(struct caps c) {
    struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct data[2] = {
        { c.effective, c.permitted, c.inheritable }, { c.effective >> 32, c.permitted >> 32, c.inheritable >> 32 },
    };
    return syscall(SYS_capset, &header, data);
}

static int write_file(const char* path, const char* text) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int result = write(fd, text, strlen(text)), error = errno;
    close(fd);
    errno = error;
    return result < 0 ? -1 : 0;
}

static char* read_file(const char* path) {
    static char buf[65536];
    int fd = open(path, O_RDONLY), n = 0, r;
    while (fd >= 0 && (r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0) n += r;
    if (fd >= 0) close(fd);
    buf[n] = 0;
    return buf;
}

static unsigned long long status_caps(const char* name) {
    char* at = strstr(read_file("/proc/self/status"), name);
    return at ? strtoull(at + strlen(name) + 1, NULL, 16) : 0;
}

// Becomes user 0 of a new namespace
static void enter_user(void) {
    char map[64];
    uid_t uid = geteuid(), gid = getegid();
    CHECK(!unshare(CLONE_NEWUSER));
    CHECK(!write_file("/proc/self/setgroups", "deny"));
    snprintf(map, sizeof(map), "0 %d 1\n", uid);
    CHECK(!write_file("/proc/self/uid_map", map));
    snprintf(map, sizeof(map), "0 %d 1", gid);
    CHECK(!write_file("/proc/self/gid_map", map));
}

static void test_capget(void) {
    struct caps c;
    CHECK(!get_caps(0, &c));
    CHECK(c.effective == status_caps("CapEff:") && c.permitted == status_caps("CapPrm:"));
    CHECK(!get_caps(getpid(), &c));
    if (geteuid()) CHECK(!c.effective);
    else CHECK(c.effective == ALL && c.permitted == ALL);

    struct __user_cap_header_struct header = { 0x1234, 0 };
    struct __user_cap_data_struct data[2];
    CHECK(!syscall(SYS_capget, &header, NULL) && header.version == _LINUX_CAPABILITY_VERSION_3);
    header.version = 0x1234;
    FAILS(syscall(SYS_capget, &header, data), EINVAL);
    header.pid = 99999;
    FAILS(syscall(SYS_capget, &header, data), ESRCH);
    CHECK(prctl(PR_CAPBSET_READ, CAP_CHOWN) == 1 && prctl(PR_CAPBSET_READ, 40) == 1);
    FAILS(prctl(PR_CAPBSET_READ, 99), EINVAL);
}

static void test_user_ns(void) {
    int status = CHILD({
        struct stat st;
        char link[64] = "", other[64] = "";
        struct caps c;
        uid_t uid = geteuid();
        readlink("/proc/self/ns/user", link, 63);
        CHECK(!strncmp(link, "user:[", 6));
        CHECK(!unshare(CLONE_NEWUSER));
        readlink("/proc/self/ns/user", other, 63);
        CHECK(!strncmp(other, "user:[", 6) && strcmp(link, other));
        CHECK(getuid() == 65534 && geteuid() == 65534 && getgid() == 65534);
        CHECK(!get_caps(0, &c) && c.effective == ALL);
        CHECK(!stat("/proc/self", &st) && st.st_uid == 65534);
        CHECK(!*read_file("/proc/self/uid_map"));
        FAILS(setuid(0), EINVAL);
        CHECK(!strcmp(read_file("/proc/self/setgroups"), "allow\n"));

        char map[64];
        FAILS(write_file("/proc/self/uid_map", "0 0"), EINVAL);
        FAILS(write_file("/proc/self/uid_map", "0 4000000000 1"), EPERM);
        snprintf(map, sizeof(map), "7 %d 1", uid);
        CHECK(!write_file("/proc/self/uid_map", map));
        FAILS(write_file("/proc/self/uid_map", map), EPERM);
        CHECK(getuid() == 7);
        CHECK(atoi(read_file("/proc/self/uid_map")) == 7);
        CHECK(!stat("/proc/self", &st) && st.st_uid == 7);
        CHECK(!stat(dir, &st) && st.st_uid == 7);
        CHECK(!write_file("/proc/self/setgroups", "deny"));
        CHECK(!strcmp(read_file("/proc/self/setgroups"), "deny\n"));
        FAILS(write_file("/proc/self/setgroups", "allow"), EPERM);
        FAILS(setgroups(0, NULL), EPERM);
        // Not the first namespace: nothing of the real system can be changed
        FAILS(sethostname("x", 1), EPERM);
        FAILS(chown(dir, 0, -1), EINVAL);
        FAILS(mknod("dev", S_IFCHR | 0600, 0x0103), EPERM);
    });
    CHECK(EXITED(status, 0));

    // Two levels
    status = CHILD({
        enter_user();
        CHECK(getuid() == 0 && getgid() == 0);
        enter_user();
        CHECK(getuid() == 0);
        CHECK(!strncmp(read_file("/proc/self/uid_map"), "         0          0          1\n", 33));
    });
    CHECK(EXITED(status, 0));
}

static int uts_child(void* arg) {
    struct utsname name;
    failures = 0;
    CHECK(getuid() == 65534);
    CHECK(!sethostname("inside", 6));
    CHECK(!uname(&name) && !strcmp(name.nodename, "inside"));
    CHECK(!strcmp(read_file("/proc/sys/kernel/hostname"), "inside\n"));
    return failures ? 99 : 0;
}

static void test_uts(void) {
    static char stack[65536] __attribute__((aligned(16)));
    struct utsname before, after;
    int status = -1;
    uname(&before);
    int pid = clone(uts_child, stack + sizeof(stack), CLONE_NEWUSER | CLONE_NEWUTS | SIGCHLD, NULL);
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    CHECK(!uname(&after) && !strcmp(before.nodename, after.nodename));

    FAILS(clone(uts_child, stack + sizeof(stack), CLONE_NEWUSER | CLONE_FS | SIGCHLD, NULL), EINVAL);
    FAILS(unshare(1), EINVAL);
}

static void test_setns(void) {
    int up[2], down[2];
    char byte, path[64];
    CHECK(!pipe(up) && !pipe(down));
    fflush(NULL);
    int pid = fork();
    if (!pid) {
        enter_user();
        CHECK(!unshare(CLONE_NEWUTS) && !sethostname("other", 5));
        write(up[1], "x", 1);
        read(down[0], &byte, 1);
        _exit(failures ? 99 : 0);
    }
    read(up[0], &byte, 1);
    int status = CHILD({
        struct utsname name;
        snprintf(path, sizeof(path), "/proc/%d/ns/uts", pid);
        int uts = open(path, O_RDONLY);
        snprintf(path, sizeof(path), "/proc/%d/ns/user", pid);
        int user = open(path, O_RDONLY);
        CHECK(uts >= 0 && user >= 0);
        CHECK(ioctl(uts, 0xB703) == CLONE_NEWUTS && ioctl(user, 0xB703) == CLONE_NEWUSER);
        uid_t owner = -1;
        CHECK(!ioctl(user, 0xB704, &owner) && owner == getuid());
        int above = ioctl(uts, 0xB701);
        struct stat a;
        struct stat b;
        CHECK(above >= 0 && !fstat(above, &a) && !fstat(user, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev);
        FAILS(setns(user, CLONE_NEWUTS), EINVAL);
        FAILS(setns(0, 0), EINVAL);
        FAILS(setns(-1, 0), EBADF);
        if (getuid()) FAILS(setns(uts, 0), EPERM);
        CHECK(!setns(user, CLONE_NEWUSER));
        CHECK(getuid() == 0);
        CHECK(!setns(uts, 0));
        CHECK(!uname(&name) && !strcmp(name.nodename, "other"));
        FAILS(setns(user, 0), EINVAL);
    });
    CHECK(EXITED(status, 0));
    write(down[1], "x", 1);
    CHECK(waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    close(up[0]); close(up[1]); close(down[0]); close(down[1]);
}

// Lines of /proc/self/mountinfo with a word in them
static int count_mounts(const char* word) {
    int count = 0;
    for (char* line = strtok(read_file("/proc/self/mountinfo"), "\n"); line; line = strtok(NULL, "\n"))
        count += !!strstr(line, word);
    return count;
}

static void enter_mounts(void) {
    enter_user();
    CHECK(!unshare(CLONE_NEWNS));
    CHECK(!mount(NULL, "/", NULL, MS_SLAVE | MS_REC | MS_SILENT, NULL));
}

static void test_mounts(void) {
    char link[64] = "", other[64] = "";
    readlink("/proc/self/ns/mnt", link, 63);
    CHECK(!strncmp(link, "mnt:[", 5));
    if (getuid()) FAILS(mount("none", dir, "tmpfs", 0, NULL), EPERM);

    int status = CHILD({
        struct stat st;
        enter_mounts();
        readlink("/proc/self/ns/mnt", other, 63);
        CHECK(!strncmp(other, "mnt:[", 5) && strcmp(link, other));
        // The current directory came along
        CHECK(!mkdir("a", 0755) && !mkdir("b", 0755) && !mkdir("c", 0755));
        CHECK(!mount("one", "a", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0711"));
        CHECK(!stat("a", &st) && (st.st_mode & 07777) == 0711 && st.st_uid == 0);
        CHECK(!mkdir("a/sub", 0755) && !mkdir("a/sub/deep", 0755) && !close(open("a/sub/file", O_CREAT | O_RDWR, 0644)));
        CHECK(!mount("two", "a/sub/deep", "tmpfs", 0, NULL) && !mkdir("a/sub/deep/below", 0755));
        CHECK(!mknod("a/fifo", S_IFIFO | 0600, 0));

        // Only the directory, then also what is mounted in it
        CHECK(!mount("a/sub", "b", NULL, MS_BIND, NULL));
        CHECK(!access("b/file", F_OK) && access("b/deep/below", F_OK) && access("b/fifo", F_OK));
        CHECK(!mount("a/sub", "c", NULL, MS_BIND | MS_REC, NULL) && !access("c/deep/below", F_OK));
        CHECK(count_mounts(" one ") == 3 && count_mounts(" two ") == 2 && count_mounts(" /sub ") == 2);
        FAILS(umount("c"), EBUSY);
        CHECK(!umount("c/deep") && !umount("c"));
        FAILS(umount("c"), EINVAL);

        // Read-only here, but not there
        CHECK(!mount(NULL, "b", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL));
        CHECK(open("b/new", O_CREAT | O_RDWR, 0644) < 0 && errno == EROFS);
        CHECK(!close(open("a/sub/new", O_CREAT | O_RDWR, 0644)) && !access("b/new", F_OK));

        // Files
        CHECK(!close(open("target", O_CREAT | O_RDWR, 0644)));
        CHECK(!mount("a/sub/file", "target", NULL, MS_BIND, NULL));
        CHECK(!write_file("target", "through") && !strcmp(read_file("a/sub/file"), "through"));
        FAILS(mount("a", "target", NULL, MS_BIND, NULL), ENOTDIR);
        FAILS(rename("target", "x"), EBUSY);
        CHECK(!umount("target") && !*read_file("target") && !unlink("target"));

        // Moving
        CHECK(!mount("a", "c", NULL, MS_MOVE, NULL));
        CHECK(access("a/sub", F_OK) && !access("c/sub/deep/below", F_OK));
        FAILS(mount("c", "c/sub", NULL, MS_MOVE, NULL), ELOOP);
        FAILS(mount("c/sub", "a", NULL, MS_MOVE, NULL), EINVAL);
        FAILS(mount("nothing", "a", NULL, MS_BIND, NULL), ENOENT);
        FAILS(mount("c", "a", NULL, MS_PRIVATE | MS_SLAVE, NULL), EINVAL);
        FAILS(mount(NULL, "a", NULL, MS_PRIVATE, NULL), EINVAL);

        // An open file keeps what was taken away
        int fd = open("c/sub/file", O_RDONLY);
        FAILS(umount("c"), EBUSY);
        CHECK(!umount2("c", MNT_DETACH) && access("c/sub", F_OK));
        char text[8] = "";
        CHECK(read(fd, text, 7) == 7 && !strcmp(text, "through"));
        close(fd);
        CHECK(!umount("b") && !rmdir("a") && !rmdir("b") && !rmdir("c"));

        // Not what belongs to the system
        FAILS(mount("none", "/tmp", "ext4", 0, NULL), EPERM);
    });
    CHECK(EXITED(status, 0));
}

// Sandboxes forbid more user namespaces inside of them
static void test_max_user_ns(void) {
    int status = CHILD({
        enter_user();
        int fd = open("/proc/sys/user/max_user_namespaces", O_RDWR);
        CHECK(fd >= 0 && write(fd, "1", 1) == 1);
        CHECK(!unshare(CLONE_NEWUSER));
        FAILS(unshare(CLONE_NEWUSER), ENOSPC);
    });
    CHECK(EXITED(status, 0));
    int fd = open("/proc/sys/user/max_user_namespaces", O_RDONLY);
    char text[32] = "";
    CHECK(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && atoi(text) > 1);
    close(fd);
}

// A mount keeps a namespace, also when nobody is in it any more
static void test_keep(void) {
    int status = CHILD({
        enter_mounts();
        CHECK(!mount("none", "/tmp", "tmpfs", 0, NULL));
        close(open("/tmp/uts", O_CREAT | O_WRONLY, 0600));
        int inner = CHILD({
            CHECK(!unshare(CLONE_NEWUTS) && !sethostname("kept", 4));
            CHECK(!mount("/proc/self/ns/uts", "/tmp/uts", NULL, MS_BIND, NULL));
        });
        CHECK(EXITED(inner, 0));
        CHECK(!mount(NULL, "/tmp/uts", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL));
        CHECK(count_mounts("- nsfs nsfs") == 1 && count_mounts("uts:[") == 1);
        // A namespace cannot be mounted in itself
        FAILS(mount("/proc/self/ns/mnt", "/tmp/uts", NULL, MS_BIND, NULL), EINVAL);
        int fd = open("/tmp/uts", O_RDONLY);
        struct utsname name;
        CHECK(fd >= 0 && !setns(fd, CLONE_NEWUTS) && !uname(&name) && !strcmp(name.nodename, "kept"));
        close(fd);
        CHECK(!umount("/tmp/uts"));
    });
    CHECK(EXITED(status, 0));
}

static void test_locked(void) {
    int status = CHILD({
        enter_mounts();
        CHECK(!mkdir("a", 0755) && !mount("mine", "a", "tmpfs", MS_NODEV, NULL));
        CHECK(!mount(NULL, "a", NULL, MS_BIND | MS_REMOUNT | MS_NODEV | MS_RDONLY, NULL));
        // Below a second level everything is fixed
        enter_mounts();
        FAILS(umount("a"), EINVAL);
        FAILS(mount(NULL, "a", NULL, MS_BIND | MS_REMOUNT | MS_NODEV, NULL), EPERM);
        FAILS(mount(".", "/tmp", NULL, MS_BIND, NULL), EINVAL);
        CHECK(!mount(".", "/tmp", NULL, MS_BIND | MS_REC, NULL));
        CHECK(!mount(NULL, "a", NULL, MS_BIND | MS_REMOUNT | MS_NODEV | MS_RDONLY | MS_NOEXEC, NULL));
    });
    CHECK(EXITED(status, 0));
    rmdir("a");
}

static void test_pivot(void) {
    int status = CHILD({
        char cwd[PATH_MAX];
        struct stat st;
        enter_mounts();
        CHECK(!mkdir("root", 0755) && !mount("newroot", "root", "tmpfs", 0, NULL));
        CHECK(!mkdir("root/old", 0755) && !mkdir("root/dev", 0755) && !mkdir("root/here", 0755) && !mkdir("root/proc", 0755));
        FAILS(syscall(SYS_pivot_root, "root/here", "root/old"), EINVAL);
        CHECK(!mount("/proc", "root/proc", NULL, MS_BIND | MS_REC, NULL));
        CHECK(!syscall(SYS_pivot_root, "root", "root/old") && !chdir("/"));
        CHECK(!access("/here", F_OK) && !access("/old/proc", F_OK) && access("/etc", F_OK));
        CHECK(!mount("pts", "/dev", "devpts", 0, "newinstance,ptmxmode=0666,mode=620"));
        CHECK(!umount2("/old", MNT_DETACH) && !rmdir("/old") && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/"));
        CHECK(count_mounts("") == 3 || count_mounts(" / /proc") >= 1);
        CHECK(!strncmp(strstr(read_file("/proc/self/mounts"), "newroot"), "newroot / tmpfs rw", 18));

        // Only the terminals made here
        int master = open("/dev/ptmx", O_RDWR | O_NOCTTY), unlock = 0, number = -1;
        CHECK(master >= 0 && !ioctl(master, TIOCSPTLCK, &unlock) && !ioctl(master, TIOCGPTN, &number));
        snprintf(cwd, sizeof(cwd), "/dev/%d", number);
        CHECK(!stat(cwd, &st) && (st.st_mode & 0777) == 0620 && st.st_uid == 0);
        int slave = open(cwd, O_RDWR | O_NOCTTY);
        char text[4] = "";
        CHECK(slave >= 0 && write(slave, "hey", 3) == 3 && read(master, text, 3) == 3 && !strcmp(text, "hey"));
        close(slave);
        close(master);
        FAILS(stat(cwd, &st), ENOENT);

        // The way container programs do it: the old root ends up on top of the new one
        CHECK(!mkdir("/next", 0755) && !mount("second", "/next", "tmpfs", 0, NULL) && !mkdir("/next/inner", 0755));
        CHECK(!chdir("/next") && !syscall(SYS_pivot_root, ".", ".") && !umount2(".", MNT_DETACH) && !chdir("/"));
        CHECK(!access("/inner", F_OK) && access("/here", F_OK));
    });
    CHECK(EXITED(status, 0));
    rmdir("root");
}

static int pid_child(void* arg) {
    int* up = arg;
    int status;
    char byte, text[32] = "";
    failures = 0;
    CHECK(getpid() == 1 && syscall(SYS_gettid) == 1 && getppid() == 0);
    CHECK(getpgrp() == 0 && getsid(0) == 0);
    signal(SIGTERM, SIG_DFL);
    CHECK(!kill(1, SIGTERM) && !kill(1, SIGKILL)); // it cannot be killed from inside
    CHECK(!mkdir("proc", 0755) && !mount("proc", "proc", "proc", 0, NULL));
    CHECK(readlink("proc/self", text, 31) == 1 && !strcmp(text, "1"));
    CHECK(!strncmp(strstr(read_file("proc/self/status"), "NSpid:"), "NSpid:\t1\n", 9));
    CHECK(!strncmp(read_file("proc/self/stat"), "1 (", 3));

    // An orphan comes to us
    int pipe_fds[2];
    CHECK(!pipe(pipe_fds));
    int pid = fork();
    if (!pid) {
        if (!fork()) {
            while (getppid() != 1) sleep_ms(1);
            int me = getpid();
            write(pipe_fds[1], &me, sizeof(me));
            _exit(7);
        }
        _exit(getpid() == 2 && getppid() == 1 ? 0 : 1);
    }
    int orphan;
    CHECK(pid == 2 && waitpid(2, &status, 0) == 2 && EXITED(status, 0));
    CHECK(read(pipe_fds[0], &orphan, sizeof(orphan)) == sizeof(orphan) && orphan == 3);
    CHECK(waitpid(-1, &status, 0) == 3 && EXITED(status, 7));
    FAILS(waitpid(-1, &status, 0), ECHILD);
    FAILS(kill(3, 0), ESRCH);

    // Sessions and groups have numbers of the namespace too
    pid = fork();
    if (!pid) {
        CHECK(getpid() == 4 && setsid() == 4 && getsid(0) == 4 && getpgid(0) == 4);
        if (!fork()) {
            CHECK(!setpgid(0, 0) && getpgrp() == 5 && getsid(0) == 4);
            _exit(failures);
        }
        wait(&status);
        _exit(failures || !EXITED(status, 0));
    }
    CHECK(waitpid(pid, &status, 0) == 4 && EXITED(status, 0));
    int count = 0;
    DIR* d = opendir("proc");
    for (struct dirent* e; (e = readdir(d));) count += atoi(e->d_name) > 0;
    closedir(d);
    CHECK(count == 1);
    umount("proc");
    rmdir("proc");

    // A child that would never end by itself, and has a pipe open
    if (!fork()) {
        setsid();
        signal(SIGTERM, SIG_IGN);
        for (;;) pause();
    }
    write(up[1], "x", 1);
    if (failures) _exit(99);
    if (got[SIGUSR1]) _exit(5);
    for (;;) { pause(); if (got[SIGUSR1]) _exit(5); }
}

static void test_pids(void) {
    static char stack[65536] __attribute__((aligned(16)));
    int up[2];
    int status;
    char byte;
    char path[64];
    CHECK(!pipe(up));
    set_handler(SIGUSR1, handler, 0);
    int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | SIGCHLD;

    for (int round = 0; round < 2; round++) {
        got[SIGUSR1] = 0;
        int pid = clone(pid_child, stack + sizeof(stack), flags, up);
        CHECK(pid > 1);
        CHECK(read(up[0], &byte, 1) == 1);
        snprintf(path, sizeof(path), "/proc/%d/status", pid);
        char* numbers = strstr(read_file(path), "NSpid:");
        int outer = 0;
        int inner = 0;
        CHECK(numbers && sscanf(numbers, "NSpid: %d %d", &outer, &inner) == 2 && outer == pid && inner == 1);
        // From outside it is a process like others
        CHECK(!kill(pid, round ? SIGKILL : SIGUSR1));
        CHECK(waitpid(pid, &status, 0) == pid && (round ? KILLED(status, SIGKILL) : EXITED(status, 5)));
        // Those inside are gone too, or the pipe would still be open
        close(up[1]);
        CHECK(read(up[0], &byte, 1) == 0);
        close(up[0]);
        CHECK(!pipe(up));
        rmdir("proc");
    }
    close(up[0]); close(up[1]);

    status = CHILD({
        int s;
        CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWPID));
        CHECK(getpid() != 1);
        int first = fork();
        if (!first) { if (getpid() != 1) _exit(1); sleep_ms(50); _exit(0); }
        int second = fork();
        if (!second) _exit(getpid() == 2 ? 0 : 1);
        CHECK(second > 0 && waitpid(second, &s, 0) == second && EXITED(s, 0));
        CHECK(waitpid(first, &s, 0) == first && EXITED(s, 0));
        // The namespace ended with its first process
        FAILS(fork(), ENOMEM);
    });
    CHECK(EXITED(status, 0));
}

static int udp_to(int port, struct sockaddr_in* a) {
    *a = (struct sockaddr_in) { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = { htonl(INADDR_LOOPBACK) } };
    return socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
}

static int abstract_name(struct sockaddr_un* un, const char* name) {
    *un = (struct sockaddr_un) { .sun_family = AF_UNIX };
    strcpy(un->sun_path + 1, name);
    return offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name);
}

static void test_network(void) {
    struct sockaddr_in a;
    struct sockaddr_un un;
    char name[32];
    int status;
    // Others may run this test at the same time
    char unique[32];
    snprintf(unique, sizeof(unique), "ns-test-%d", getpid());
    int len = abstract_name(&un, unique);
    int outside = udp_to(0, &a);
    a.sin_port = 0;
    socklen_t size = sizeof(a);
    CHECK(!bind(outside, (void*)&a, size) && !getsockname(outside, (void*)&a, &size));
    int port = ntohs(a.sin_port);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(!bind(listener, (void*)&un, len) && !listen(listener, 1));

    for (int round = 0; round < 3; round++) {
        status = CHILD({
            struct ifreq ifr;
            struct sockaddr_in b;
            char buf[8];
            CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNET));
            CHECK(readlink("/proc/self/ns/net", name, 5) == 5 && !strncmp(name, "net:[", 5));
            struct if_nameindex* list = if_nameindex();
            CHECK(list && list[0].if_index && !strcmp(list[0].if_name, "lo") && !list[1].if_index);

            // Down at first, and then with its usual address
            int in = udp_to(port, &b);
            FAILS(sendto(in, "x", 1, 0, (void*)&b, sizeof(b)), ENETUNREACH);
            close(in);
            in = udp_to(port, &b);
            memset(&ifr, 0, sizeof(ifr));
            strcpy(ifr.ifr_name, "lo");
            CHECK(!ioctl(in, SIOCGIFFLAGS, &ifr) && !(ifr.ifr_flags & IFF_UP));
            ifr.ifr_flags |= IFF_UP;
            CHECK(!ioctl(in, SIOCSIFFLAGS, &ifr));

            // The port and the name are free here, and messages stay inside
            CHECK(!bind(in, (void*)&b, sizeof(b)));
            int out = udp_to(port, &b);
            CHECK(sendto(out, "in", 2, 0, (void*)&b, sizeof(b)) == 2);
            CHECK(recv(in, buf, sizeof(buf), 0) == 2);
            int s = socket(AF_UNIX, SOCK_STREAM, 0);
            FAILS(connect(s, (void*)&un, len), ECONNREFUSED);
            CHECK(!bind(s, (void*)&un, len));

            // TCP, with a connection that is still open at the end
            int l = socket(AF_INET, SOCK_STREAM, 0);
            CHECK(!bind(l, (void*)&b, sizeof(b)) && !listen(l, 1));
            int c = socket(AF_INET, SOCK_STREAM, 0);
            CHECK(!connect(c, (void*)&b, sizeof(b)));
            int peer = accept(l, NULL, NULL);
            CHECK(peer >= 0 && write(c, "tcp", 3) == 3 && read(peer, buf, 3) == 3);
            CHECK(strstr(read_file("/proc/self/net/dev"), "lo:") && !strstr(read_file("/proc/self/net/dev"), "eth"));
            CHECK(socket(AF_PACKET, SOCK_RAW, htons(0x0003)) >= 0); // allowed here
        });
        CHECK(EXITED(status, 0));
    }

    struct pollfd p = { outside, POLLIN, 0 };
    CHECK(poll(&p, 1, 0) == 0);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(!connect(s, (void*)&un, len));
    close(s); close(listener); close(outside);

    if (geteuid()) {
        CHECK(!unshare(0));
        FAILS(unshare(CLONE_NEWNET), EPERM);
    }
}

static void test_subreaper(void) {
    int status = CHILD({
        int on = 0;
        int s;
        CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1) && !prctl(PR_GET_CHILD_SUBREAPER, &on) && on == 1);
        int me = getpid();
        int pid = fork();
        if (!pid) {
            if (!fork()) {
                while (getppid() != me) sleep_ms(1);
                _exit(3);
            }
            _exit(0);
        }
        CHECK(waitpid(pid, &s, 0) == pid && EXITED(s, 0));
        CHECK(wait(&s) > 0 && EXITED(s, 3));
    });
    CHECK(EXITED(status, 0));
}

// In a namespace everybody can play user 0, so these work without being it
static void test_set_caps(void) {
    int status = CHILD({
        struct caps c;
        enter_user();
        CHECK(!get_caps(0, &c));
        struct caps less = { 1ULL << CAP_CHOWN, 1ULL << CAP_CHOWN | 1ULL << CAP_KILL | 1ULL << CAP_SETPCAP, 0 };
        FAILS(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_KILL, 0, 0), EPERM);
        CHECK(!set_caps(less) && !get_caps(0, &c) && c.effective == less.effective && c.permitted == less.permitted);
        struct caps more = { ALL, ALL, 0 };
        FAILS(set_caps(more), EPERM);
        less.effective |= 1ULL << CAP_SETPCAP;
        less.inheritable = 1ULL << CAP_KILL;
        CHECK(!set_caps(less));
        CHECK(!prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_KILL, 0, 0));
        CHECK(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_KILL, 0, 0) == 1);
        CHECK(!prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN) && !prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN));
        CHECK(!prctl(PR_SET_KEEPCAPS, 1) && prctl(PR_GET_KEEPCAPS) == 1 && prctl(PR_GET_SECUREBITS) == SECBIT_KEEP_CAPS);
        // User 0 gets everything in the bounding set back
        fflush(NULL);
        int pid = fork();
        if (!pid) {
            execl(self, self, "exec-root", NULL);
            _exit(1);
        }
        int s;
        CHECK(waitpid(pid, &s, 0) == pid && EXITED(s, 0));
        CHECK(!prctl(PR_SET_SECUREBITS, SECBIT_NOROOT | SECBIT_NOROOT_LOCKED));
        FAILS(prctl(PR_SET_SECUREBITS, 0), EPERM);
        pid = fork();
        if (!pid) {
            execl(self, self, "exec-ambient", NULL);
            _exit(1);
        }
        CHECK(waitpid(pid, &s, 0) == pid && EXITED(s, 0));
    });
    CHECK(EXITED(status, 0));
}

static void test_become_user(void) {
    if (getuid()) return;
    int status = CHILD({
        struct caps c;
        CHECK(!setresuid(0, 1000, 0) && !get_caps(0, &c) && !c.effective && c.permitted == ALL);
        CHECK(!setresuid(0, 0, 0) && !get_caps(0, &c) && c.effective == ALL);
        CHECK(setfsuid(1000) == 0 && setfsuid(-1) == 1000);
        CHECK(!get_caps(0, &c) && !(c.effective & 1 << CAP_CHOWN) && (c.effective & 1 << CAP_SETUID));
        int fd = open("mine", O_CREAT | O_RDWR, 0600);
        CHECK(fd < 0 && errno == EACCES);
        CHECK(setfsuid(0) == 1000 && !get_caps(0, &c) && c.effective == ALL);
        CHECK(!prctl(PR_SET_KEEPCAPS, 1) && !setresuid(1000, 1000, 1000));
        CHECK(!get_caps(0, &c) && !c.effective && c.permitted == ALL);
        struct caps some = { 1 << CAP_SETUID, 1 << CAP_SETUID, 0 };
        CHECK(!set_caps(some) && !setuid(5) && getuid() == 5);
        // CAP_SETUID was kept, as this was not user 0
        CHECK(!get_caps(0, &c) && c.effective == 1 << CAP_SETUID);
    });
    CHECK(EXITED(status, 0));

    status = CHILD({
        struct caps c;
        CHECK(!setuid(1000) && !get_caps(0, &c) && !c.effective && !c.permitted);
        FAILS(setuid(0), EPERM);
        // Until it says so itself, its files in /proc belong to user 0
        CHECK(!prctl(PR_SET_DUMPABLE, 1));
        enter_user();
        CHECK(getuid() == 0);
        FAILS(chown("/", 0, 0), EPERM);
        FAILS(setpriority(PRIO_PROCESS, 0, -5), EACCES);
    });
    CHECK(EXITED(status, 0));
}

static void test_creds_across(void) {
    int pair[2];
    int on = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
    CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)));
    int status = CHILD({
        enter_user();
        CHECK(getuid() == 0);
        write(pair[1], "x", 1);
    });
    CHECK(EXITED(status, 0));
    char byte, control[128];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(pair[0], &msg, 0) == 1);
    struct ucred* cred = (struct ucred*)CMSG_DATA(CMSG_FIRSTHDR(&msg));
    CHECK(CMSG_FIRSTHDR(&msg) && cred->uid == getuid() && cred->gid == getgid());
    close(pair[0]); close(pair[1]);
}

static const struct test tests[] = {
    { "capget", test_capget }, { "user_ns", test_user_ns }, { "uts", test_uts }, { "setns", test_setns },
    { "mounts", test_mounts }, { "keep", test_keep }, { "max_user_ns", test_max_user_ns }, { "locked", test_locked }, { "pivot", test_pivot },
    { "pids", test_pids }, { "network", test_network }, { "subreaper", test_subreaper },
    { "set_caps", test_set_caps }, { "become_user", test_become_user }, { "creds_across", test_creds_across },
};

int main(int argc, char** argv) {
    struct caps c;

    if (argc > 1 && !strcmp(argv[1], "exec-root")) {
        CHECK(!get_caps(0, &c) && c.effective == (ALL & ~(1ULL << CAP_SYS_ADMIN)) && c.permitted == c.effective);
        CHECK(!prctl(PR_GET_KEEPCAPS) && status_caps("CapAmb:") == 1 << CAP_KILL);
        return failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "exec-ambient")) {
        CHECK(!get_caps(0, &c) && c.effective == 1 << CAP_KILL && c.permitted == c.effective);
        return failures != 0;
    }
    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}
