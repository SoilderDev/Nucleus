// Checks the system call interface. The same binary has to pass on Linux and on
// Nucleus: see run.sh.

#include "check.h"
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static void test_files(void) {
    char buf[128];
    struct stat st, st2;
    int fd = open("a", O_CREAT | O_RDWR | O_EXCL, 0640);

    CHECK(fd >= 0);
    FAILS(open("a", O_CREAT | O_EXCL | O_RDWR, 0600), EEXIST);
    CHECK(write(fd, "hello world", 11) == 11);
    CHECK(lseek(fd, 6, SEEK_SET) == 6);
    CHECK(read(fd, buf, sizeof(buf)) == 5 && !memcmp(buf, "world", 5));
    CHECK(read(fd, buf, sizeof(buf)) == 0);
    CHECK(pread(fd, buf, 5, 0) == 5 && !memcmp(buf, "hello", 5));
    CHECK(pwrite(fd, "J", 1, 0) == 1);
    CHECK(lseek(fd, 0, SEEK_CUR) == 11);
    CHECK(lseek(fd, -1, SEEK_END) == 10);
    FAILS(lseek(fd, -1, SEEK_SET), EINVAL);
    FAILS(lseek(fd, 0, 99), EINVAL);
    FAILS(pread(fd, buf, 1, -1), EINVAL);
    CHECK(!fstat(fd, &st) && st.st_size == 11 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0640 && st.st_nlink == 1);
    CHECK(!stat("a", &st2) && st2.st_ino == st.st_ino && st2.st_dev == st.st_dev);
    CHECK(llabs(st.st_mtime - time(NULL)) < 100);
    FAILS(stat("missing", &st), ENOENT);
    FAILS(stat("a/b", &st), ENOTDIR);
    FAILS(open("", O_RDONLY), ENOENT);
    FAILS(open(".", O_RDWR), EISDIR);
    FAILS(open("a", O_RDONLY | O_DIRECTORY), ENOTDIR);
    FAILS(syscall(SYS_open, (char*)8, O_RDONLY), EFAULT);

    // After a failed copy the position must not move
    lseek(fd, 0, SEEK_SET);
    FAILS(read(fd, (void*)8, 4), EFAULT);
    CHECK(lseek(fd, 0, SEEK_CUR) == 0);
    FAILS(write(fd, (void*)8, 4), EFAULT);
    FAILS(read(99, buf, 1), EBADF);
    FAILS(close(99), EBADF);

    int wo = open("a", O_WRONLY | O_APPEND);
    FAILS(read(wo, buf, 1), EBADF);
    CHECK(write(wo, "!", 1) == 1 && lseek(wo, 0, SEEK_CUR) == 12);
    CHECK((fcntl(wo, F_GETFL) & (O_ACCMODE | O_APPEND)) == (O_WRONLY | O_APPEND));
    CHECK(!fcntl(wo, F_SETFL, O_NONBLOCK) && (fcntl(wo, F_GETFL) & (O_APPEND | O_NONBLOCK)) == O_NONBLOCK);
    close(wo);

    char big[4096];
    memset(big, 'x', sizeof(big));
    struct iovec iov[3] = { { "ab", 2 }, { NULL, 0 }, { big, sizeof(big) } };
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && writev(fd, iov, 3) == 4098);
    char x[3], y[4095];
    struct iovec in[2] = { { x, 3 }, { y, 4095 } };
    CHECK(preadv(fd, in, 2, 0) == 4098 && !memcmp(x, "abx", 3) && y[4094] == 'x');
    FAILS(readv(fd, in, -1), EINVAL);

    CHECK(!ftruncate(fd, 5) && !fstat(fd, &st) && st.st_size == 5);
    CHECK(!truncate("a", 10000) && pread(fd, buf, 1, 9999) == 1 && buf[0] == 0);
    FAILS(ftruncate(fd, -1), EINVAL);
    CHECK(!fsync(fd));

    struct statx sx;
    CHECK(!statx(AT_FDCWD, "a", 0, STATX_BASIC_STATS, &sx) && sx.stx_size == 10000 && sx.stx_ino == st.st_ino);
    CHECK(!statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx) && sx.stx_size == 10000);
    FAILS(fstatat(AT_FDCWD, "a", &st, 0x80000), EINVAL);

    struct timespec times[2] = { { 100, 5 }, { 200, 7 } };
    CHECK(!utimensat(AT_FDCWD, "a", times, 0) && !stat("a", &st));
    CHECK(st.st_atim.tv_sec == 100 && st.st_atim.tv_nsec == 5 && st.st_mtim.tv_sec == 200 && st.st_mtim.tv_nsec == 7);
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_nsec = UTIME_NOW;
    CHECK(!futimens(fd, times) && !fstat(fd, &st) && st.st_atim.tv_sec == 100 && st.st_mtim.tv_sec > 1000000);

    int out = open("b", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(pwrite(fd, "0123456789", 10, 0) == 10);
    off_t off = 2;
    CHECK(sendfile(out, fd, &off, 5) == 5 && off == 7 && pread(out, buf, 9, 0) == 5 && !memcmp(buf, "23456", 5));
    close(out);
    close(fd);
    CHECK(!unlink("a") && !unlink("b"));
    FAILS(unlink("a"), ENOENT);
    FAILS(unlink("."), EISDIR);
}

static void test_dirs(void) {
    char buf[256], cwd[256];
    struct stat st;

    CHECK(!mkdir("d", 0755));
    FAILS(mkdir("d", 0755), EEXIST);
    CHECK(!symlink("d", "s") && readlink("s", buf, sizeof(buf)) == 1 && buf[0] == 'd');
    FAILS(readlink("d", buf, sizeof(buf)), EINVAL);
    CHECK(!lstat("s", &st) && S_ISLNK(st.st_mode) && st.st_size == 1);
    CHECK(!stat("s", &st) && S_ISDIR(st.st_mode) && st.st_nlink == 2);
    FAILS(open("s", O_RDONLY | O_NOFOLLOW), ELOOP);
    CHECK(!symlink("loop", "loop"));
    FAILS(open("loop", O_RDONLY), ELOOP);
    unlink("loop");

    CHECK(getcwd(cwd, sizeof(cwd)) && !chdir("d") && getcwd(buf, sizeof(buf)));
    CHECK(!strcmp(buf + strlen(cwd), "/d"));
    CHECK(syscall(SYS_getcwd, buf, sizeof(buf)) == (long)strlen(buf) + 1);
    FAILS(syscall(SYS_getcwd, buf, 3), ERANGE);
    CHECK(!chdir(".."));

    int dfd = open("d", O_RDONLY | O_DIRECTORY);
    for (int i = 0; i < 100; i++) {
        snprintf(buf, sizeof(buf), "file-%03d", i);
        close(openat(dfd, buf, O_CREAT | O_WRONLY, 0600));
    }
    FAILS(rmdir("d"), ENOTEMPTY);
    FAILS(unlinkat(AT_FDCWD, "d", 0), EISDIR);
    CHECK(!faccessat(dfd, "file-000", R_OK, 0));
    FAILS(faccessat(dfd, "file-100", F_OK, 0), ENOENT);

    // Remove files while reading, as rm -r does
    DIR* d = opendir("d");
    struct dirent* e;
    int seen = 0, dots = 0;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') { dots++; CHECK(e->d_type == DT_DIR); continue; }
        CHECK(e->d_type == DT_REG);
        CHECK(!unlinkat(dfd, e->d_name, 0));
        seen++;
    }
    CHECK(seen == 100 && dots == 2);
    closedir(d);
    FAILS(syscall(SYS_getdents64, dfd, buf, 10), EINVAL);

    CHECK(!rename("d", "e"));
    FAILS(stat("d", &st), ENOENT);
    close(open("f", O_CREAT | O_WRONLY, 0600));
    CHECK(!link("f", "g") && !stat("g", &st) && st.st_nlink == 2);
    FAILS(link("e", "h"), EPERM);
    FAILS(rename("f", "e"), EISDIR);
    FAILS(rename("e", "f"), ENOTDIR);
    FAILS(rename("e", "e/x"), EINVAL);
    FAILS(renameat2(AT_FDCWD, "f", AT_FDCWD, "g", RENAME_NOREPLACE), EEXIST);
    CHECK(!rename("f", "e/f") && !stat("e/f", &st));
    CHECK(!fchdir(dfd) && !access("f", F_OK) && !chdir(".."));
    CHECK(!unlink("e/f") && !unlink("g") && !unlink("s") && !rmdir("e"));
    close(dfd);

    mode_t old = umask(077);
    close(open("m", O_CREAT | O_WRONLY, 0666));
    CHECK(!stat("m", &st) && (st.st_mode & 0777) == 0600);
    CHECK(umask(old) == 077);
    CHECK(!chmod("m", 04755) && !stat("m", &st) && (st.st_mode & 07777) == 04755);
    unlink("m");

    int p = open("/", O_PATH);
    CHECK(p >= 0 && !fstat(p, &st) && S_ISDIR(st.st_mode));
    FAILS(read(p, buf, 1), EBADF);
    FAILS(ioctl(p, FIONREAD, buf), EBADF);
    close(p);

    struct statfs sf;
    CHECK(!statfs(".", &sf) && sf.f_namelen == 255 && sf.f_type);

    char name[300];
    memset(name, 'n', sizeof(name));
    name[299] = 0;
    FAILS(open(name, O_RDONLY), ENAMETOOLONG);
}

