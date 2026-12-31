// Filters for system calls
#include "check.h"
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>

#ifdef __i386__
#define ARCH   AUDIT_ARCH_I386
#define RESULT REG_EAX
#else
#define ARCH   AUDIT_ARCH_X86_64
#define RESULT REG_RAX
#endif

static int seccomp(int op, int flags, void* args) { return syscall(SYS_seccomp, op, flags, args); }

// Answers one system call with `action`
static int filter_call(int nr, unsigned action, int flags) {
    struct sock_filter insns[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ARCH, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, action),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = { sizeof(insns) / sizeof(*insns), insns };
    return seccomp(SECCOMP_SET_MODE_FILTER, flags, &prog);
}

static void allow(void) { prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0); }

static void test_modes(void) {
    unsigned action = SECCOMP_RET_ERRNO;
    CHECK(!seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action));
    action = 0x12340000;
    FAILS(seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action), EOPNOTSUPP);
    FAILS(seccomp(99, 0, 0), EINVAL);
    CHECK(KILLED(CHILD({
        CHECK(prctl(PR_GET_SECCOMP) == 0);
        if (geteuid()) FAILS(filter_call(SYS_getppid, SECCOMP_RET_ERRNO | EXDEV, 0), EACCES);
        allow();
        struct sock_filter bad = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 64);
        struct sock_fprog prog = { 1, &bad };
        FAILS(seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog), EINVAL);
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_ERRNO | EXDEV, 0));
        FAILS(syscall(SYS_getppid), EXDEV);
        CHECK(prctl(PR_GET_SECCOMP) == 2 && getpid() > 0);
        // Children have them as well. A weaker answer changes nothing, a stronger one does.
        CHECK(EXITED(CHILD({ FAILS(syscall(SYS_getppid), EXDEV); }), 0));
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_ALLOW, 0));
        FAILS(syscall(SYS_getppid), EXDEV);
        FAILS(seccomp(SECCOMP_SET_MODE_STRICT, 0, NULL), EINVAL);
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_KILL_PROCESS, 0));
        if (failures) _exit(99);
        syscall(SYS_getppid);
    }), SIGSYS));
    CHECK(KILLED(CHILD({ allow(); filter_call(SYS_getppid, SECCOMP_RET_KILL_PROCESS, 0); syscall(SYS_getppid); }), SIGSYS));
    CHECK(KILLED(CHILD({ seccomp(SECCOMP_SET_MODE_STRICT, 0, NULL); getpid(); syscall(SYS_getppid); }), SIGKILL));
    CHECK(EXITED(CHILD({ prctl(PR_SET_SECCOMP, 1); syscall(SYS_exit, 4); }), 4));
}

static siginfo_t info;
static long result_register;
static void on_sigsys(int sig, siginfo_t* i, void* context) {
    ucontext_t* c = context;
    info = *i;
    result_register = c->uc_mcontext.gregs[RESULT];
    c->uc_mcontext.gregs[RESULT] = 1234;
}

static void test_trap(void) {
    CHECK(EXITED(CHILD({
        struct sigaction action = { .sa_sigaction = on_sigsys, .sa_flags = SA_SIGINFO };
        sigaction(SIGSYS, &action, NULL);
        allow();
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_TRAP | 55, 0));
        CHECK(syscall(SYS_getppid) == 1234 && result_register == SYS_getppid);
        CHECK(info.si_signo == SIGSYS && info.si_code == 1 && info.si_errno == 55);
        CHECK(info.si_syscall == SYS_getppid && info.si_arch == ARCH && info.si_call_addr);
    }), 0));
}

static volatile int go;
static void* thread(void* arg) {
    while (!go) usleep(100);
    errno = 0;
    long r = syscall(SYS_getppid);
    return (void*)(long)(r < 0 ? errno : 0);
}

static void test_threads(void) {
    CHECK(EXITED(CHILD({
        pthread_t a; pthread_t b;
        void* r;
        pthread_create(&a, NULL, thread, NULL);
        allow();
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_ERRNO | EXDEV, SECCOMP_FILTER_FLAG_TSYNC));
        pthread_create(&b, NULL, thread, NULL);
        go = 1;
        CHECK(!pthread_join(a, &r) && (long)r == EXDEV && !pthread_join(b, &r) && (long)r == EXDEV);
    }), 0));
    // Only the thread dies
    go = 0;
    CHECK(EXITED(CHILD({
        pthread_t a;
        pthread_attr_t attr;
        allow();
        CHECK(!filter_call(SYS_getppid, SECCOMP_RET_KILL_THREAD, 0));
        pthread_create(&a, NULL, thread, NULL);
        go = 1;
        while (access("/proc/self/task", F_OK) || syscall(SYS_tgkill, getpid(), getpid() + 1, 0) == 0) usleep(100);
    }), 0));
}

#ifndef __i386__
static void test_tracer(void) {
    int status;
    int pid = fork();
    if (!pid) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        allow();
        filter_call(SYS_getppid, SECCOMP_RET_TRACE | 77, 0);
        int first = syscall(SYS_getppid);
        int second = syscall(SYS_getppid);
        _exit(first == getpid() && second == -1 && errno == EXDEV ? 0 : 1);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status));
    CHECK(!ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESECCOMP));
    for (int i = 0; i < 2; i++) {
        struct user_regs_struct regs;
        unsigned long data = 0;
        ptrace(PTRACE_CONT, pid, 0, 0);
        CHECK(waitpid(pid, &status, 0) == pid && status >> 8 == (SIGTRAP | PTRACE_EVENT_SECCOMP << 8));
        CHECK(!ptrace(PTRACE_GETEVENTMSG, pid, 0, &data) && data == 77);
        CHECK(!ptrace(PTRACE_GETREGS, pid, 0, &regs) && regs.orig_rax == SYS_getppid);
        // Another call, and then none at all
        regs.orig_rax = i ? -1 : SYS_getpid;
        if (i) regs.rax = -EXDEV;
        CHECK(!ptrace(PTRACE_SETREGS, pid, 0, &regs));
    }
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    // Without a tracer there is nobody to ask
    CHECK(EXITED(CHILD({ allow(); filter_call(SYS_getppid, SECCOMP_RET_TRACE, 0); FAILS(syscall(SYS_getppid), ENOSYS); }), 0));
}
#endif

static const struct test tests[] = {
    { "modes", test_modes }, { "trap", test_trap }, { "threads", test_threads }, 
#ifndef __i386__
    { "tracer", test_tracer },
#endif
};

int main(int argc, char** argv) {
    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}
