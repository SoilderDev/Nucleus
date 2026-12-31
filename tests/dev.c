// Terminals, /proc and, on Nucleus only, virtual terminals, input and the
// framebuffer

#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <termios.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

static char buf[70000];

// Reads what is there, waiting up to 50 ms for the first byte
static int take(int fd) {
    struct pollfd p = { fd, POLLIN, 0 };
    int n = 0, r;

    memset(buf, 0, 4096);
    while (n < 4000 && poll(&p, 1, n ? 5 : 50) > 0 && (r = read(fd, buf + n, 4000 - n)) > 0) n += r;
    return n;
}

#define SENDS(from, text, to, expected) do {                        \
    CHECK(write(from, text, strlen(text)) == (ssize_t)strlen(text)); \
    int n_ = take(to);                                              \
    CHECK(n_ == (int)strlen(expected) && !memcmp(buf, expected, n_)); \
} while (0)

static void test_pty(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY), number = -1, n;
    char name[64];
    struct termios t, old;
    struct winsize size = { 24, 80, 0, 0 };

    CHECK(m >= 0 && !ioctl(m, TIOCGPTN, &number));
    sprintf(name, "/dev/pts/%d", number);
    FAILS(open(name, O_RDWR | O_NOCTTY), EIO);          // still locked
    CHECK(!unlockpt(m) && !strcmp(ptsname(m), name));
    int s = open(name, O_RDWR | O_NOCTTY);
    CHECK(s >= 0 && isatty(s) && isatty(m));
    CHECK(!strcmp(ttyname(s) ?: "", name));

    // Defaults: canonical, echo, signals
    CHECK(!tcgetattr(s, &old) && old.c_lflag == (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN));
    CHECK(old.c_iflag == (ICRNL | IXON) && old.c_oflag == (OPOST | ONLCR));
    CHECK(old.c_cc[VINTR] == 3 && old.c_cc[VEOF] == 4 && old.c_cc[VERASE] == 127 && old.c_cc[VMIN] == 1);

    SENDS(m, "ab", m, "ab");
    CHECK(ioctl(s, FIONREAD, &n) == 0 && n == 0);
    fcntl(s, F_SETFL, O_NONBLOCK);
    FAILS(read(s, buf, 10), EAGAIN);
    SENDS(m, "\177c\r", m, "\b \bc\r\n");
    CHECK(take(s) == 3 && !strcmp(buf, "ac\n"));
    SENDS(s, "x\ny", m, "x\r\ny");
    SENDS(m, "one two\027six\025\001z\n", m, "one two\b \b\b \b\b \bsix\b \b\b \b\b \b\b \b\b \b\b \b\b \b^Az\r\n");
    CHECK(take(s) == 3 && !strcmp(buf, "\001z\n"));
    write(m, "l1\nl2\n", 6);
    CHECK(read(s, buf, 10) == 3 && read(s, buf, 1) == 1 && read(s, buf, 10) == 2);
    write(m, "q\004", 2);
    CHECK(read(s, buf, 10) == 1);
    write(m, "\004", 1);
    CHECK(read(s, buf, 10) == 0);
    write(m, "\026\003\n", 3);
    CHECK(read(s, buf, 10) == 2 && buf[0] == 3);
    take(m);

    // Raw
    t = old;
    cfmakeraw(&t);
    CHECK(!tcsetattr(s, TCSANOW, &t));
    CHECK(write(m, "\003\r\n", 3) == 3 && take(s) == 3 && !strcmp(buf, "\003\r\n"));
    SENDS(s, "a\nb", m, "a\nb");
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 1;
    tcsetattr(s, TCSANOW, &t);
    fcntl(s, F_SETFL, 0);
    long start = now_ms();
    CHECK(read(s, buf, 5) == 0 && now_ms() - start >= 90);
    tcsetattr(s, TCSAFLUSH, &old);

    // Size, and the queues
    CHECK(!ioctl(m, TIOCSWINSZ, &size));
    memset(&size, 0, sizeof(size));
    CHECK(!ioctl(s, TIOCGWINSZ, &size) && size.ws_row == 24 && size.ws_col == 80);
    write(m, "flushed\n", 8);
    CHECK(!tcflush(s, TCIFLUSH) && !ioctl(s, FIONREAD, &n) && n == 0);
    take(m);
    FAILS(ioctl(s, 0x5499, 0), ENOTTY);

    // Packet mode
    n = 1;
    CHECK(!ioctl(m, TIOCPKT, &n));
    write(s, "p", 1);
    CHECK(read(m, buf, 10) == 2 && buf[0] == TIOCPKT_DATA && buf[1] == 'p');
    tcflush(s, TCIOFLUSH);
    CHECK(read(m, buf, 10) == 1 && (buf[0] & TIOCPKT_FLUSHREAD));
    n = 0;
    ioctl(m, TIOCPKT, &n);

    // Closing either end
    write(s, "last", 4);
    close(s);
    CHECK(read(m, buf, 10) == 4);
    FAILS(read(m, buf, 10), EIO);
    struct pollfd p = { m, POLLIN | POLLOUT, 0 };
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP));
    s = open(name, O_RDWR | O_NOCTTY);
    CHECK(s >= 0);
    close(m);
    CHECK(read(s, buf, 10) == 0);
    FAILS(write(s, "x", 1), EIO);
    close(s);
    CHECK(access(name, F_OK) == -1);
    CHECK(open("/dev/tty", O_RDWR) >= 0 || errno == ENXIO);
}