static void test_fds(void) {
    int a = open("/dev/null", O_RDWR);
    int b = dup(a);

    CHECK(b > a);
    CHECK(dup2(a, 50) == 50 && dup2(50, 50) == 50);
    FAILS(dup3(a, a, 0), EINVAL);
    FAILS(dup2(77, 50), EBADF);
    FAILS(dup2(a, -1), EBADF);
    CHECK(fcntl(50, F_GETFD) == 0 && !fcntl(50, F_SETFD, FD_CLOEXEC) && fcntl(50, F_GETFD) == FD_CLOEXEC);
    CHECK(dup(50) != 50);
    CHECK(fcntl(a, F_DUPFD_CLOEXEC, 60) == 60 && fcntl(60, F_GETFD) == FD_CLOEXEC);
    CHECK(ioctl(60, FIONCLEX) == 0 && fcntl(60, F_GETFD) == 0);
    FAILS(fcntl(a, F_DUPFD, -1), EINVAL);
    FAILS(ioctl(a, TCGETS, 0), ENOTTY);
    CHECK(!syscall(SYS_close_range, b, 100, 0));
    FAILS(fcntl(50, F_GETFD), EBADF);
    FAILS(syscall(SYS_close_range, 5, 4, 0), EINVAL);

    struct rlimit rl;
    CHECK(!getrlimit(RLIMIT_NOFILE, &rl));
    CHECK(EXITED(CHILD({
        struct rlimit small = { 10, rl.rlim_max };
        CHECK(!setrlimit(RLIMIT_NOFILE, &small));
        int fd;
        while ((fd = dup(0)) >= 0) CHECK(fd < 10);
        CHECK(errno == EMFILE);
    }), 0));

    struct stat st;
    CHECK(!fstat(a, &st) && S_ISCHR(st.st_mode) && st.st_rdev == 0x103);
    char c = 1;
    int zero = open("/dev/zero", O_RDONLY);
    CHECK(read(zero, &c, 1) == 1 && !c);
    int full = open("/dev/full", O_WRONLY);
    FAILS(write(full, &c, 1), ENOSPC);
    close(full);
    close(zero);
    close(a);
}

static int set_range(int fd, int cmd, int type, long start, long length) {
    struct flock lock = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length };

    return fcntl(fd, cmd, &lock);
}

// What another process sees: the type, first byte and length of the first conflict
static int other_sees(const char* name, long start, int type, long first, long length) {
    return EXITED(CHILD({
        int fd = open(name, O_RDWR);
        struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = start, .l_len = 1 };

        CHECK(!fcntl(fd, F_GETLK, &lock));
        if (lock.l_type != type) _exit(1);
        if (type == F_UNLCK) _exit(0);
        CHECK(lock.l_pid == getppid());
        _exit(lock.l_start != first || lock.l_len != length);
    }), 0);
}

static void test_locks(void) {
    int a = open("locked", O_RDWR | O_CREAT, 0644), b = open("locked", O_RDWR), r = open("locked", O_RDONLY);
    int p[2];

    CHECK(write(a, "0123456789", 10) == 10);

    // Ranges are cut and put together again
    CHECK(!set_range(a, F_SETLK, F_WRLCK, 0, 100));
    CHECK(!set_range(b, F_SETLK, F_WRLCK, 50, 100));
    CHECK(other_sees("locked", 149, F_WRLCK, 0, 150) && other_sees("locked", 150, F_UNLCK, 0, 0));
    CHECK(!set_range(a, F_SETLK, F_UNLCK, 20, 10));
    CHECK(other_sees("locked", 19, F_WRLCK, 0, 20) && other_sees("locked", 20, F_UNLCK, 0, 0));
    CHECK(other_sees("locked", 30, F_WRLCK, 30, 120));
    CHECK(!set_range(a, F_SETLK, F_RDLCK, 40, 0) && other_sees("locked", 5000, F_RDLCK, 40, 0));

    struct flock back = { .l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = 0, .l_len = -3 };
    CHECK(!set_range(a, F_SETLK, F_UNLCK, 0, 0) && !fcntl(a, F_SETLK, &back));
    CHECK(other_sees("locked", 8, F_WRLCK, 7, 3));

    CHECK(EXITED(CHILD({
        CHECK(set_range(a, F_SETLK, F_WRLCK, 9, 1) == -1 && (errno == EAGAIN || errno == EACCES));
        CHECK(!set_range(a, F_SETLK, F_WRLCK, 10, 1));
        FAILS(set_range(a, F_SETLK, F_WRLCK, -1, 1), EINVAL);
        FAILS(set_range(a, F_SETLK, 7, 0, 1), EINVAL);
        FAILS(set_range(r, F_SETLK, F_WRLCK, 0, 1), EBADF);
        FAILS(set_range(a, F_GETLK, F_UNLCK, 0, 1), EINVAL);
        FAILS(fcntl(a, F_SETLK, 1L << 48), EFAULT);
    }), 0));

    // Closing any descriptor of the file drops them
    close(b);
    CHECK(other_sees("locked", 8, F_UNLCK, 0, 0));

    // Waiting for a lock, until its process ends, and until a signal arrives
    pipe(p);
    pid_t pid = fork();
    if (!pid) {
        set_range(a, F_SETLK, F_WRLCK, 0, 0);
        write(p[1], "x", 1);
        usleep(50000);
        _exit(0);
    }

    char c;
    long start = now_ms();
    CHECK(read(p[0], &c, 1) == 1 && !set_range(a, F_SETLKW, F_WRLCK, 0, 0) && now_ms() - start >= 40);
    waitpid(pid, NULL, 0);
    CHECK(EXITED(CHILD({
        set_handler(SIGALRM, handler, 0);
        ualarm(20000, 0);
        FAILS(set_range(a, F_SETLKW, F_WRLCK, 0, 0), EINTR);
    }), 0));

    // Two that wait for each other
    CHECK(!set_range(a, F_SETLK, F_UNLCK, 0, 0) && !set_range(a, F_SETLK, F_WRLCK, 0, 1));
    pid = fork();
    if (!pid) {
        CHECK(!set_range(a, F_SETLK, F_WRLCK, 1, 1));
        write(p[1], "x", 1);
        _exit(set_range(a, F_SETLKW, F_WRLCK, 0, 1) != 0);
    }

    int st;
    CHECK(read(p[0], &c, 1) == 1);
    usleep(50000);
    FAILS(set_range(a, F_SETLKW, F_WRLCK, 1, 1), EDEADLK);
    CHECK(!set_range(a, F_SETLK, F_UNLCK, 0, 0) && waitpid(pid, &st, 0) == pid && EXITED(st, 0));

    // Those of open files, which also exclude each other in one process
    b = open("locked", O_RDWR);
    CHECK(!set_range(a, F_OFD_SETLK, F_WRLCK, 0, 10));
    FAILS(set_range(b, F_OFD_SETLK, F_RDLCK, 5, 1), EAGAIN);
    FAILS(set_range(b, F_SETLK, F_RDLCK, 5, 1), EAGAIN);

    struct flock see = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    CHECK(!fcntl(b, F_OFD_GETLK, &see) && see.l_pid == -1 && see.l_len == 10);
    see.l_pid = 1;
    FAILS(fcntl(b, F_OFD_GETLK, &see), EINVAL);

    int copy = dup(a);
    close(a);
    FAILS(set_range(b, F_OFD_SETLK, F_RDLCK, 5, 1), EAGAIN);
    close(copy);
    CHECK(!set_range(b, F_OFD_SETLK, F_RDLCK, 5, 1));

    // Whole files. They have nothing to do with the others.
    a = open("locked", O_RDWR);
    CHECK(!flock(a, LOCK_SH) && !flock(b, LOCK_SH | LOCK_NB));
    FAILS(flock(b, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    CHECK(!flock(a, LOCK_UN) && !flock(r, LOCK_EX));
    FAILS(flock(b, LOCK_SH | LOCK_NB), EWOULDBLOCK);
    CHECK(EXITED(CHILD({ CHECK(!flock(r, LOCK_EX | LOCK_NB)); }), 0));
    FAILS(flock(b, LOCK_SH | LOCK_NB), EWOULDBLOCK);
    FAILS(flock(a, 0), EINVAL);
    FAILS(flock(99, LOCK_SH), EBADF);
    pid = fork();
    if (!pid) {
        close(r);
        _exit(flock(b, LOCK_EX) != 0);
    }
    usleep(20000);
    close(r);
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 0));

    close(p[0]);
    close(p[1]);
    close(a);
    close(b);
    unlink("locked");
}

