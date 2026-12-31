// inotify, POSIX timers, pidfds, splice() and a few smaller calls
#include "check.h"
#include <fcntl.h>
#include <linux/sched.h>
#include <linux/types.h>
#include <poll.h>
#include <pthread.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <time.h>



static char* in_dir(const char* name) {
    static char paths[4][128];
    static int next;
    char* path = paths[next++ % 4];
    snprintf(path, 128, "%s/%s", dir, name);
    return path;
}

// The next event has to be this one
static int event(int fd, int wd, unsigned mask, const char* name) {
    static char buf[4096] __attribute__((aligned(8)));
    static int length, at;
    static unsigned cookie;
    if (at >= length) {
        length = read(fd, buf, sizeof(buf));
        at = 0;
        if (length <= 0) { length = 0; printf("no event, wanted %x %s\n", mask, name); return 0; }
    }
    struct inotify_event* e = (void*)(buf + at);
    at += sizeof(*e) + e->len;
    int ok = e->wd == wd && e->mask == mask && (name ? e->len && !(e->len % 16) && !strcmp(e->name, name) : !e->len);
    if (mask & IN_MOVED_FROM) cookie = e->cookie;
    if (mask & IN_MOVED_TO) ok = ok && cookie && e->cookie == cookie;
    else if (!(mask & IN_MOVED_FROM)) ok = ok && !e->cookie;
    if (!ok) printf("got wd %d mask %x %s, wanted %d %x %s\n", e->wd, e->mask, e->len ? e->name : "-", wd, mask, name ? name : "-");
    return ok;
}

static int make_file(const char* path) { return close(open(path, O_CREAT | O_WRONLY, 0600)); }