// Waits until a process sleeps, so that a signal does not come too early
static void wait_asleep(pid_t pid) {
    char path[32], line[256];

    sprintf(path, "/proc/%d/stat", pid);

    for (int i = 0; i < 5000; i++) {
        int fd = open(path, O_RDONLY);
        ssize_t n = fd < 0 ? -1 : read(fd, line, sizeof(line) - 1);

        close(fd);
        line[n > 0 ? n : 0] = 0;
        char* state = strrchr(line, ')');
        if (!state || state[2] == 'S') break;

        sleep_ms(1);
    }
}

static void test_jobs(void) {
    int m, s, status;
    char c;

    CHECK(!openpty(&m, &s, NULL, NULL, NULL));
    pid_t pid = fork();

    if (!pid) {
        failures = 0;
        close(m);
        CHECK(setsid() == getpid());
        FAILS(tcgetpgrp(s), ENOTTY);
        CHECK(!ioctl(s, TIOCSCTTY, 0));
        CHECK(tcgetpgrp(s) == getpid() && tcgetsid(s) == getpid());
        int tty = open("/dev/tty", O_RDWR);
        CHECK(tty >= 0 && isatty(tty));

        // A foreground job gets ^C, one in the background cannot read
        set_handler(SIGINT, handler, 0);
        write(s, "1", 1);
        CHECK(read(s, &c, 1) == -1 && errno == EINTR && got[SIGINT] == 1);

        pid_t job = fork();
        if (!job) {
            setpgid(0, 0);
            read(s, &c, 1);
            _exit(c);
        }
        setpgid(job, job);
        CHECK(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN);
        signal(SIGTTOU, SIG_IGN);
        CHECK(!tcsetpgrp(s, job) && tcgetpgrp(s) == job);
        kill(-job, SIGCONT);
        write(s, "2", 1);
        CHECK(waitpid(job, &status, 0) == job && EXITED(status, 'k'));
        read(s, &c, 1);
        CHECK(!tcsetpgrp(s, getpgrp()));

        // TOSTOP
        struct termios t;
        tcgetattr(s, &t);
        t.c_lflag |= TOSTOP;
        tcsetattr(s, TCSANOW, &t);
        job = fork();
        if (!job) { setpgid(0, 0); signal(SIGTTOU, SIG_DFL); write(s, "no", 2); _exit(0); }
        CHECK(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU);
        kill(job, SIGKILL);
        waitpid(job, &status, 0);

        // The terminal goes away
        set_handler(SIGHUP, handler, 0);
        set_handler(SIGWINCH, handler, 0);
        write(s, "3", 1);
        while (!got[SIGWINCH]) sleep_ms(1);
        write(s, "4", 1);
        while (!got[SIGHUP]) sleep_ms(1);
        CHECK(read(s, &c, 1) == 0);
        _exit(failures ? 99 : 44);
    }

    close(s);
    CHECK(read(m, &c, 1) == 1 && c == '1');
    sleep_ms(5);
    wait_asleep(pid);
    write(m, "\003", 1);
    while (read(m, &c, 1) == 1 && c != '2') { }
    write(m, "k\n", 2);
    while (read(m, &c, 1) == 1 && c != '3') { }
    struct winsize size = { 30, 90, 0, 0 };
    ioctl(m, TIOCSWINSZ, &size);
    while (read(m, &c, 1) == 1 && c != '4') { }
    close(m);
    CHECK(waitpid(pid, &status, 0) == pid && EXITED(status, 44));
}