static void test_pipes(void) {
    int p[2];
    char buf[70000];

    FAILS(pipe2(p, 1), EINVAL);
    CHECK(!pipe2(p, O_CLOEXEC | O_NONBLOCK) && fcntl(p[0], F_GETFD) == FD_CLOEXEC);
    FAILS(read(p[0], buf, 1), EAGAIN);
    FAILS(lseek(p[0], 0, SEEK_CUR), ESPIPE);
    FAILS(pread(p[0], buf, 1, 0), ESPIPE);
    memset(buf, 1, sizeof(buf));
    CHECK(write(p[1], buf, sizeof(buf)) == 65536);
    FAILS(write(p[1], buf, 1), EAGAIN);
    int n;
    CHECK(!ioctl(p[0], FIONREAD, &n) && n == 65536);

    struct pollfd fds[2] = { { p[0], POLLIN, 0 }, { p[1], POLLOUT, 0 } };
    CHECK(poll(fds, 2, 0) == 1 && fds[0].revents == POLLIN && fds[1].revents == 0);
    CHECK(read(p[0], buf, sizeof(buf)) == 65536);
    CHECK(poll(fds, 2, 0) == 1 && fds[0].revents == 0 && fds[1].revents == POLLOUT);
    close(p[1]);
    CHECK(poll(fds, 1, -1) == 1 && fds[0].revents == POLLHUP);
    CHECK(read(p[0], buf, 1) == 0);
    close(p[0]);

    // Broken pipe: a signal, or just an error if that is ignored
    CHECK(KILLED(CHILD({ int q[2]; pipe(q); close(q[0]); write(q[1], "x", 1); }), SIGPIPE));
    signal(SIGPIPE, SIG_IGN);
    pipe(p);
    close(p[0]);
    FAILS(write(p[1], "x", 1), EPIPE);
    close(p[1]);
    signal(SIGPIPE, SIG_DFL);

    // A large transfer between processes
    pipe(p);
    pid_t pid = fork();
    if (!pid) {
        close(p[0]);
        for (int i = 0; i < 50; i++) {
            memset(buf, i, sizeof(buf));
            if (write(p[1], buf, sizeof(buf)) != sizeof(buf)) _exit(1);
        }
        _exit(0);
    }
    close(p[1]);
    long total = 0, r;
    int ok = 1;
    while ((r = read(p[0], buf, 5000)) > 0) {
        for (long i = 0; i < r; i++) ok &= buf[i] == (char)((total + i) / (long)sizeof(buf));
        total += r;
    }
    CHECK(total == 50L * (long)sizeof(buf) && ok);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 0));
    close(p[0]);

    // FIFO: opening waits for the other side
    CHECK(!mkfifo("fifo", 0600));
    FAILS(open("fifo", O_WRONLY | O_NONBLOCK), ENXIO);
    long start = now_ms();
    pid = fork();
    if (!pid) {
        sleep_ms(30);
        int w = open("fifo", O_WRONLY);
        _exit(write(w, "fifo", 4) != 4);
    }
    int f = open("fifo", O_RDONLY);
    CHECK(now_ms() - start >= 20);
    CHECK(read(f, buf, 10) == 4 && !memcmp(buf, "fifo", 4) && read(f, buf, 10) == 0);
    close(f);
    waitpid(pid, NULL, 0);
    unlink("fifo");
}

static void test_poll(void) {
    int p[2];
    pipe(p);
    struct pollfd fd = { p[0], POLLIN, 0 }, bad = { 99, POLLIN, 0 }, none = { -1, POLLIN, 1 };

    long start = now_ms();
    CHECK(poll(&fd, 1, 50) == 0);
    CHECK(now_ms() - start >= 49);
    CHECK(poll(&bad, 1, 0) == 1 && bad.revents == POLLNVAL);
    CHECK(poll(&none, 1, 0) == 0 && none.revents == 0);

    pid_t pid = fork();
    if (!pid) { sleep_ms(30); write(p[1], "x", 1); _exit(0); }
    CHECK(poll(&fd, 1, 5000) == 1 && fd.revents == POLLIN);
    waitpid(pid, NULL, 0);

    fd_set r, w;
    FD_ZERO(&r); FD_ZERO(&w); FD_SET(p[0], &r); FD_SET(p[1], &w);
    struct timeval tv = { 5, 0 };
    CHECK(select(p[1] + 1, &r, &w, NULL, &tv) == 2 && FD_ISSET(p[0], &r) && FD_ISSET(p[1], &w));
    char c;
    read(p[0], &c, 1);
    FD_ZERO(&r); FD_SET(p[0], &r);
    tv = (struct timeval) { 0, 20000 };
    CHECK(select(p[0] + 1, &r, NULL, NULL, &tv) == 0 && !FD_ISSET(p[0], &r));
    FD_SET(30, &r);
    FAILS(select(31, &r, NULL, NULL, &tv), EBADF);

    // ppoll lets a blocked signal in, and restores the mask afterwards
    sigset_t block, empty, cur;
    sigemptyset(&empty);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, NULL);
    set_handler(SIGUSR1, handler, SA_RESTART);
    got[SIGUSR1] = 0;
    raise(SIGUSR1);
    CHECK(got[SIGUSR1] == 0);
    struct timespec ts = { 5, 0 };
    FAILS(ppoll(&fd, 1, &ts, &empty), EINTR);
    CHECK(got[SIGUSR1] == 1);
    sigprocmask(SIG_SETMASK, NULL, &cur);
    CHECK(sigismember(&cur, SIGUSR1));
    raise(SIGUSR1);
    FD_ZERO(&r);
    FAILS(pselect(0, &r, NULL, NULL, &ts, &empty), EINTR);
    CHECK(got[SIGUSR1] == 2);
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    signal(SIGUSR1, SIG_DFL);
    close(p[0]);
    close(p[1]);
}

