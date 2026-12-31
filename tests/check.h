// What the test programs share: checks, helpers and the main loop

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// The numbers for 32-bit programs whose times have 64 bits
#if defined(__i386__) && _TIME_BITS == 64
#undef SYS_futex
#undef SYS_timer_settime
#undef SYS_timer_gettime
#undef SYS_sched_rr_get_interval
#undef SYS_semtimedop
#undef SYS_clock_nanosleep
#undef SYS_clock_gettime
#undef SYS_ppoll
#undef SYS_pselect6
#define SYS_futex         SYS_futex_time64
#define SYS_timer_settime SYS_timer_settime64
#define SYS_timer_gettime SYS_timer_gettime64
#define SYS_sched_rr_get_interval SYS_sched_rr_get_interval_time64
#define SYS_semtimedop    SYS_semtimedop_time64
#define SYS_clock_nanosleep SYS_clock_nanosleep_time64
#define SYS_clock_gettime SYS_clock_gettime64
#define SYS_ppoll         SYS_ppoll_time64
#define SYS_pselect6      SYS_pselect6_time64
#endif

static int failures, checks;
static const char* self;
static const char* kind = "";     // name of the executable, to tell outputs apart
static char dir[64];

struct test { const char* name; void (*fn)(void); };

#define CHECK(cond) do {                                                        \
    checks++;                                                                   \
    if (!(cond)) {                                                              \
        failures++;                                                             \
        dprintf(1, "%s: FAIL %s:%d: %s (errno %d)\n", kind, __func__, __LINE__, #cond, errno); \
    }                                                                           \
} while (0)

// The call fails with an error number
#define FAILS(expr, error) do { errno = 0; long r_ = (long)(expr); CHECK(r_ == -1 && errno == (error)); } while (0)

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, ms % 1000 * 1000000 };
    while (nanosleep(&ts, &ts) && errno == EINTR) { }
}

// Runs code in a child process and returns its wait status
#define CHILD(...) ({                           \
    fflush(NULL);                               \
    pid_t pid_ = fork();                        \
    if (!pid_) { failures = 0; { __VA_ARGS__; } _exit(failures ? 99 : 0); } \
    int status_ = -1;                           \
    CHECK(waitpid(pid_, &status_, 0) == pid_);  \
    status_;                                    \
})

// Functions, because CHILD() must be evaluated only once
static int EXITED(int status, int code) { return WIFEXITED(status) && WEXITSTATUS(status) == code; }
static int KILLED(int status, int sig) { return WIFSIGNALED(status) && WTERMSIG(status) == sig; }

static void handler(int sig);

static void set_handler(int sig, void (*fn)(int), int flags) {
    struct sigaction sa = { .sa_handler = fn, .sa_flags = flags };
    CHECK(!sigaction(sig, &sa, NULL));
}

static volatile sig_atomic_t got[65];
static void handler(int sig) { got[sig]++; }


static int run_tests(const struct test* tests, unsigned count, int argc, char** argv) {
    static char path[PATH_MAX];

    self = realpath(argv[0], path);
    kind = strrchr(self, '/') + 1;
    snprintf(dir, sizeof(dir), "/tmp/nucleus-test-%d", getpid());
    if (mkdir(dir, 0700) || chdir(dir)) { perror(dir); return 1; }

    for (unsigned i = 0; i < count; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name)) continue;
        int before = failures;
        dprintf(1, "%s: %s\n", kind, tests[i].name);
        tests[i].fn();
        if (failures != before) dprintf(1, "%s: %s: %d failed\n", kind, tests[i].name, failures - before);
    }

    chdir("/");
    rmdir(dir);
    dprintf(1, "%s: %d checks, %d failed\n", kind, checks, failures);

    return failures ? 1 : 0;
}