// Only what has pages can be mapped
static void test_mmap(void) {
    int p[2], sv[2], n;

    pipe(p);
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    int fds[] = { p[0], sv[0], open("/dev/null", O_RDWR), open("/dev/full", O_RDWR), open("/proc/self/mem", O_RDWR),
                  posix_openpt(O_RDWR | O_NOCTTY), open("/proc/self", O_RDONLY) };

    for (int i = 0; i < 7; i++) {
        CHECK(fds[i] >= 0);
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fds[i], 0) == MAP_FAILED && (errno == ENODEV || i == 2));
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fds[i], 0) == MAP_FAILED && (errno == ENODEV || i == 2));
        close(fds[i]);
    }

    int zero = open("/dev/zero", O_RDWR);
    char* private = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, zero, 4096);
    char* shared = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, zero, 0);
    CHECK(private != MAP_FAILED && shared != MAP_FAILED && !private[5000] && !shared[5000]);
    n = CHILD(private[5000] = 1; shared[5000] = 2);
    CHECK(EXITED(n, 0) && !private[5000] && shared[5000] == 2);
    munmap(private, 8192);
    munmap(shared, 8192);
    close(zero);
    close(p[1]);
    close(sv[1]);
}

// Large amounts in both directions, in small and big pieces
static void* pump(void* arg) {
    int fd = (long)arg;
    char out[700];

    for (int i = 0; i < 300000;) {
        int n = i + 700 > 300000 ? 300000 - i : 700;
        for (int k = 0; k < n; k++) out[k] = 'a' + (i + k) % 23;
        int r = write(fd, out, n);
        if (r <= 0) break;
        i += r;
    }
    return NULL;
}

static void test_flow(void) {
    int m, s;
    struct termios t;
    pthread_t thread;

    CHECK(!openpty(&m, &s, NULL, NULL, NULL));
    tcgetattr(s, &t);
    cfmakeraw(&t);
    tcsetattr(s, TCSANOW, &t);

    for (int way = 0; way < 2; way++) {
        int total = 0, bad = 0, r;
        pthread_create(&thread, NULL, pump, (void*)(long)(way ? m : s));
        while (total < 300000 && (r = read(way ? s : m, buf, 1 + total % 5000)) > 0)
            for (int i = 0; i < r; i++, total++) bad += buf[i] != 'a' + total % 23;
        pthread_join(thread, NULL);
        CHECK(total == 300000 && !bad);
    }
    close(m);
    close(s);
}