static void test_memory(void) {
    long page = sysconf(_SC_PAGESIZE);
    char* m = mmap(NULL, 10 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    CHECK(m != MAP_FAILED && !((long)m % page) && m[0] == 0 && m[10 * page - 1] == 0);
    m[0] = 1;
    m[5 * page] = 2;

    // Copy on write
    CHECK(EXITED(CHILD({ CHECK(m[0] == 1); m[0] = 9; m[5 * page] = 9; CHECK(m[0] == 9); }), 0));
    CHECK(m[0] == 1 && m[5 * page] == 2);

    CHECK(!mprotect(m, page, PROT_READ) && m[0] == 1);
    CHECK(KILLED(CHILD(*(volatile char*)m = 1), SIGSEGV));
    CHECK(!mprotect(m, page, PROT_NONE));
    CHECK(KILLED(CHILD((void)*(volatile char*)m), SIGSEGV));
    CHECK(!mprotect(m, page, PROT_READ | PROT_WRITE) && m[0] == 1);
    FAILS(mprotect(m + 1, page, PROT_READ), EINVAL);
    CHECK(!munmap(m + 2 * page, page));
    CHECK(KILLED(CHILD((void)*(volatile char*)(m + 2 * page)), SIGSEGV));
    FAILS(mprotect(m, 10 * page, PROT_READ | PROT_WRITE), ENOMEM);
    CHECK(mmap(m + 2 * page, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m + 2 * page);
    CHECK(mmap(m, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED && errno == EEXIST);

    CHECK(!madvise(m + 5 * page, page, MADV_DONTNEED) && m[5 * page] == 0);
    char* n = mremap(m + 6 * page, 2 * page, 100 * page, MREMAP_MAYMOVE);
    CHECK(n != MAP_FAILED && n[99 * page] == 0);
    CHECK(mremap(n, 100 * page, page, 0) == n);
    munmap(n, page);
    CHECK(!munmap(m, 10 * page));

    CHECK(mmap(NULL, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(NULL, page, PROT_READ, MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(NULL, page, PROT_READ, MAP_PRIVATE, 99, 0) == MAP_FAILED && errno == EBADF);

    // Shared memory between processes
    atomic_int* s = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(s != MAP_FAILED);
    CHECK(EXITED(CHILD(atomic_store(s, 42)), 0));
    CHECK(atomic_load(s) == 42);
    munmap(s, page);

    // Files
    int fd = open("map", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(!ftruncate(fd, page + 10));
    pwrite(fd, "file", 4, page);
    char* shared = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char* private = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, page);
    CHECK(shared != MAP_FAILED && private != MAP_FAILED);
    CHECK(!memcmp(private, "file", 4) && private[10] == 0);
    shared[0] = 'S';
    private[0] = 'P';
    char c;
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 'S' && pread(fd, &c, 1, page) == 1 && c == 'f');
    CHECK(shared[page] == 'f');
    CHECK(!msync(shared, page, MS_SYNC));
    pwrite(fd, "Q", 1, 1);
    CHECK(shared[1] == 'Q');
    CHECK(!ftruncate(fd, 0));
    CHECK(KILLED(CHILD((void)*(volatile char*)shared), SIGBUS));
    munmap(shared, 2 * page);
    munmap(private, page);
    close(fd);

    fd = open("map", O_RDONLY);
    CHECK(mmap(NULL, page, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
    CHECK(mmap(NULL, page, PROT_READ, MAP_PRIVATE, fd, 1) == MAP_FAILED && errno == EINVAL);
    close(fd);
    unlink("map");

    char* brk0 = (char*)syscall(SYS_brk, 0);
    char* brk1 = (char*)syscall(SYS_brk, brk0 + 5 * page);
    CHECK(brk1 == brk0 + 5 * page);
    brk0[4 * page] = 7;
    CHECK((char*)syscall(SYS_brk, 8) == brk1);
    CHECK((char*)syscall(SYS_brk, brk0) == brk0);

    // The kernel copies to pages that were not touched yet, and to shared ones
    m = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(getrandom(m, 3 * page, 0) > 0);
    CHECK(EXITED(CHILD(CHECK(getrandom(m, page, 0) == page)), 0));
    munmap(m, 3 * page);
}

static int deep(int n) {
    volatile char pad[4000];
    pad[0] = n;
    return n ? deep(n - 1) + pad[0] * 0 : 0;
}

static sigjmp_buf jump;
static siginfo_t fault_info;
static void* fault_stack;

static void on_fault(int sig, siginfo_t* info, void* ctx) {
    int here;
    (void)ctx;
    fault_info = *info;
    fault_stack = &here;
    siglongjmp(jump, sig);
}

static int fault(void (*fn)(void)) {
    int sig = sigsetjmp(jump, 1);
    if (!sig) fn();
    return sig;
}

static void do_null(void) { *(volatile int*)16 = 1; }
static void do_div(void) { __asm__ volatile("xor %%ecx, %%ecx; mov $1, %%eax; cdq; idiv %%ecx" ::: "eax", "ecx", "edx"); }
static void do_ud(void) { __asm__("ud2"); }
static void do_overflow(void) { deep(1000000); }
#ifdef __i386__
static void do_gp(void) { __asm__ volatile("mov %0, %%fs" :: "r"(0xFFFB)); }
#else
static void do_gp(void) { *(volatile int*)0x8000000000000000UL = 1; }

// Addresses that are not canonical must never reach the processor in the kernel
#define BAD_ADDRESS 0x4000000000000000UL

static void bad_return(int sig, siginfo_t* info, void* ctx) {
    (void)sig; (void)info;
    greg_t* regs = ((ucontext_t*)ctx)->uc_mcontext.gregs;
    regs[REG_RIP] = regs[REG_RCX] = BAD_ADDRESS;
    regs[REG_R11] = regs[REG_EFL];
}
#endif

static int stop_reading;
static volatile int shared_a, shared_b;

static void* light_reader(void* arg) {
    long bad = 0;

    while (!__atomic_load_n(&stop_reading, __ATOMIC_RELAXED)) {
        // Ordered only for the compiler: on x86, that is enough to read
        int b = __atomic_load_n(&shared_b, __ATOMIC_ACQUIRE);
        int a = __atomic_load_n(&shared_a, __ATOMIC_ACQUIRE);

        bad += a < b;
    }

    return (void*)bad;
}

static void test_shared_memory(void) {
    char buf[64], path[64];
    int fd = syscall(SYS_memfd_create, "test", 1);
    struct stat st;

    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_size && (st.st_mode & 07777) == 0777 && !st.st_nlink);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    int length = readlink(path, buf, sizeof(buf) - 1);
    CHECK(length > 0 && !strncmp(buf, "/memfd:test (deleted)", length));
    CHECK(fcntl(fd, 1034) == 1);
    FAILS(fcntl(fd, 1033, 2), EPERM);
    CHECK(!ftruncate(fd, 8192));
    char* a = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED);
    strcpy(a + 4096, "hello");
    pid_t pid = fork();
    if (!pid) { a[4096] = 'j'; _exit(0); }
    waitpid(pid, NULL, 0);
    CHECK(pread(fd, buf, 6, 4096) == 6 && !strcmp(buf, "jello"));

    // Again through its name, for reading only
    int ro = open(path, O_RDONLY);
    CHECK(ro >= 0 && pread(ro, buf, 6, 4096) == 6 && !strcmp(buf, "jello"));
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    close(ro);
    munmap(a, 8192);
    close(fd);

    // Room, and holes that the mappings notice
    fd = syscall(SYS_memfd_create, "room", 2);
    CHECK(!fallocate(fd, 0, 100, 8000) && !fstat(fd, &st) && st.st_size == 8100);
    CHECK(!fallocate(fd, 1, 0, 20000) && !fstat(fd, &st) && st.st_size == 8100);
    a = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memset(a, 'x', 8100);
    CHECK(!fallocate(fd, 3, 10, 5000) && a[9] == 'x' && !a[10] && !a[5009] && a[5010] == 'x');
    munmap(a, 8192);
    FAILS(fallocate(fd, 2, 0, 10), EOPNOTSUPP);
    FAILS(fallocate(fd, 0, 0, 0), EINVAL);
    FAILS(fallocate(fd, 0, -1, 5), EINVAL);
    FAILS(fallocate(999, 0, 0, 5), EBADF);
    CHECK(!fcntl(fd, 1033, 4));
    FAILS(fallocate(fd, 0, 0, 9000), EPERM);
    close(fd);

    fd = syscall(SYS_memfd_create, "sealed", 2);
    CHECK(fd >= 0 && !fcntl(fd, 1034) && write(fd, "0123456789", 10) == 10);
    CHECK(!fcntl(fd, 1033, 2 | 4));
    FAILS(ftruncate(fd, 5), EPERM);
    FAILS(ftruncate(fd, 50), EPERM);
    CHECK(!ftruncate(fd, 10) && pwrite(fd, "x", 1, 0) == 1);
    FAILS(pwrite(fd, "x", 1, 10), EPERM);
    a = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED);
    FAILS(fcntl(fd, 1033, 8), EBUSY);
    munmap(a, 4096);
    CHECK(!fcntl(fd, 1033, 8) && fcntl(fd, 1034) == 14);
    FAILS(pwrite(fd, "x", 1, 0), EPERM);
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(a != MAP_FAILED && (a[0] = 'y') && pread(fd, buf, 1, 0) == 1 && buf[0] == 'x');
    munmap(a, 4096);
    CHECK(!fcntl(fd, 1033, 1));
    FAILS(fcntl(fd, 1033, 2), EPERM);
    close(fd);
    FAILS(syscall(SYS_memfd_create, "x", 0x40000000 | 0x80), EINVAL);
    FAILS(syscall(SYS_memfd_create, NULL, 0), EFAULT);
    fd = open("/dev/null", O_RDWR);
    FAILS(fcntl(fd, 1034), EINVAL);
    close(fd);

    // Advice, and memory that stays
    int fds[2];
    CHECK(!pipe(fds));
    CHECK(syscall(SYS_fadvise64, fds[0], 0L, 0L, 3) == -1 && errno == ESPIPE);
    FAILS(syscall(SYS_readahead, fds[0], 0L, 10L), EINVAL);
    FAILS(syscall(SYS_readahead, -1, 0L, 10L), EBADF);
    close(fds[0]), close(fds[1]);
    fd = open("advice", O_RDWR | O_CREAT, 0600);
    CHECK(!posix_fadvise(fd, 0, 0, 3));
    CHECK(posix_fadvise(fd, 0, 0, 9) == EINVAL);
    CHECK(!syscall(SYS_readahead, fd, 0L, 10L));
    close(fd), unlink("advice");
    a = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(!mlock(a + 5, 10) && !munlock(a, 8192));
    munmap(a + 4096, 4096);
    FAILS(mlock(a, 8192), ENOMEM);
    munmap(a, 4096);

    // membarrier
    int all = syscall(SYS_membarrier, 0, 0, 0);
    CHECK(all > 0 && (all & 0x18) == 0x18);
    FAILS(syscall(SYS_membarrier, 8, 0, 0), EPERM);
    FAILS(syscall(SYS_membarrier, 0, 77, 0), EINVAL);
    FAILS(syscall(SYS_membarrier, 0x4000, 0, 0), EINVAL);
    CHECK(!syscall(SYS_membarrier, 16, 0, 0) && !syscall(SYS_membarrier, 8, 0, 0));
    shared_b = shared_a = stop_reading = 0;
    pthread_t threads[3];
    for (int i = 0; i < 3; i++) pthread_create(&threads[i], NULL, light_reader, NULL);
    for (int i = 1; i < 3000; i++) {
        shared_a = i;
        syscall(SYS_membarrier, 8, 0, 0);
        shared_b = i;
    }
    __atomic_store_n(&stop_reading, 1, __ATOMIC_RELAXED);
    long bad = 0;
    for (int i = 0; i < 3; i++) { void* result; pthread_join(threads[i], &result); bad += (long)result; }
    CHECK(!bad);
}

static void test_bad_addresses(void) {
#ifndef __i386__
    FAILS(syscall(SYS_arch_prctl, 0x1002, BAD_ADDRESS), EPERM);
    FAILS(syscall(SYS_arch_prctl, 0x1001, BAD_ADDRESS), EPERM);
    FAILS(syscall(SYS_clone, CLONE_SETTLS | SIGCHLD, 0, 0, 0, BAD_ADDRESS), EPERM);
    CHECK(KILLED(CHILD({
        struct sigaction sa = { .sa_sigaction = bad_return, .sa_flags = SA_SIGINFO };
        sigaction(SIGUSR1, &sa, NULL);
        raise(SIGUSR1);
    }), SIGSEGV));
    CHECK(KILLED(CHILD({ signal(SIGUSR1, (void (*)(int))BAD_ADDRESS); raise(SIGUSR1); }), SIGSEGV));
    int st = CHILD(__asm__ volatile("mov %0, %%rsp; mov $39, %%eax; syscall; push %%rax" :: "r"(BAD_ADDRESS) : "rax", "rcx", "r11", "memory"));
    CHECK(KILLED(st, SIGBUS) || KILLED(st, SIGSEGV)); // the second in QEMU without KVM
#endif
}

static void test_faults(void) {
    char* alt = malloc(65536);
    stack_t ss = { .ss_sp = alt, .ss_size = 65536 }, old;
    CHECK(!sigaltstack(&ss, NULL) && !sigaltstack(NULL, &old) && old.ss_sp == alt && old.ss_flags == 0);

    struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    int sigs[] = { SIGSEGV, SIGFPE, SIGILL, SIGBUS };
    for (int i = 0; i < 4; i++) sigaction(sigs[i], &sa, NULL);

    CHECK(fault(do_null) == SIGSEGV && fault_info.si_code == SEGV_MAPERR && fault_info.si_addr == (void*)16);
    CHECK((char*)fault_stack >= alt && (char*)fault_stack < alt + 65536);
    CHECK(fault(do_div) == SIGFPE && fault_info.si_code == FPE_INTDIV);
    CHECK(fault(do_ud) == SIGILL && fault_info.si_code == ILL_ILLOPN && fault_info.si_addr);
    CHECK(fault(do_gp) == SIGSEGV && fault_info.si_code == SI_KERNEL);
    CHECK(fault(do_overflow) == SIGSEGV);
    for (int i = 0; i < 4; i++) signal(sigs[i], SIG_DFL);

    ss.ss_flags = SS_DISABLE;
    CHECK(!sigaltstack(&ss, NULL));
    free(alt);
    CHECK(deep(1000) == 0); // 4 MB, below the limit
    test_bad_addresses();
}

static volatile int order[8], order_count;
static void ordered(int sig) { order[order_count++] = sig; }
static volatile int queued_value[4], queued_count;
static void on_queue(int sig, siginfo_t* info, void* ctx) {
    (void)sig; (void)ctx;
    CHECK(info->si_code == SI_QUEUE && info->si_pid == getpid());
    queued_value[queued_count++] = info->si_value.sival_int;
}
static void change_context(int sig, siginfo_t* info, void* ctx) {
    ucontext_t* uc = ctx;
    (void)sig; (void)info;
    sigaddset(&uc->uc_sigmask, SIGUSR2);
#ifdef __i386__
    uc->uc_mcontext.gregs[REG_EBX] ^= 0xFF;
#else
    uc->uc_mcontext.gregs[REG_RBX] ^= 0xFF;
#endif
    // Must not leak out of the handler
    __asm__ volatile("pxor %%xmm5, %%xmm5" ::: "xmm5");
}

static void test_signals(void) {
    sigset_t set, old, cur;
    struct sigaction sa;

    FAILS(sigaction(SIGKILL, &(struct sigaction) { .sa_handler = SIG_IGN }, NULL), EINVAL);
    CHECK(!sigaction(SIGKILL, NULL, &sa));
    FAILS(syscall(SYS_rt_sigaction, 65, NULL, NULL, 8), EINVAL);
    FAILS(syscall(SYS_rt_sigaction, SIGUSR1, NULL, NULL, 4), EINVAL);
    FAILS(kill(getpid(), 65), EINVAL);
    CHECK(!kill(getpid(), 0));
    FAILS(kill(0x7FFFFFF, 0), ESRCH);

    got[SIGUSR1] = 0;
    set_handler(SIGUSR1, handler, 0);
    raise(SIGUSR1);
    CHECK(got[SIGUSR1] == 1);

    // Standard signals are merged, real-time ones queue, low numbers go first
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1); sigaddset(&set, SIGUSR2); sigaddset(&set, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &set, &old);
    set_handler(SIGUSR1, ordered, 0);
    set_handler(SIGUSR2, ordered, 0);
    struct sigaction q = { .sa_sigaction = on_queue, .sa_flags = SA_SIGINFO };
    sigaction(SIGRTMIN, &q, NULL);
    kill(getpid(), SIGUSR2); kill(getpid(), SIGUSR1); kill(getpid(), SIGUSR1);
    for (int i = 0; i < 3; i++) CHECK(!sigqueue(getpid(), SIGRTMIN, (union sigval) { .sival_int = i + 10 }));
    CHECK(!sigpending(&cur) && sigismember(&cur, SIGUSR1) && sigismember(&cur, SIGRTMIN) && !sigismember(&cur, SIGHUP));
    order_count = 0;
    sigprocmask(SIG_SETMASK, &old, NULL);
    CHECK(order_count == 2 && queued_count == 3);
    CHECK(queued_value[0] == 10 && queued_value[1] == 11 && queued_value[2] == 12);

    // The handler can change registers and the mask. The FPU state is kept.
    sa = (struct sigaction) { .sa_sigaction = change_context, .sa_flags = SA_SIGINFO };
    sigaction(SIGUSR1, &sa, NULL);
    long pid = getpid();
#ifndef __i386__
    long rbx = 0x1200, nr = SYS_kill, out = 0;
    double d = 1.5;
    __asm__ volatile("movq %3, %%xmm5\n\tsyscall\n\tmovq %%xmm5, %2"
                     : "+a"(nr), "+b"(rbx), "=r"(out)
                     : "r"(d == 1.5 ? 0x3FF8000000000000L : 0), "D"(pid), "S"((long)SIGUSR1)
                     : "rcx", "r11", "memory", "xmm5");
    CHECK(nr == 0 && rbx == 0x12FF && out == 0x3FF8000000000000L);
#else
    raise(SIGUSR1);
#endif
    sigprocmask(SIG_SETMASK, &old, &cur);
    CHECK(sigismember(&cur, SIGUSR2));

    // SA_RESTART and EINTR
    int p[2];
    char c;
    pipe(p);
    for (int restart = 0; restart < 2; restart++) {
        set_handler(SIGALRM, handler, restart ? SA_RESTART : 0);
        got[SIGALRM] = 0;
        pid_t child = fork();
        if (!child) { sleep_ms(80); write(p[1], "r", 1); _exit(0); }
        struct itimerval it = { { 0, 0 }, { 0, 20000 } };
        setitimer(ITIMER_REAL, &it, NULL);
        errno = 0;
        long r = read(p[0], &c, 1);
        CHECK(got[SIGALRM] == 1);
        CHECK(restart ? r == 1 : r == -1 && errno == EINTR);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) { }
        if (!restart) read(p[0], &c, 1);
    }
    close(p[0]); close(p[1]);

    // sigsuspend, sigtimedwait
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    set_handler(SIGUSR1, handler, 0);
    got[SIGUSR1] = 0;
    raise(SIGUSR1);
    FAILS(sigsuspend(&old), EINTR);
    CHECK(got[SIGUSR1] == 1);
    siginfo_t info;
    struct timespec ts = { 0, 30000000 };
    long start = now_ms();
    FAILS(sigtimedwait(&set, &info, &ts), EAGAIN);
    CHECK(now_ms() - start >= 29);
    raise(SIGUSR1);
    CHECK(sigtimedwait(&set, &info, &ts) == SIGUSR1 && info.si_signo == SIGUSR1 && info.si_pid == getpid() && got[SIGUSR1] == 1);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    pid = fork();
    if (!pid) { sleep_ms(30); _exit(7); }
    CHECK(sigwaitinfo(&set, &info) == SIGCHLD && info.si_pid == pid && info.si_status == 7 && info.si_code == CLD_EXITED);
    waitpid(pid, NULL, 0);
    sigprocmask(SIG_SETMASK, &old, NULL);

    // Default actions
    CHECK(KILLED(CHILD(raise(SIGTERM)), SIGTERM));
    CHECK(KILLED(CHILD(kill(getpid(), SIGKILL)), SIGKILL));
    CHECK(KILLED(CHILD(abort()), SIGABRT));
    CHECK(EXITED(CHILD(raise(SIGCHLD); raise(SIGURG)), 0));
    CHECK(EXITED(CHILD({ signal(SIGTERM, SIG_IGN); raise(SIGTERM); _exit(4); }), 4));

    // SA_RESETHAND, SA_NODEFER
    set_handler(SIGUSR2, handler, SA_RESETHAND);
    raise(SIGUSR2);
    sigaction(SIGUSR2, NULL, &sa);
    CHECK(sa.sa_handler == SIG_DFL);

    // Interrupted sleep reports the rest
    set_handler(SIGALRM, handler, SA_RESTART);
    setitimer(ITIMER_REAL, &(struct itimerval) { { 0, 0 }, { 0, 20000 } }, NULL);
    struct timespec rem = { 0, 0 };
    ts = (struct timespec) { 1, 0 };
    FAILS(nanosleep(&ts, &rem), EINTR);
    CHECK(rem.tv_sec == 0 && rem.tv_nsec > 500000000);
    signal(SIGALRM, SIG_DFL);
    signal(SIGUSR1, SIG_DFL);
}

// The grandchild asks to be told when its parent ends, and writes down that it was
static void test_parent_death(void) {
    int ready[2], told[2], st, got = 0;
    sigset_t set;

    CHECK(!pipe(ready) && !pipe(told));
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    FAILS(prctl(PR_SET_PDEATHSIG, 65), EINVAL);

    pid_t child = fork();
    if (!child) {
        prctl(PR_SET_PDEATHSIG, SIGUSR1);

        if (!fork()) {
            int sig = -1;

            // It is not inherited
            prctl(PR_GET_PDEATHSIG, &sig);
            sigprocmask(SIG_BLOCK, &set, NULL);
            prctl(PR_SET_PDEATHSIG, SIGUSR2);
            write(ready[1], "x", 1);

            struct timespec limit = { 5, 0 };
            if (!sig) sig = sigtimedwait(&set, NULL, &limit);
            write(told[1], &sig, sizeof(sig));
            _exit(0);
        }

        char c;
        read(ready[0], &c, 1);
        _exit(0);
    }

    CHECK(waitpid(child, &st, 0) == child && EXITED(st, 0));
    CHECK(read(told[0], &got, sizeof(got)) == sizeof(got) && got == SIGUSR2);
    for (int i = 0; i < 2; i++) { close(ready[i]); close(told[i]); }
}

static void test_processes(void) {
    int st;
    siginfo_t info;

    test_parent_death();

    CHECK(EXITED(CHILD(_exit(300)), 300 & 255));
    FAILS(waitpid(-1, &st, 0), ECHILD);
    FAILS(waitpid(1 << 20, &st, 0), ECHILD);
    FAILS(waitpid(-1, &st, 0x100), EINVAL);

    pid_t me = getpid();
    CHECK(EXITED(CHILD({ CHECK(getppid() == me && getpid() != me && gettid() == getpid()); }), 0));

    pid_t pid = fork();
    if (!pid) { sleep_ms(400); _exit(3); }
    CHECK(waitpid(pid, &st, WNOHANG) == 0);
    memset(&info, 0xFF, sizeof(info));
    CHECK(!waitid(P_PID, pid, &info, WEXITED | WNOHANG) && info.si_pid == 0);
    CHECK(!waitid(P_PID, pid, &info, WEXITED | WNOWAIT) && info.si_pid == pid && info.si_status == 3 && info.si_code == CLD_EXITED && info.si_signo == SIGCHLD);
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 3));

    // Stop and continue
    pid = fork();
    if (!pid) { for (;;) pause(); }
    CHECK(!kill(pid, SIGSTOP) && waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK(waitpid(pid, &st, WUNTRACED | WNOHANG) == 0);
    kill(pid, SIGTERM);
    sleep_ms(20);
    CHECK(waitpid(pid, &st, WNOHANG) == 0); // stopped processes do not react
    CHECK(!kill(pid, SIGCONT));
    CHECK(waitpid(pid, &st, 0) == pid && KILLED(st, SIGTERM));
    pid = fork();
    if (!pid) { for (;;) pause(); }
    kill(pid, SIGSTOP);
    waitpid(pid, &st, WUNTRACED);
    kill(pid, SIGCONT);
    CHECK(waitpid(pid, &st, WCONTINUED) == pid && WIFCONTINUED(st));
    kill(pid, SIGSTOP);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &st, 0) == pid && KILLED(st, SIGKILL));

    // A signal to a program that never enters the kernel
    pid = fork();
    if (!pid) { for (;;) { } }
    sleep_ms(20);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &st, 0) == pid && KILLED(st, SIGKILL));

    // Children of a dead parent, and ignored ones
    CHECK(EXITED(CHILD({
        signal(SIGCHLD, SIG_IGN);
        pid_t c = fork();
        if (!c) _exit(1);
        FAILS(waitpid(c, NULL, 0), ECHILD);
    }), 0));
    int p[2];
    pipe(p);
    CHECK(EXITED(CHILD({
        if (!fork()) {
            pid_t old = getppid();
            write(p[1], "x", 1);
            while (getppid() == old) sleep_ms(1);
            write(p[1], "y", 1);
            _exit(0);
        }
        char c;
        CHECK(read(p[0], &c, 1) == 1 && c == 'x');
    }), 0));
    char c = 0;
    CHECK(read(p[0], &c, 1) == 1);
    CHECK(c == 'y');
    close(p[0]); close(p[1]);

    // Groups and sessions
    CHECK(EXITED(CHILD({
        pid_t s = setsid();
        CHECK(s == getpid() && getsid(0) == s && getpgrp() == s);
        FAILS(setsid(), EPERM);
        FAILS(setpgid(0, 0), EPERM);
        pid_t a = fork();
        if (!a) { for (;;) pause(); }
        pid_t b = fork();
        if (!b) { for (;;) pause(); }
        CHECK(!setpgid(a, a) && !setpgid(b, a) && getpgid(b) == a);
        FAILS(setpgid(b, 0x7FFFFF), EPERM);
        FAILS(setpgid(1, 1), ESRCH);
        CHECK(!kill(-a, SIGTERM));
        CHECK(waitpid(-a, &st, 0) > 0 && waitpid(-a, &st, 0) > 0);
        FAILS(waitpid(-a, &st, 0), ECHILD);
        FAILS(kill(-a, 0), ESRCH);
    }), 0));

    // vfork shares memory and waits
    static volatile int shared;
    pid = vfork();
    if (!pid) { shared = 5; _exit(0); }
    CHECK(shared == 5 && waitpid(pid, &st, 0) == pid);

    struct clone_args ca = { .exit_signal = SIGCHLD };
    pid = syscall(SYS_clone3, &ca, sizeof(ca));
    if (!pid) _exit(8);
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 8));
    FAILS(syscall(SYS_clone3, &ca, 8), EINVAL);
    FAILS(syscall(SYS_clone, CLONE_THREAD, 0, 0, 0, 0), EINVAL);
    FAILS(syscall(SYS_clone, CLONE_SIGHAND, 0, 0, 0, 0), EINVAL);

    // A child without SIGCHLD needs __WALL or __WCLONE
    pid = syscall(SYS_clone, 0, 0, 0, 0, 0);
    if (!pid) syscall(SYS_exit_group, 0);
    FAILS(waitpid(pid, &st, 0), ECHILD);
    CHECK(waitpid(pid, &st, __WALL) == pid);

    struct rusage ru;
    pid = fork();
    if (!pid) { while (clock() < CLOCKS_PER_SEC / 20) { } _exit(0); }
    CHECK(wait4(pid, &st, 0, &ru) == pid && ru.ru_utime.tv_sec * 1000000 + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec > 25000);
    CHECK(!getrusage(RUSAGE_CHILDREN, &ru) && ru.ru_utime.tv_usec + ru.ru_stime.tv_usec > 25000);

    int base = getpriority(PRIO_PROCESS, 0);
    CHECK(!errno || base >= -20);
    CHECK(EXITED(CHILD({ CHECK(!setpriority(PRIO_PROCESS, 0, base + 5) && getpriority(PRIO_PROCESS, 0) == base + 5 && nice(3) == base + 8); }), 0));
    cpu_set_t cs;
    CHECK(!sched_getaffinity(0, sizeof(cs), &cs) && CPU_COUNT(&cs) >= 1);
    CHECK(EXITED(CHILD({
        cpu_set_t one;
        for (int i = 0; i < CPU_SETSIZE; i++) {
            if (!CPU_ISSET(i, &cs)) continue;
            CPU_ZERO(&one);
            CPU_SET(i, &one);
            CHECK(!sched_setaffinity(0, sizeof(one), &one) && sched_getcpu() == i);
        }
        CPU_ZERO(&one);
        FAILS(sched_setaffinity(0, sizeof(one), &one), EINVAL);
    }), 0));
    CHECK(sched_getscheduler(0) == SCHED_OTHER && !sched_yield());
}

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int counter, turn;
static __thread int tls = 5;