static void test_inotify(void) {
    int n = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    char c;
    int left = -1;
    CHECK(n >= 0 && fcntl(n, F_GETFD) == FD_CLOEXEC);
    FAILS(read(n, &c, 1), EAGAIN);
    FAILS(inotify_init1(1), EINVAL);
    FAILS(inotify_add_watch(n, in_dir("none"), IN_CREATE), ENOENT);
    FAILS(inotify_add_watch(n, dir, 0), EINVAL);
    FAILS(inotify_add_watch(0, dir, IN_CREATE), EINVAL);
    FAILS(inotify_add_watch(99, dir, IN_CREATE), EBADF);
    int d = inotify_add_watch(n, dir, IN_ALL_EVENTS & ~(IN_ACCESS));
    CHECK(d == 1 && inotify_add_watch(n, dir, IN_ALL_EVENTS & ~(IN_ACCESS)) == d);
    FAILS(inotify_add_watch(n, dir, IN_CREATE | IN_MASK_CREATE), EEXIST);

    struct pollfd p = { n, POLLIN };
    CHECK(poll(&p, 1, 0) == 0);
    int f = open(in_dir("a"), O_CREAT | O_RDWR, 0600);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN && !ioctl(n, FIONREAD, &left) && left == 64);
    FAILS(read(n, &c, 1), EINVAL);
    CHECK(event(n, d, IN_CREATE, "a") && event(n, d, IN_OPEN, "a"));
    // The same event again is reported once
    CHECK(write(f, "x", 1) == 1 && write(f, "y", 1) == 1 && !close(f));
    CHECK(event(n, d, IN_MODIFY, "a") && event(n, d, IN_CLOSE_WRITE, "a"));
    CHECK(!chmod(in_dir("a"), 0644) && event(n, d, IN_ATTRIB, "a"));
    CHECK(!truncate(in_dir("a"), 0) && event(n, d, IN_MODIFY, "a"));

    int w = inotify_add_watch(n, in_dir("a"), IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF);
    CHECK(w == 2 && !rename(in_dir("a"), in_dir("a name of more than fifteen bytes")));
    CHECK(event(n, d, IN_MOVED_FROM, "a") && event(n, d, IN_MOVED_TO, "a name of more than fifteen bytes") && event(n, w, IN_MOVE_SELF, NULL));
    CHECK(!link(in_dir("a name of more than fifteen bytes"), in_dir("b")));
    CHECK(event(n, w, IN_ATTRIB, NULL) && event(n, d, IN_CREATE, "b"));
    CHECK(!unlink(in_dir("b")) && event(n, w, IN_ATTRIB, NULL) && event(n, d, IN_DELETE, "b"));
    CHECK(!unlink(in_dir("a name of more than fifteen bytes")) && event(n, w, IN_ATTRIB, NULL) &&
          event(n, w, IN_DELETE_SELF, NULL) && event(n, w, IN_IGNORED, NULL) && event(n, d, IN_DELETE, "a name of more than fifteen bytes"));
    FAILS(inotify_rm_watch(n, w), EINVAL);

    CHECK(!mkdir(in_dir("sub"), 0700) && event(n, d, IN_CREATE | IN_ISDIR, "sub"));
    w = inotify_add_watch(n, in_dir("sub"), IN_CREATE | IN_ONESHOT | IN_ONLYDIR);
    CHECK(w == 3 && !make_file(in_dir("sub/x")) && event(n, w, IN_CREATE, "x") && event(n, w, IN_IGNORED, NULL));
    CHECK(!make_file(in_dir("sub/y")) && !unlink(in_dir("sub/x")) && !unlink(in_dir("sub/y")));
    CHECK(!rmdir(in_dir("sub")) && event(n, d, IN_DELETE | IN_ISDIR, "sub"));
    CHECK(!make_file(in_dir("f")) && event(n, d, IN_CREATE, "f") && event(n, d, IN_OPEN, "f") && event(n, d, IN_CLOSE_WRITE, "f"));
    FAILS(inotify_add_watch(n, in_dir("f"), IN_OPEN | IN_ONLYDIR), ENOTDIR);
    CHECK(!inotify_rm_watch(n, d) && event(n, d, IN_IGNORED, NULL) && !unlink(in_dir("f")));
    FAILS(read(n, &c, 1), EAGAIN);

    // Without the directory
    CHECK(!make_file(in_dir("f")));
    w = inotify_add_watch(n, in_dir("f"), IN_ACCESS | IN_MODIFY | IN_CLOSE);
    f = open(in_dir("f"), O_RDWR);
    CHECK(write(f, "x", 1) == 1 && pread(f, &c, 1, 0) == 1 && !ftruncate(f, 0) && !close(f));
    CHECK(event(n, w, IN_MODIFY, NULL) && event(n, w, IN_ACCESS, NULL) && event(n, w, IN_MODIFY, NULL) && event(n, w, IN_CLOSE_WRITE, NULL));
    CHECK(!unlink(in_dir("f")) && event(n, w, IN_IGNORED, NULL));

    // The wait ends
    int b = inotify_init();
    w = inotify_add_watch(b, dir, IN_CREATE);
    int pid = fork();
    if (!pid) { usleep(20000); make_file(in_dir("late")); _exit(0); }
    CHECK(event(b, w, IN_CREATE, "late") && waitpid(pid, NULL, 0) == pid && !unlink(in_dir("late")));

    // More than there is room for
    w = inotify_add_watch(n, dir, IN_CREATE | IN_DELETE);
    for (int i = 0; i < 8300; i++) CHECK(!symlink("x", in_dir("m")) && !unlink(in_dir("m")));
    int overflow = 0;
    static char buf[65536] __attribute__((aligned(8)));
    for (int size; (size = read(n, buf, sizeof(buf))) > 0;) {
        for (struct inotify_event* e = (void*)buf; (char*)e < buf + size; e = (void*)((char*)(e + 1) + e->len))
            overflow += e->mask == IN_Q_OVERFLOW && e->wd == -1;
    }
    CHECK(overflow == 1);
    close(b);
    close(n);
}

static void test_unmount(void) {
    if (geteuid()) return;
    CHECK(EXITED(CHILD({
        if (unshare(CLONE_NEWNS)) _exit(failures);
        mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL);
        CHECK(!mount("tmpfs", dir, "tmpfs", 0, NULL) && !make_file(in_dir("f")));
        int n = inotify_init1(IN_NONBLOCK);
        int w = inotify_add_watch(n, in_dir("f"), IN_OPEN);
        CHECK(w == 1 && !umount(dir));
        CHECK(event(n, w, IN_UNMOUNT, NULL) && event(n, w, IN_IGNORED, NULL));
    }), 0));
}

static volatile int count;
static siginfo_t last;
static void on_timer(int sig, siginfo_t* info, void* context) { count++; last = *info; }

static struct itimerspec ms(long value, long interval) {
    return (struct itimerspec) { { interval / 1000, interval % 1000 * 1000000 }, { value / 1000, value % 1000 * 1000000 } };
}

static void* thread_main(void* arg) {
    *(int*)arg = syscall(SYS_gettid);
    sigset_t set;
    sigemptyset(&set); sigaddset(&set, SIGRTMIN + 1);
    siginfo_t info;
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    *(int*)arg = -*(int*)arg;
    return (void*)(long)(sigwaitinfo(&set, &info) == SIGRTMIN + 1 && info.si_value.sival_int == 9);
}