static char* slurp(const char* path) {
    int fd = open(path, O_RDONLY), n = 0, r;

    if (fd < 0) return NULL;
    while (n < (int)sizeof(buf) - 1 && (r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0) n += r;
    buf[n] = 0;
    close(fd);
    return buf;
}

static int in_dir(const char* path, const char* name) {
    DIR* d = opendir(path);
    struct dirent* e;
    int found = 0;

    while (d && (e = readdir(d))) found |= !strcmp(e->d_name, name);
    if (d) closedir(d);
    return found;
}

static void test_proc(void) {
    char path[100], link[PATH_MAX], text[100];
    struct stat st;
    int n;

    // Links
    sprintf(text, "%d", getpid());
    CHECK((n = readlink("/proc/self", link, 100)) == (int)strlen(text) && !strncmp(link, text, n));
    CHECK((n = readlink("/proc/self/exe", link, PATH_MAX)) > 0 && n == (int)strlen(self) && !strncmp(link, self, n));
    CHECK((n = readlink("/proc/self/cwd", link, PATH_MAX)) > 0 && n == (int)strlen(dir) && !strncmp(link, dir, n));
    CHECK(in_dir("/proc", text) && in_dir("/proc", "meminfo") && !in_dir("/proc", "99999999"));

    // Files behind descriptors, even deleted ones
    int fd = open("gone", O_RDWR | O_CREAT, 0600);
    write(fd, "hello", 5);
    unlink("gone");
    sprintf(path, "/proc/self/fd/%d", fd);
    n = readlink(path, link, PATH_MAX);
    link[n > 0 ? n : 0] = 0;
    CHECK(strstr(link, "/gone (deleted)"));
    int again = open(path, O_RDONLY);
    CHECK(again >= 0 && read(again, buf, 10) == 5);
    CHECK(!stat(path, &st) && st.st_size == 5 && !lstat(path, &st) && S_ISLNK(st.st_mode));
    close(again);
    sprintf(path, "/proc/self/fdinfo/%d", fd);
    CHECK(slurp(path) && strstr(buf, "pos:\t5\n") && strstr(buf, "flags:\t0"));
    close(fd);
    FAILS(open(path, O_RDONLY), ENOENT);
    int p[2];
    pipe(p);
    sprintf(path, "/proc/self/fd/%d", p[0]);
    fstat(p[0], &st);
    sprintf(text, "pipe:[%lu]", st.st_ino);
    CHECK((n = readlink(path, link, 100)) == (int)strlen(text) && !strncmp(link, text, n));
    close(p[0]); close(p[1]);

    // Contents
    sprintf(text, "Pid:\t%d\nPPid:\t%d\n", getpid(), getppid());
    CHECK(slurp("/proc/self/status") && strstr(buf, text) && strstr(buf, "\nThreads:\t1\n") && strstr(buf, "\nVmRSS:"));
    int pid = 0, ppid = 0;
    char state = 0;
    CHECK(slurp("/proc/self/stat") && sscanf(strrchr(buf, ')'), ") %c %d", &state, &ppid) == 2);
    CHECK(sscanf(buf, "%d (", &pid) == 1 && pid == getpid() && ppid == getppid() && state == 'R');
    int fields = 1;
    for (char* c = buf; *c; c++) fields += *c == ' ';
    CHECK(fields == 52);
    CHECK(slurp("/proc/self/cmdline") && strstr(buf, "dev") && !strstr(buf, "\n"));
    CHECK(slurp("/proc/self/maps") && strstr(buf, self) && strstr(buf, "[stack]") && strstr(buf, " r-xp "));
    CHECK(slurp("/proc/self/limits") && strstr(buf, "Max open files"));
    CHECK(slurp("/proc/self/mountinfo") && strstr(buf, " /proc ") && strstr(buf, " - proc "));
    CHECK(slurp("/proc/filesystems") && strstr(buf, "nodev\tproc\n"));
    CHECK(slurp("/proc/meminfo") && !strncmp(buf, "MemTotal:", 9) && strstr(buf, "MemAvailable:"));
    CHECK(slurp("/proc/cpuinfo") && !strncmp(buf, "processor\t: 0\nvendor_id\t: ", 26) && strstr(buf, "\nflags\t\t: fpu "));
    CHECK(slurp("/proc/stat") && !strncmp(buf, "cpu  ", 5) && strstr(buf, "\ncpu0 ") && strstr(buf, "\nbtime "));
    CHECK(slurp("/proc/interrupts") && strstr(buf, "CPU0"));
    CHECK(slurp("/proc/devices") && !strncmp(buf, "Character devices:\n  1 mem\n", 27) && strstr(buf, "\n136 pts\n"));
    double up = 0, idle = 0, load = -1;
    CHECK(slurp("/proc/uptime") && sscanf(buf, "%lf %lf", &up, &idle) == 2 && up > 0);
    CHECK(slurp("/proc/loadavg") && sscanf(buf, "%lf", &load) == 1 && load >= 0);
    struct utsname names;
    uname(&names);
    CHECK(slurp("/proc/sys/kernel/osrelease") && !strncmp(buf, names.release, strlen(names.release)));
    CHECK(slurp("/proc/sys/kernel/pid_max") && atoi(buf) >= 32768);
    CHECK(slurp("/proc/sys/dev/tty/legacy_tiocsti") && (!strcmp(buf, "0\n") || !strcmp(buf, "1\n")));
    CHECK(mkdir("/proc/x", 0700) == -1 && open("/proc/x", O_CREAT | O_RDWR, 0600) == -1);

    // The name, and what the tests change
    fd = open("/proc/self/comm", O_RDWR);
    CHECK(fd >= 0 && write(fd, "renamed", 7) == 7);
    close(fd);
    CHECK(slurp("/proc/self/comm") && !strcmp(buf, "renamed\n"));
    fd = open("/proc/self/oom_score_adj", O_RDWR);
    CHECK(write(fd, "500", 3) == 3);
    FAILS(write(fd, "5000", 4), EINVAL);
    close(fd);
    CHECK(slurp("/proc/self/oom_score_adj") && !strcmp(buf, "500\n"));

    // Small reads give the same as a big one
    slurp("/proc/self/limits");
    char* whole = strdup(buf);
    fd = open("/proc/self/limits", O_RDONLY);
    int at = 0, r;
    while ((r = read(fd, link, 7)) > 0 && !memcmp(link, whole + at, r)) at += r;
    CHECK(at == (int)strlen(whole));
    CHECK(pread(fd, link, 20, 30) == 20 && !memcmp(link, whole + 30, 20));
    close(fd);
    free(whole);

    // Other processes, up to their end
    pipe(p);
    pid = fork();
    if (!pid) { char c; close(p[1]); read(p[0], &c, 1); _exit(0); }
    close(p[0]);
    sprintf(path, "/proc/%d/status", pid);
    int status = open(path, O_RDONLY);
    CHECK(status >= 0 && slurp(path) && strstr(buf, "\nPPid:\t"));
    sprintf(path, "/proc/%d", pid);
    char byte;
    sprintf(path, "/proc/%d/mem", pid);
    int mem = open(path, O_RDONLY);
    CHECK(pread(mem, &byte, 1, (off_t)(unsigned long)&byte) == 1);
    sprintf(path, "/proc/%d", pid);
    int d = open(path, O_RDONLY | O_DIRECTORY);
    CHECK(d >= 0 && !faccessat(d, "stat", R_OK, 0));
    close(p[1]);
    siginfo_t info;
    waitid(P_PID, pid, &info, WEXITED | WNOWAIT);
    sprintf(path, "/proc/%d/stat", pid);
    CHECK(slurp(path) && strstr(buf, ") Z "));
    CHECK(pread(mem, &byte, 1, (off_t)(unsigned long)&byte) == 0);
    close(mem);
    waitpid(pid, NULL, 0);
    FAILS(open(path, O_RDONLY), ENOENT);
    FAILS(read(status, buf, 10), ESRCH);
    CHECK(openat(d, "stat", O_RDONLY) == -1 && (errno == ENOENT || errno == ESRCH));
    close(status);
    close(d);
}

// Many processes come and go while others read about them
static void* reader(void* stop) {
    while (!__atomic_load_n((int*)stop, __ATOMIC_RELAXED)) {
        DIR* d = opendir("/proc");
        struct dirent* e;
        while (d && (e = readdir(d))) {
            char path[300], text[3000];
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            for (int i = 0; i < 4; i++) {
                snprintf(path, sizeof(path), "/proc/%s/%s", e->d_name, (const char*[]){ "maps", "stat", "status", "cmdline" }[i]);
                int fd = open(path, O_RDONLY);
                if (fd < 0) continue;
                while (read(fd, text, sizeof(text)) > 0) { }
                close(fd);
            }
            snprintf(path, sizeof(path), "/proc/%s/exe", e->d_name);
            readlink(path, text, sizeof(text));
        }
        if (d) closedir(d);
    }
    return NULL;
}

static void test_race(void) {
    pthread_t threads[3];
    int stop = 0, bad = 0;

    for (int i = 0; i < 3; i++) pthread_create(&threads[i], NULL, reader, &stop);
    for (int i = 0; i < 300; i++) {
        int status;
        pid_t pid = fork();
        if (!pid) _exit(i & 63);
        bad += waitpid(pid, &status, 0) != pid || !EXITED(status, i & 63);
    }
    stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(threads[i], NULL);
    CHECK(!bad);
}

// Not every machine and configuration has every device
static int missing(const char* path) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (fd < 0) dprintf(1, "%s: skipped, no %s\n", kind, path);
    close(fd);
    return fd < 0;
}