static void* add_thread(void* arg) {
    tls = (long)arg;
    for (int i = 0; i < 20000; i++) {
        pthread_mutex_lock(&mutex);
        counter++;
        pthread_mutex_unlock(&mutex);
    }
    return (void*)(long)tls;
}

static void* ping_thread(void* arg) {
    int me = (long)arg;
    for (int i = 0; i < 500; i++) {
        pthread_mutex_lock(&mutex);
        while (turn % 4 != me) pthread_cond_wait(&cond, &mutex);
        turn++;
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&mutex);
    }
    return NULL;
}

static void* sleep_thread(void* arg) { for (;;) pause(); return arg; }
static void* spin_thread(void* arg) { for (;;) { } return arg; }
static void* exec_thread(void* arg) {
    execl(self, self, "--exec-pid", (char*)arg, NULL);
    return NULL;
}
static int inherit_count;

static void* inherit_thread(void* lock) {
    for (int i = 0; i < 1000; i++) {
        pthread_mutex_lock(lock);
        inherit_count++;
        if (i % 64 == 0) sched_yield();
        pthread_mutex_unlock(lock);
    }
    return NULL;
}

static void* robust_thread(void* m) { pthread_mutex_lock(m); return NULL; }

static void test_threads(void) {
    pthread_t t[8];
    void* result;

    for (long i = 0; i < 8; i++) CHECK(!pthread_create(&t[i], NULL, add_thread, (void*)i));
    for (long i = 0; i < 8; i++) CHECK(!pthread_join(t[i], &result) && (long)result == i);
    CHECK(counter == 160000 && tls == 5);
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, ping_thread, (void*)i);
    for (long i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(turn == 2000);

    // Threads end with the process, whatever they do
    CHECK(EXITED(CHILD({ pthread_create(&t[0], NULL, sleep_thread, NULL); pthread_create(&t[1], NULL, spin_thread, NULL); sleep_ms(10); exit(6); }), 6));
    CHECK(KILLED(CHILD({ pthread_create(&t[0], NULL, spin_thread, NULL); pthread_create(&t[1], NULL, sleep_thread, NULL); sleep_ms(10); raise(SIGTERM); }), SIGTERM));

    // The leader exits first: the process lives on with its last thread
    CHECK(EXITED(CHILD({ pthread_create(&t[0], NULL, add_thread, NULL); pthread_exit(NULL); }), 0));

    // exec from another thread keeps the process id
    CHECK(EXITED(CHILD({
        char pid[16];
        snprintf(pid, sizeof(pid), "%d", getpid());
        pthread_create(&t[1], NULL, spin_thread, NULL);
        pthread_create(&t[2], NULL, sleep_thread, NULL);
        pthread_create(&t[0], NULL, exec_thread, pid);
        sleep_thread(NULL);
    }), 17));

    CHECK(!pthread_create(&t[0], NULL, sleep_thread, NULL) && !pthread_cancel(t[0]) && !pthread_join(t[0], &result) && result == PTHREAD_CANCELED);

    // A mutex whose owner died
    pthread_mutexattr_t attr;
    pthread_mutex_t robust;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&robust, &attr);
    pthread_create(&t[0], NULL, robust_thread, &robust);
    pthread_join(t[0], NULL);
    CHECK(pthread_mutex_lock(&robust) == EOWNERDEAD && !pthread_mutex_consistent(&robust) && !pthread_mutex_unlock(&robust));

    // With priority inheritance, the kernel hands the lock over
    pthread_mutex_t inherit;
    pthread_mutexattr_init(&attr);
    CHECK(!pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) && !pthread_mutex_init(&inherit, &attr));
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, inherit_thread, &inherit);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(inherit_count == 4000);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&inherit, &attr);
    pthread_create(&t[0], NULL, robust_thread, &inherit);
    pthread_join(t[0], NULL);
    CHECK(pthread_mutex_lock(&inherit) == EOWNERDEAD && !pthread_mutex_consistent(&inherit) && !pthread_mutex_unlock(&inherit));
    uint32_t lock = 0;
    struct timespec soon = { 1, 0 };
    CHECK(!syscall(SYS_futex, &lock, FUTEX_LOCK_PI, 0, NULL, NULL, 0) && lock == (uint32_t)syscall(SYS_gettid));
    FAILS(syscall(SYS_futex, &lock, FUTEX_LOCK_PI, 0, NULL, NULL, 0), EDEADLK);
    CHECK(!syscall(SYS_futex, &lock, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0) && !lock);
    FAILS(syscall(SYS_futex, &lock, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0), EPERM);
    lock = 1;       // init has it
    FAILS(syscall(SYS_futex, &lock, FUTEX_TRYLOCK_PI, 0, NULL, NULL, 0), EAGAIN);
    if (!geteuid() || getpid() == 1) FAILS(syscall(SYS_futex, &lock, FUTEX_LOCK_PI, 0, &soon, NULL, 0), ETIMEDOUT);

    // Raw futexes
    uint32_t word = 1;
    struct timespec ts = { 0, 30000000 };
    FAILS(syscall(SYS_futex, &word, FUTEX_WAIT, 0, NULL, NULL, 0), EAGAIN);
    long start = now_ms();
    FAILS(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &ts, NULL, 0), ETIMEDOUT);
    CHECK(now_ms() - start >= 29);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAKE, 1, NULL, NULL, 0) == 0);
    FAILS(syscall(SYS_futex, (char*)&word + 1, FUTEX_WAKE, 1, NULL, NULL, 0), EINVAL);
    FAILS(syscall(SYS_futex, 8, FUTEX_WAIT, 1, NULL, NULL, 0), EFAULT);
    pthread_mutex_lock(&mutex);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 30000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    start = now_ms();
    CHECK(pthread_cond_timedwait(&cond, &mutex, &ts) == ETIMEDOUT && now_ms() - start >= 25);
    pthread_mutex_unlock(&mutex);

    // Between processes
    uint32_t* f = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t pid = fork();
    if (!pid) { sleep_ms(30); __atomic_store_n(f, 1, __ATOMIC_SEQ_CST); syscall(SYS_futex, f, FUTEX_WAKE, 1, NULL, NULL, 0); _exit(0); }
    while (!__atomic_load_n(f, __ATOMIC_SEQ_CST)) {
        ts = (struct timespec) { 5, 0 };
        CHECK(!syscall(SYS_futex, f, FUTEX_WAIT, 0, &ts, NULL, 0) || errno == EAGAIN);
        if (errno == ETIMEDOUT) break;
    }
    CHECK(*f == 1);
    waitpid(pid, NULL, 0);
    munmap(f, 4096);
}