static void test_timers(void) {
    struct sigaction action = { .sa_sigaction = on_timer, .sa_flags = SA_SIGINFO | SA_RESTART };
    sigaction(SIGRTMIN, &action, NULL);
    sigaction(SIGALRM, &action, NULL);
    struct sigevent e = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN, .sigev_value.sival_int = 77 };
    struct itimerspec t, old;
    int id, id2;
    FAILS(syscall(SYS_timer_create, 55, &e, &id), EINVAL);
    CHECK(!syscall(SYS_timer_create, CLOCK_MONOTONIC, &e, &id) && !syscall(SYS_timer_create, CLOCK_REALTIME, NULL, &id2) && id != id2);
    e.sigev_signo = 99;
    FAILS(syscall(SYS_timer_create, CLOCK_MONOTONIC, &e, &id), EINVAL);
    t = ms(300, 0);
    CHECK(!syscall(SYS_timer_settime, id, 0, &t, &old) && !old.it_value.tv_sec && !old.it_value.tv_nsec);
    CHECK(!syscall(SYS_timer_gettime, id, &old) && old.it_value.tv_nsec > 0 && old.it_value.tv_nsec <= 300000000);
    while (!count) pause();
    CHECK(last.si_signo == SIGRTMIN && last.si_code == SI_TIMER && last.si_timerid == id && last.si_value.sival_int == 77 && !last.si_overrun);
    CHECK(!syscall(SYS_timer_gettime, id, &old) && !old.it_value.tv_nsec);
    usleep(40000);
    CHECK(count == 1);

    // Periodic. Signals that nobody takes are counted, not queued.
    sigset_t set;
    sigemptyset(&set); sigaddset(&set, SIGRTMIN);
    t = ms(5, 5);
    count = 0;
    CHECK(!syscall(SYS_timer_settime, id, 0, &t, NULL));
    while (count < 3) pause();
    sigprocmask(SIG_BLOCK, &set, NULL);
    usleep(100000);
    count = 0;
    t = ms(0, 0);
    CHECK(!syscall(SYS_timer_gettime, id, &old) && old.it_interval.tv_nsec == 5000000 && old.it_value.tv_nsec > 0);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    CHECK(count == 1 && last.si_overrun >= 10 && syscall(SYS_timer_getoverrun, id) == last.si_overrun);
    CHECK(!syscall(SYS_timer_settime, id, 0, &t, NULL));
    count = 0;
    usleep(30000);
    CHECK(!count);

    // Another clock, an absolute time, the default signal
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    t = ms(0, 0);
    t.it_value = now;
    CHECK(!syscall(SYS_timer_settime, id2, TIMER_ABSTIME, &t, NULL));
    for (int i = 0; i < 1000 && !count; i++) usleep(1000);
    CHECK(count == 1 && last.si_signo == SIGALRM && last.si_value.sival_int == id2);
    t.it_value.tv_nsec = 1000000000;
    FAILS(syscall(SYS_timer_settime, id2, 0, &t, NULL), EINVAL);
    CHECK(!syscall(SYS_timer_delete, id2) && !syscall(SYS_timer_delete, id));
    FAILS(syscall(SYS_timer_delete, id), EINVAL);
    FAILS(syscall(SYS_timer_gettime, id, &old), EINVAL);

    // For one thread
    volatile int tid = 0;
    pthread_t thread;
    void* ok;
    pthread_create(&thread, NULL, thread_main, (void*)&tid);
    while (tid >= 0) usleep(1000);
    e = (struct sigevent) { .sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGRTMIN + 1, .sigev_value.sival_int = 9 };
    e._sigev_un._tid = -tid;
    t = ms(5, 0);
    CHECK(!syscall(SYS_timer_create, CLOCK_MONOTONIC, &e, &id) && !syscall(SYS_timer_settime, id, 0, &t, NULL));
    CHECK(!pthread_join(thread, &ok) && ok);
    e._sigev_un._tid = 1;
    FAILS(syscall(SYS_timer_create, CLOCK_MONOTONIC, &e, &id2), EINVAL);
    // Ignored signals do not stop it, and it is not inherited
    signal(SIGRTMIN, SIG_IGN);
    e = (struct sigevent) { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN };
    CHECK(!syscall(SYS_timer_create, CLOCK_MONOTONIC, &e, &id2));
    t = ms(5, 5);
    CHECK(!syscall(SYS_timer_settime, id2, 0, &t, NULL));
    usleep(20000);
    count = 0;
    sigaction(SIGRTMIN, &action, NULL);
    for (int i = 0; i < 1000 && !count; i++) usleep(1000);
    CHECK(count);
    CHECK(EXITED(CHILD({ FAILS(syscall(SYS_timer_gettime, id2, &old), EINVAL); }), 0));
    CHECK(!syscall(SYS_timer_delete, id2));
}

