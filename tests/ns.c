// Capabilities and namespaces. Runs as user 0 and as anybody else.

#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/securebits.h>
#include <sched.h>
#include <sys/fsuid.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <grp.h>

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
    static char buf[4096];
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