static void write_file(const char* path, const char* text, mode_t mode) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0700);
    write(fd, text, strlen(text));
    close(fd);
    chmod(path, mode);
}

// The upper halves of the AVX registers, which signals, other threads and fork() must keep
static volatile int avx_signals;

#ifdef __i386__
#define LAST       "mm5"
#define FXSAVE     112      // after the state of FSAVE
#else
#define LAST       "mm12"
#define FXSAVE     0
#endif

__attribute__((target("avx"), noinline)) static void avx_fill(const unsigned char* value) {
    asm volatile("vbroadcastf128 (%0), %%ymm3\n vbroadcastf128 (%0), %%y" LAST :: "r"(value) : "xmm3", "x" LAST);
}

__attribute__((target("avx"))) static void avx_handler(int sig, siginfo_t* info, void* context) {
    static const unsigned char other[16] = { 0xEE };
    ucontext_t* uc = context;
    unsigned char* area = (unsigned char*)uc->uc_mcontext.fpregs + FXSAVE;
    unsigned char now[32];

    asm volatile("vmovups %%ymm3, %0" : "=m"(now));
    // It starts with clean registers, and finds the others in the frame
    avx_signals += !now[0] && !now[16] && (uc->uc_flags & 1) && *(unsigned*)(area + 464) == 0x46505853;

    if (sig == SIGUSR2)
        area[576 + 3 * 16] ^= 0xFF;

    avx_fill(other);
}