static void test_pidfd(void) {
    int ends[2];
    char c, text[256];
    pipe(ends);
    int pid = fork();
    if (!pid) { read(ends[0], &c, 1); _exit(5); }
    int fd = syscall(SYS_pidfd_open, pid, 0);
    struct pollfd p = { fd, POLLIN };
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && poll(&p, 1, 0) == 0);
    snprintf(text, sizeof(text), "/proc/self/fdinfo/%d", fd);
    int info = open(text, O_RDONLY);
    char* found = NULL;
    memset(text, 0, sizeof(text));
    CHECK(read(info, text, sizeof(text) - 1) > 0 && (found = strstr(text, "\nPid:\t")) && atoi(found + 6) == pid);
    close(info);
    FAILS(syscall(SYS_pidfd_open, 0, 0), EINVAL);
    FAILS(syscall(SYS_pidfd_open, pid, 1), EINVAL);
    FAILS(syscall(SYS_pidfd_open, 4000000, 0), ESRCH);
    CHECK(!syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0));
    FAILS(syscall(SYS_pidfd_send_signal, 0, 0, NULL, 0), EBADF);
    FAILS(syscall(SYS_pidfd_send_signal, fd, 0, NULL, 64), EINVAL);
    siginfo_t si = { 0 };
    CHECK(!waitid(3, fd, &si, WEXITED | WNOHANG) && !si.si_pid);
    // One of its descriptors
    int theirs = syscall(SYS_pidfd_getfd, fd, ends[1], 0);
    struct stat a, b;
    CHECK(theirs >= 0 && !fstat(theirs, &a) && !fstat(ends[1], &b) && a.st_ino == b.st_ino && !close(theirs));
    FAILS(syscall(SYS_pidfd_getfd, fd, 99, 0), EBADF);
    write(ends[1], "x", 1);
    CHECK(poll(&p, 1, 5000) == 1 && p.revents & POLLIN);
    CHECK(!waitid(3, fd, &si, WEXITED) && si.si_pid == pid && si.si_status == 5 && si.si_code == CLD_EXITED);
    CHECK(poll(&p, 1, 0) == 1 && p.revents & POLLIN);
    FAILS(syscall(SYS_pidfd_send_signal, fd, SIGTERM, NULL, 0), ESRCH);
    FAILS(waitid(3, fd, &si, WEXITED), ECHILD);
    close(fd);

    // Together with the process
    fd = -1;
    struct clone_args args = { .flags = CLONE_PIDFD, .pidfd = (uintptr_t)&fd, .exit_signal = SIGCHLD };
    pid = syscall(SYS_clone3, &args, sizeof(args));
    if (!pid) { pause(); _exit(0); }
    CHECK(pid > 0 && fd >= 0 && !syscall(SYS_pidfd_send_signal, fd, SIGKILL, NULL, 0));
    CHECK(!waitid(3, fd, &si, WEXITED) && si.si_pid == pid && si.si_code == CLD_KILLED);
    close(fd);
    args.flags |= CLONE_THREAD | CLONE_SIGHAND | CLONE_VM | CLONE_DETACHED;
    args.exit_signal = 0;
    FAILS(syscall(SYS_clone3, &args, sizeof(args)), EINVAL);
    close(ends[0]); close(ends[1]);
}