static void test_vt(void) {
    if (missing("/dev/tty0")) return;

    int fd = open("/dev/tty0", O_RDWR | O_NOCTTY), n = 0;
    struct vt_stat state;
    struct vt_mode mode;
    struct winsize size;
    char type;

    CHECK(fd >= 0 && isatty(fd));
    CHECK(!ioctl(fd, KDGKBTYPE, &type) && type == KB_101);
    CHECK(!ioctl(fd, VT_GETSTATE, &state) && state.v_active == 1);
    CHECK(!ioctl(fd, KDGETMODE, &n) && n == KD_TEXT);
    CHECK(!ioctl(fd, VT_GETMODE, &mode) && mode.mode == VT_AUTO);
    CHECK(!ioctl(fd, TIOCGWINSZ, &size) && size.ws_col >= 20 && size.ws_row >= 10);
    CHECK(!ioctl(fd, VT_OPENQRY, &n) && n > 1);

    int other = open("/dev/tty5", O_RDWR | O_NOCTTY);
    CHECK(!ioctl(fd, VT_ACTIVATE, 5) && !ioctl(fd, VT_WAITACTIVE, 5));
    CHECK(!ioctl(fd, VT_GETSTATE, &state) && state.v_active == 5);

    // Asks where the cursor is
    struct termios t;
    tcgetattr(other, &t);
    cfmakeraw(&t);
    tcsetattr(other, TCSANOW, &t);
    write(other, "\033[2J\033[7;9H\033[6n", 14);
    CHECK(take(other) == 6 && !strcmp(buf, "\033[7;9R"));
    write(other, "\033[c", 3);
    CHECK(take(other) == 5 && !strcmp(buf, "\033[?6c"));
    write(other, "\033[999;999H\033[6n", 14);
    CHECK(take(other) > 0);
    int row = 0, col = 0;
    CHECK(sscanf(buf, "\033[%d;%dR", &row, &col) == 2 && row == size.ws_row && col == size.ws_col);
    close(other);
    CHECK(!ioctl(fd, VT_ACTIVATE, 1) && !ioctl(fd, VT_WAITACTIVE, 1));
    close(fd);
}