__attribute__((target("avx"))) static void* avx_thread(void* arg) {
    unsigned char value[16], low[32], high[32];
    long bad = 0;

    memset(value, (long)arg, sizeof(value));

    for (int i = 0; i < 2000; i++) {
        avx_fill(value);

        if (i % 100 == 0) syscall(SYS_tgkill, getpid(), gettid(), SIGUSR1);
        else syscall(SYS_sched_yield);

        asm volatile("vmovups %%ymm3, %0\n vmovups %%y" LAST ", %1" : "=m"(low), "=m"(high));
        bad += memcmp(low, value, 16) || memcmp(low + 16, value, 16) || memcmp(high + 16, value, 16);
    }

    return (void*)bad;
}

__attribute__((target("avx"))) static void test_avx(void) {
    struct sigaction action = { .sa_sigaction = avx_handler, .sa_flags = SA_SIGINFO }, old[2];
    unsigned char value[16], now[32];
    pthread_t threads[8];

    if (!__builtin_cpu_supports("avx")) return;

    sigaction(SIGUSR1, &action, &old[0]);
    sigaction(SIGUSR2, &action, &old[1]);

    for (long i = 0; i < 8; i++) pthread_create(&threads[i], NULL, avx_thread, (void*)(i + 1));
    for (int i = 0; i < 8; i++) {
        void* bad;

        pthread_join(threads[i], &bad);
        CHECK(!bad);
    }
    CHECK(avx_signals >= 8);

    // What the handler changes in the frame counts
    memset(value, 0x11, sizeof(value));
    avx_fill(value);
    syscall(SYS_tgkill, getpid(), gettid(), SIGUSR2);
    asm volatile("vmovups %%ymm3, %0" : "=m"(now));
    CHECK(now[0] == 0x11 && now[16] == 0xEE && now[17] == 0x11);

    int st;
    avx_fill(value);
    long pid = syscall(SYS_fork);
    asm volatile("vmovups %%y" LAST ", %0" : "=m"(now));
    if (!pid) _exit(memcmp(now + 16, value, 16) ? 1 : 0);
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 0));

#ifndef __i386__ // which cannot be a debugger
    // A debugger can read and change them
    pid = fork();
    if (!pid) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        avx_fill(value);
        syscall(SYS_tgkill, getpid(), gettid(), SIGSTOP);
        asm volatile("vmovups %%ymm3, %0" : "=m"(now));
        _exit(now[16] == 0x77 && now[0] == 0x11 ? 0 : 1);
    }

    unsigned char area[4096] __attribute__((aligned(64)));
    struct iovec iov = { area, sizeof(area) };

    waitpid(pid, &st, 0);
    CHECK(!ptrace(PTRACE_GETREGSET, pid, 0x202, &iov) && iov.iov_len >= 832 && area[576 + 48] == 0x11);
    area[576 + 48] = 0x77;
    CHECK(!ptrace(PTRACE_SETREGSET, pid, 0x202, &iov));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(waitpid(pid, &st, 0) == pid && EXITED(st, 0));
#endif

    sigaction(SIGUSR1, &old[0], NULL);
    sigaction(SIGUSR2, &old[1], NULL);
}

static void test_exec(void) {
    char line[256];

    FAILS(execl("missing", "missing", NULL), ENOENT);
    FAILS(execl("/", "/", NULL), EACCES);
    write_file("plain", "nonsense", 0600);
    FAILS(execl("plain", "plain", NULL), EACCES);
    chmod("plain", 0700);
    FAILS(execl("plain", "plain", NULL), ENOEXEC);
    write_file("plain", "", 0700);
    FAILS(execl("plain", "plain", NULL), ENOEXEC);
    FAILS(syscall(SYS_execve, self, (char**)8, NULL), EFAULT);

    // Descriptors, signals and arguments across exec
    CHECK(EXITED(CHILD({
        signal(SIGUSR1, SIG_IGN);
        signal(SIGUSR2, handler);
        dup2(0, 40);
        dup2(0, 41);
        fcntl(41, F_SETFD, FD_CLOEXEC);
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGHUP);
        sigprocmask(SIG_SETMASK, &s, NULL);
        char* argv[] = { "name", "--exec-state", "", "last arg", NULL };
        char* envp[] = { "A=1", "B=", NULL };
        execve(self, argv, envp);
    }), 21));

    snprintf(line, sizeof(line), "#! %s --script with spaces \n", self);
    write_file("script", line, 0700);
    CHECK(EXITED(CHILD(execl("./script", "zero", "one", NULL)), 23));
    write_file("script2", "#!./script\n", 0700);
    CHECK(EXITED(CHILD(execl("./script2", "zero", "one", NULL)), 24));
    write_file("script3", "#!/missing/file\n", 0700);
    FAILS(execl("./script3", "x", NULL), ENOENT);
    write_file("endless", "#!./endless\n", 0700);
    FAILS(execl("./endless", "x", NULL), ELOOP);

    int fd = open(self, O_RDONLY);
    char* argv[] = { "x", "--exec-pid", "0", NULL };
    CHECK(EXITED(CHILD(fexecve(fd, argv, environ)), 18));
    close(fd);

    // Large arguments, up to the limit for one string
    char* big = malloc(200000);
    memset(big, 'b', 200000);
    big[199999] = 0;
    FAILS(execl(self, self, big, NULL), E2BIG);
    big[100000] = 0;
    CHECK(EXITED(CHILD(execl(self, self, "--length", big, big, NULL)), 25));
    free(big);
    unlink("plain"); unlink("script"); unlink("script2"); unlink("script3"); unlink("endless");
}