static void test_splice(void) {
    int p[2], q[2], s[2];
    char buf[64];
    static char big[200000], back[200000];
    pipe(p); pipe(q); socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    int f = open(in_dir("data"), O_CREAT | O_RDWR, 0600);
    for (int i = 0; i < (int)sizeof(big); i++) big[i] = i * 7 + i / 251;
    CHECK(write(f, big, sizeof(big)) == sizeof(big));
    loff_t at = 1000;
    CHECK(splice(f, &at, p[1], NULL, 10, 0) == 10 && at == 1010 && lseek(f, 0, SEEK_CUR) == sizeof(big));
    CHECK(tee(p[0], q[1], 100, 0) == 10 && read(q[0], buf, 64) == 10 && !memcmp(buf, big + 1000, 10));
    CHECK(splice(p[0], NULL, s[0], NULL, 100, 0) == 10 && read(s[1], buf, 64) == 10 && !memcmp(buf, big + 1000, 10));
    CHECK(write(s[1], "hello", 5) == 5 && splice(s[0], NULL, p[1], NULL, 100, 0) == 5);
    CHECK(splice(p[0], NULL, q[1], NULL, 3, 0) == 3 && read(q[0], buf, 64) == 3 && !memcmp(buf, "hel", 3) && read(p[0], buf, 64) == 2);
    FAILS(splice(p[0], NULL, q[1], NULL, 3, SPLICE_F_NONBLOCK), EAGAIN);
    FAILS(splice(f, NULL, f, NULL, 3, 0), EINVAL);
    FAILS(splice(p[0], &at, q[1], NULL, 3, 0), ESPIPE);
    FAILS(splice(p[0], NULL, 99, NULL, 3, 0), EBADF);
    FAILS(splice(p[0], NULL, q[1], NULL, 3, 0x100), EINVAL);
    FAILS(tee(f, q[1], 3, 0), EINVAL);
    CHECK(fcntl(p[0], F_GETPIPE_SZ) == 65536 && fcntl(p[0], F_SETPIPE_SZ, 4096) >= 4096);
    fcntl(p[0], F_SETPIPE_SZ, 65536);
    struct iovec iov[2] = { { "ab", 2 }, { "cd", 2 } };
    CHECK(vmsplice(p[1], iov, 2, 0) == 4 && read(p[0], buf, 64) == 4 && !memcmp(buf, "abcd", 4));

    // All of it, through a pipe
    int g = open(in_dir("copy"), O_CREAT | O_RDWR, 0600);
    lseek(f, 0, SEEK_SET);
    int pid = fork();
    if (!pid) { close(p[0]); while (splice(f, NULL, p[1], NULL, 1 << 20, SPLICE_F_MOVE) > 0) {} _exit(0); }
    close(p[1]);
    int n, sum = 0;
    while ((n = splice(p[0], NULL, g, NULL, 1 << 20, 0)) > 0) sum += n;
    CHECK(!n && sum == sizeof(big) && pread(g, back, sizeof(back), 0) == sizeof(back) && !memcmp(big, back, sizeof(big)));
    waitpid(pid, NULL, 0);
    signal(SIGPIPE, SIG_IGN);
    close(q[0]);
    at = 0;
    FAILS(splice(f, &at, q[1], NULL, 3, 0), EPIPE);

    loff_t from = 5, to = 0;
    CHECK(!ftruncate(g, 0) && copy_file_range(f, &from, g, &to, 100000, 0) == 100000 && from == 100005 && to == 100000);
    CHECK(pread(g, back, sizeof(back), 0) == 100000 && !memcmp(big + 5, back, 100000));
    from = 10; to = 20;
    FAILS(copy_file_range(f, &from, f, &to, 50, 0), EINVAL);
    from = sizeof(big);
    CHECK(copy_file_range(f, &from, g, &to, 50, 0) == 0);
    FAILS(copy_file_range(f, NULL, q[1], NULL, 50, 0), EINVAL);
    unlink(in_dir("data")); unlink(in_dir("copy"));
    close(f); close(g); close(p[0]); close(q[1]); close(s[0]); close(s[1]);
}

struct attr { unsigned size, policy; unsigned long long flags; int nice; unsigned priority; unsigned long long runtime, deadline, period; };

static void test_small(void) {
    struct attr a = { 0 };
    struct timespec t = { 5, 5 };
    CHECK(!syscall(SYS_sched_getattr, 0, &a, sizeof(a), 0) && a.size == sizeof(a) && a.policy == 0 && a.nice == getpriority(PRIO_PROCESS, 0));
    FAILS(syscall(SYS_sched_getattr, 0, &a, 8, 0), EINVAL);
    CHECK(EXITED(CHILD({
        a.nice = 7;
        CHECK(!syscall(SYS_sched_setattr, 0, &a, 0) && getpriority(PRIO_PROCESS, 0) == 7);
        a.policy = 77;
        FAILS(syscall(SYS_sched_setattr, 0, &a, 0), EINVAL);
    }), 0));
    CHECK(!sched_rr_get_interval(0, &t) && !t.tv_sec);

    char buf[64];
    FAILS(getxattr(in_dir("none"), "user.a", buf, 64), ENOENT);
    FAILS(fgetxattr(99, "user.a", buf, 64), EBADF);
    CHECK(getxattr("/proc/self/stat", "user.a", buf, 64) == -1 && (errno == EOPNOTSUPP || errno == ENODATA));
    CHECK(listxattr("/proc/self/stat", buf, 64) == 0);
}

static const struct test tests[] = {
    { "inotify", test_inotify }, { "unmount", test_unmount }, { "timers", test_timers }, { "pidfd", test_pidfd },
    { "splice", test_splice }, { "small", test_small },
};

int main(int argc, char** argv) {
    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}