static void test_input(void) {
    if (missing("/dev/input/event0")) return;

    int fd, n;
    struct input_id id;
    char name[80] = "";
    unsigned char bits[KEY_MAX / 8 + 1] = { 0 };
    fd = open("/dev/input/event0", O_RDWR | O_NONBLOCK);
    CHECK(fd >= 0 && !ioctl(fd, EVIOCGVERSION, &n) && n == EV_VERSION);
    CHECK(!ioctl(fd, EVIOCGID, &id) && id.bustype == BUS_I8042);
    CHECK(ioctl(fd, EVIOCGNAME(sizeof(name)), name) > 0 && strstr(name, "keyboard"));
    CHECK(ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) > 0 && (bits[KEY_A / 8] & 1 << KEY_A % 8));
    CHECK(ioctl(fd, EVIOCGKEY(sizeof(bits)), bits) > 0 && !(bits[KEY_A / 8] & 1 << KEY_A % 8));
    struct input_event event;
    FAILS(read(fd, &event, sizeof(event)), EAGAIN);
    FAILS(read(fd, &event, 3), EINVAL);
    CHECK(!ioctl(fd, EVIOCGRAB, 1L));
    int second = open("/dev/input/event0", O_RDONLY);
    FAILS(ioctl(second, EVIOCGRAB, 1L), EBUSY);
    close(second);
    CHECK(!ioctl(fd, EVIOCGRAB, 0L));
    close(fd);
    CHECK(slurp("/proc/bus/input/devices") && strstr(buf, "keyboard"));
}