static void test_time(void) {
    struct timespec a, b;
    long start = now_ms();

    sleep_ms(30);
    CHECK(now_ms() - start >= 30 && now_ms() - start < 500);
    clock_gettime(CLOCK_MONOTONIC, &a);
    int backwards = 0;
    for (int i = 0; i < 100000; i++) {
        clock_gettime(CLOCK_MONOTONIC, &b);
        backwards += b.tv_sec < a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec < a.tv_nsec);
        a = b;
    }
    CHECK(!backwards);
    CHECK(time(NULL) > 1700000000);
    CHECK(!clock_getres(CLOCK_MONOTONIC, &a) && a.tv_sec == 0 && a.tv_nsec == 1);
    FAILS(syscall(SYS_clock_gettime, 77, &a), EINVAL);
    a = (struct timespec) { 0, 1000000000 };
    FAILS(nanosleep(&a, NULL), EINVAL);
    a = (struct timespec) { -1, 0 };
    FAILS(nanosleep(&a, NULL), EINVAL);
    clock_gettime(CLOCK_MONOTONIC, &a);
    a.tv_nsec += 20000000;
    if (a.tv_nsec >= 1000000000) { a.tv_sec++; a.tv_nsec -= 1000000000; }
    CHECK(!clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &a, NULL));
    clock_gettime(CLOCK_MONOTONIC, &b);
    CHECK(b.tv_sec > a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec >= a.tv_nsec));

    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
    start = now_ms();
    do {
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
    } while ((b.tv_sec - a.tv_sec) * 1000000000 + b.tv_nsec - a.tv_nsec < 30000000);
    CHECK(now_ms() - start >= 29);
    CHECK(clock() > 0);

    set_handler(SIGVTALRM, handler, 0);
    got[SIGVTALRM] = 0;
    setitimer(ITIMER_VIRTUAL, &(struct itimerval) { { 0, 10000 }, { 0, 10000 } }, NULL);
    start = now_ms();
    while (got[SIGVTALRM] < 2 && now_ms() - start < 3000) for (volatile int i = 0; i < 100000; i++) { }
    CHECK(got[SIGVTALRM] >= 2);
    setitimer(ITIMER_VIRTUAL, &(struct itimerval) { 0 }, NULL);
    signal(SIGVTALRM, SIG_DFL);

    CHECK(alarm(100) == 0 && alarm(0) == 100);
    set_handler(SIGALRM, handler, 0);
    got[SIGALRM] = 0;
    setitimer(ITIMER_REAL, &(struct itimerval) { { 0, 10000 }, { 0, 10000 } }, NULL);
    while (got[SIGALRM] < 3) pause();
    struct itimerval it;
    CHECK(!getitimer(ITIMER_REAL, &it) && it.it_interval.tv_usec == 10000);
    setitimer(ITIMER_REAL, &(struct itimerval) { 0 }, NULL);
    signal(SIGALRM, SIG_DFL);
    struct tms tms;
    CHECK(times(&tms) != -1);
}

static void test_system(void) {
    struct utsname u;
    struct sysinfo si;
    char name[16];
    unsigned char r[32] = { 0 }, zero[32] = { 0 };

    CHECK(!uname(&u) && !strcmp(u.machine, "x86_64") && u.release[0] >= '4');
    CHECK(!sysinfo(&si) && si.totalram && si.freeram < si.totalram && si.procs >= 1 && si.mem_unit);
    CHECK(getrandom(r, 32, 0) == 32 && memcmp(r, zero, 32));
    FAILS(getrandom(r, 32, 0x100), EINVAL);
    CHECK(!pthread_setname_np(pthread_self(), "a-name") && !pthread_getname_np(pthread_self(), name, 16) && !strcmp(name, "a-name"));
    FAILS(syscall(SYS_prctl, 9999, 0, 0, 0, 0), EINVAL);
    FAILS(syscall(100000), ENOSYS);
    FAILS(syscall(SYS_reboot, 1, 2, 3, 0), geteuid() ? EPERM : EINVAL);
    FAILS(socket(AF_UNSPEC, SOCK_STREAM, 0), EAFNOSUPPORT);
    FAILS(bind(0, NULL, 0), ENOTSOCK);

    CHECK(getauxval(AT_PAGESZ) == 4096 && getauxval(AT_RANDOM) && getauxval(AT_CLKTCK) == 100);
    CHECK(getauxval(AT_UID) == getuid() && getauxval(AT_SECURE) == 0 && !strcmp((char*)getauxval(AT_PLATFORM), sizeof(long) == 8 ? "x86_64" : "i686"));
    CHECK(getauxval(AT_PHENT) == (sizeof(long) == 8 ? sizeof(Elf64_Phdr) : sizeof(Elf32_Phdr)) && getauxval(AT_EXECFN));
    CHECK((unsigned long)__builtin_frame_address(0) % 16 == (sizeof(long) == 8 ? 0 : 8));

    // The rest needs root
    if (geteuid()) return;
    CHECK(EXITED(CHILD({
        uid_t a, b, c;
        write_file("secret", "x", 0600);
        CHECK(!chmod(".", 0777));
        CHECK(!setgroups(0, NULL) && !setresgid(100, 100, 100) && !setresuid(1000, 1000, 0));
        CHECK(!getresuid(&a, &b, &c) && a == 1000 && b == 1000 && c == 0);
        FAILS(open("secret", O_RDONLY), EACCES);
        FAILS(chown("secret", 1000, 100), EPERM);
        FAILS(kill(1, SIGTERM), EPERM);
        CHECK(!seteuid(0) && !setuid(1000));
        FAILS(setuid(0), EPERM);
        FAILS(chroot("."), EPERM);
        FAILS(sethostname("x", 1), EPERM);
        FAILS(unlink("/no-such-dir/x"), ENOENT);
    }), 0));
    unlink("secret");
}

static atomic_int stress_ops;
static void* stress_thread(void* arg) {
    unsigned seed = (long)arg;
    for (int i = 0; i < 200; i++) {
        char* m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return (void*)1;
        for (int j = 0; j < 65536; j += 4096) m[j] = rand_r(&seed);
        mprotect(m, 4096, PROT_READ);
        munmap(m, 65536);
        atomic_fetch_add(&stress_ops, 1);
    }
    return NULL;
}

static void test_stress(void) {
    pid_t pids[8];

    for (int i = 0; i < 8; i++) {
        pids[i] = fork();
        if (pids[i]) continue;
        pthread_t t[4];
        void* r;
        for (long j = 0; j < 4; j++) pthread_create(&t[j], NULL, stress_thread, (void*)(j + i * 4));
        // Forking while other threads change the address space
        for (int j = 0; j < 20; j++) {
            pid_t c = fork();
            if (!c) _exit(0);
            int st;
            if (c < 0 || waitpid(c, &st, 0) != c || st) _exit(2);
        }
        for (int j = 0; j < 4; j++) { pthread_join(t[j], &r); if (r) _exit(3); }
        _exit(atomic_load(&stress_ops) == 800 ? 0 : 4);
    }
    for (int i = 0; i < 8; i++) {
        int st;
        CHECK(waitpid(pids[i], &st, 0) == pids[i] && EXITED(st, 0));
    }
}

// The other side of the exec tests
static int exec_mode(int argc, char** argv) {
    if (!strcmp(argv[1], "--exec-pid"))
        return atoi(argv[2]) == 0 ? 18 : atoi(argv[2]) == getpid() && getpid() == gettid() ? 17 : 1;

    if (!strcmp(argv[1], "--length"))
        return argc == 4 && strlen(argv[2]) == 100000 && strlen(argv[3]) == 100000 ? 25 : 1;

    // argv: interpreter, the rest of the line as one argument, script, one
    if (!strncmp(argv[1], "--script", 8)) {
        if (strcmp(argv[1], "--script with spaces")) return 2;
        if (argc == 4 && !strcmp(argv[2], "./script") && !strcmp(argv[3], "one")) return 23;
        if (argc == 5 && !strcmp(argv[2], "./script") && !strcmp(argv[3], "./script2") && !strcmp(argv[4], "one")) return 24;
        return 3;
    }

    if (!strcmp(argv[1], "--exec-state")) {
        struct sigaction a, b;
        sigset_t s;
        sigaction(SIGUSR1, NULL, &a);
        sigaction(SIGUSR2, NULL, &b);
        sigprocmask(SIG_BLOCK, NULL, &s);
        CHECK(argc == 4 && !strcmp(argv[0], "name") && !argv[2][0] && !strcmp(argv[3], "last arg") && !argv[4]);
        CHECK(!strcmp(environ[0], "A=1") && !strcmp(environ[1], "B=") && !environ[2]);
        CHECK(a.sa_handler == SIG_IGN && b.sa_handler == SIG_DFL && sigismember(&s, SIGHUP));
        CHECK(fcntl(40, F_GETFD) == 0);
        FAILS(fcntl(41, F_GETFD), EBADF);
        return failures ? 1 : 21;
    }

    return 0;
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "files", test_files }, { "dirs", test_dirs }, { "fds", test_fds }, { "locks", test_locks }, { "pipes", test_pipes },
        { "poll", test_poll }, { "memory", test_memory }, { "shared", test_shared_memory }, { "faults", test_faults }, { "signals", test_signals },
        { "processes", test_processes }, { "threads", test_threads }, { "avx", test_avx }, { "exec", test_exec },
        { "time", test_time }, { "system", test_system }, { "stress", test_stress },
    };

    if (argc > 1 && !strncmp(argv[1], "--", 2)) return exec_mode(argc, argv);

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