static void inject(int fd, int type, int code, int value) {
    struct input_event events[2] = { { .type = type, .code = code, .value = value }, { .type = EV_SYN } };

    CHECK(write(fd, events, sizeof(events)) == sizeof(events));
}

static int is_packet(int fd, int size, int buttons, int dx, int dy, int fourth) {
    signed char p[8];
    int n = read(fd, p, sizeof(p));

    return n == size && (p[0] & 0xCF) == (8 | buttons) && p[1] == dx && p[2] == dy &&
           !!(p[0] & 0x10) == (dx < 0) && !!(p[0] & 0x20) == (dy < 0) && (size == 3 || p[3] == fourth);
}

// The first mouse, and /dev/input/mice as seen by programs for PS/2 mice
static void test_mouse(void) {
    if (missing("/dev/input/mouse0")) return;

    unsigned char bits[KEY_MAX / 8 + 1], answer[8];
    char path[40];
    int fd = -1;

    for (int i = 0; i < 32 && fd < 0; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDWR | O_NONBLOCK);
        memset(bits, 0, sizeof(bits));
        if (fd >= 0 && (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(bits)), bits) < 0 || (bits[0] & 3) != 3)) {
            close(fd);
            fd = -1;
        }
    }

    int mice = open("/dev/input/mice", O_RDWR | O_NONBLOCK), one = open("/dev/input/mouse0", O_RDONLY | O_NONBLOCK);
    struct pollfd p = { mice, POLLIN };
    struct stat st;

    CHECK(fd >= 0 && mice >= 0 && one >= 0);
    CHECK(!fstat(mice, &st) && st.st_rdev == makedev(13, 63) && !fstat(one, &st) && st.st_rdev == makedev(13, 32));
    FAILS(open("/dev/input/mouse30", O_RDONLY), ENOENT);
    CHECK(poll(&p, 1, 0) == 0);
    FAILS(read(mice, answer, 3), EAGAIN);

    inject(fd, EV_REL, REL_X, 5);
    inject(fd, EV_REL, REL_Y, 300);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(is_packet(mice, 3, 0, 5, -127, 0) && is_packet(mice, 3, 0, 0, -127, 0) && is_packet(mice, 3, 0, 0, -46, 0));
    FAILS(read(mice, answer, 3), EAGAIN);
    CHECK(is_packet(one, 3, 0, 5, -127, 0));

    // Every change of a button is a packet of its own
    inject(fd, EV_KEY, BTN_LEFT, 1);
    inject(fd, EV_KEY, BTN_LEFT, 0);
    inject(fd, EV_KEY, BTN_RIGHT, 1);
    inject(fd, EV_REL, REL_X, -1);
    inject(fd, EV_KEY, BTN_RIGHT, 0);
    CHECK(is_packet(mice, 3, 1, 0, 0, 0) && is_packet(mice, 3, 0, 0, 0, 0) && is_packet(mice, 3, 2, -1, 0, 0));
    CHECK(is_packet(mice, 3, 0, 0, 0, 0));

    CHECK(write(mice, "\xF2", 1) == 1 && read(mice, answer, 8) == 2 && answer[0] == 0xFA && answer[1] == 0);
    CHECK(write(mice, "\xF3\xC8\xF3\x64\xF3\x50", 6) == 6 && read(mice, answer, 8) == 1 && answer[0] == 0xFA);
    CHECK(write(mice, "\xF2", 1) == 1 && read(mice, answer, 1) == 1 && read(mice, answer, 8) == 1 && answer[0] == 3);
    inject(fd, EV_REL, REL_X, 1);
    CHECK(is_packet(mice, 4, 0, 1, 0, 0));
    CHECK(write(mice, "\xFF", 1) == 1 && read(mice, answer, 8) == 3 && answer[1] == 0xAA && !answer[2]);
    inject(fd, EV_REL, REL_X, 1);
    CHECK(is_packet(mice, 3, 0, 1, 0, 0));

    // A program that is waiting
    pid_t pid = fork();
    if (!pid) {
        usleep(30000);
        inject(fd, EV_REL, REL_Y, -2);
        _exit(0);
    }
    CHECK(!fcntl(mice, F_SETFL, 0) && is_packet(mice, 3, 0, 0, 2, 0));
    waitpid(pid, NULL, 0);
    close(fd);
    close(mice);
    close(one);
    CHECK(slurp("/proc/bus/input/devices") && strstr(buf, "mouse0"));
}

static void test_fb(void) {
    // 32-bit programs cannot ask for the fixed data
    if (missing("/dev/fb0") || sizeof(long) == 4) return;

    int fd, n;
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    fd = open("/dev/fb0", O_RDWR);
    CHECK(fd >= 0 && !ioctl(fd, FBIOGET_VSCREENINFO, &var) && !ioctl(fd, FBIOGET_FSCREENINFO, &fix));
    CHECK(var.xres >= 640 && var.bits_per_pixel == 32 && var.red.offset == 16 && fix.line_length >= var.xres * 4);
    CHECK(fix.type == FB_TYPE_PACKED_PIXELS && fix.visual == FB_VISUAL_TRUECOLOR);
    size_t bytes = (size_t)fix.line_length * var.yres;
    unsigned* pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    size_t last = bytes - 4;
    unsigned old = pixels[last / 4], value = 0;
    pixels[last / 4] = 0x123456;
    CHECK(pread(fd, &value, 4, last) == 4 && (value & 0xFFFFFF) == 0x123456);
    value = 0x654321;
    CHECK(pwrite(fd, &value, 4, last) == 4 && (pixels[last / 4] & 0xFFFFFF) == 0x654321);
    pixels[last / 4] = old;
    CHECK(pread(fd, &value, 4, fix.smem_len) == 0);
    CHECK(pwrite(fd, &value, 4, fix.smem_len) <= 0);
    pid_t pid = fork();
    if (!pid) { value = pixels[0]; pixels[0] = value; _exit(0); }
    CHECK(waitpid(pid, &n, 0) == pid && EXITED(n, 0));
    CHECK(!munmap(pixels, bytes));
    unsigned width = var.xres;
    var.xres = 100000;
    n = ioctl(fd, FBIOPUT_VSCREENINFO, &var);
    CHECK(n ? errno == EINVAL : var.xres == width);     // or the only mode that there is
    // A palette can be set, even if it changes nothing
    unsigned short red[2] = { 1, 2 }, green[2] = { 3, 4 }, blue[2] = { 5, 6 }, back[2] = { 0 };
    struct fb_cmap cmap = { 20, 2, red, green, blue, NULL };
    CHECK(!ioctl(fd, FBIOPUTCMAP, &cmap));
    cmap.green = back;
    CHECK(!ioctl(fd, FBIOGETCMAP, &cmap) && back[0] == 3 && back[1] == 4 && red[1] == 2);
    cmap.red = NULL;
    CHECK(ioctl(fd, FBIOPUTCMAP, &cmap) && errno == EFAULT);
    close(fd);
    CHECK(slurp("/proc/fb") && !strncmp(buf, "0 ", 2));
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "pty", test_pty }, { "jobs", test_jobs }, { "flow", test_flow }, { "mmap", test_mmap }, { "proc", test_proc }, { "race", test_race },
        { "vt", test_vt }, { "input", test_input }, { "mouse", test_mouse }, { "fb", test_fb },
    };
    struct utsname names;

    uname(&names);


    // Linux may not have the devices, and the user is looking at the screen
    int nucleus = !!strstr(names.release, "nucleus");

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]) - (nucleus ? 0 : 3), argc, argv);
}
