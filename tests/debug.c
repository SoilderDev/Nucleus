// ptrace and access to the memory of other processes

#include "check.h"
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/mman.h>
#include <linux/futex.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <linux/ptrace.h>

static int STOPPED(int status, int sig) { return WIFSTOPPED(status) && status >> 8 == sig; }
static int EVENT(int status, int event) { return WIFSTOPPED(status) && status >> 8 == (SIGTRAP | event << 8); }

static volatile long word = 0x1122334455667788;

// Starts a traced child that has stopped itself
#define TRACED(...) ({                                      \
    fflush(NULL);                                           \
    pid_t child_ = fork();                                  \
    if (!child_) {                                          \
        ptrace(PTRACE_TRACEME, 0, 0, 0);                    \
        raise(SIGSTOP);                                     \
        { __VA_ARGS__; }                                    \
        _exit(0);                                           \
    }                                                       \
    int stop_ = 0;                                          \
    CHECK(waitpid(child_, &stop_, 0) == child_ && STOPPED(stop_, SIGSTOP)); \
    child_;                                                 \
})

// Names the wait that never ends
static volatile int wait_line;
static void stuck(int sig) {
    (void)sig;
    dprintf(1, "debug: stuck in line %d\n", wait_line);
    _exit(1);
}

static int wait_for_(pid_t pid, int line) {
    int status = -1;
    wait_line = line;
    signal(SIGALRM, stuck);
    alarm(10);
    CHECK(waitpid(pid, &status, __WALL) == pid);
    alarm(0);
    return status;
}
#define wait_for(pid) wait_for_(pid, __LINE__)

static void test_signals(void) {
    pid_t pid = TRACED(set_handler(SIGUSR1, handler, 0); raise(SIGUSR1); raise(SIGUSR2);
                       _exit(got[SIGUSR1] ? 7 : 8));
    siginfo_t info;

    FAILS(ptrace(PTRACE_ATTACH, pid, 0, 0), EPERM);
    CHECK(!ptrace(PTRACE_GETSIGINFO, pid, 0, &info) && info.si_signo == SIGSTOP && info.si_pid == pid);
    FAILS(ptrace(PTRACE_CONT, pid, 0, 1000), EIO);
    CHECK(!ptrace(PTRACE_CONT, pid, 0, 0));
    int status = wait_for(pid);
    CHECK(STOPPED(status, SIGUSR1));
    CHECK(!ptrace(PTRACE_CONT, pid, 0, SIGUSR1));   // delivered
    status = wait_for(pid);
    CHECK(STOPPED(status, SIGUSR2));
    CHECK(waitpid(pid, &status, WNOHANG) == 0);     // reported only once
    CHECK(!ptrace(PTRACE_CONT, pid, 0, 0));         // dropped
    status = wait_for(pid);
    CHECK(EXITED(status, 7));
    FAILS(ptrace(PTRACE_CONT, pid, 0, 0), ESRCH);
    FAILS(ptrace(PTRACE_PEEKDATA, getppid(), &word, 0), ESRCH);

    // Another signal instead
    pid = TRACED(raise(SIGUSR1));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGUSR1));
    ptrace(PTRACE_CONT, pid, 0, SIGTERM);
    CHECK(KILLED(wait_for(pid), SIGTERM));

    pid = TRACED(pause());
    CHECK(!ptrace(PTRACE_KILL, pid, 0, 0));
    CHECK(KILLED(wait_for(pid), SIGKILL));

    // Ignored signals are reported as well, and waitid() tells them apart
    pid = TRACED(signal(SIGUSR1, SIG_IGN); raise(SIGUSR1));
    ptrace(PTRACE_CONT, pid, 0, 0);
    memset(&info, 0, sizeof(info));
    CHECK(!waitid(P_PID, pid, &info, WSTOPPED | WNOWAIT) && info.si_code == CLD_TRAPPED && info.si_status == SIGUSR1);
    CHECK(STOPPED(wait_for(pid), SIGUSR1));
    CHECK(!ptrace(PTRACE_DETACH, pid, 0, 0));
    CHECK(EXITED(wait_for(pid), 0));
}

static void test_memory(void) {
    pid_t pid = TRACED(_exit(word == 42 ? 5 : 6));
    long value = 0;

    errno = 0;
    CHECK(ptrace(PTRACE_PEEKDATA, pid, &word, 0) == 0x1122334455667788 && !errno);
    CHECK(syscall(SYS_ptrace, PTRACE_PEEKTEXT, pid, (char*)&word + 1, &value) == 0);
    FAILS(ptrace(PTRACE_PEEKDATA, pid, 8, 0), EIO);
    CHECK(!ptrace(PTRACE_POKEDATA, pid, &word, 42));
    CHECK(word == 0x1122334455667788);

    // Even code that is mapped read-only
    long code = ptrace(PTRACE_PEEKTEXT, pid, (void*)test_signals, 0);
    CHECK(code == *(long*)test_signals);
    CHECK(!ptrace(PTRACE_POKETEXT, pid, (void*)test_signals, ~code));
    CHECK(ptrace(PTRACE_PEEKTEXT, pid, (void*)test_signals, 0) == ~code && *(long*)test_signals == code);

    char path[64];
    sprintf(path, "/proc/%d/mem", pid);
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0 && pread(fd, &value, 8, (off_t)&word) == 8 && value == 42);
    FAILS(pread(fd, &value, 8, 8), EIO);
    close(fd);

    struct iovec here[2] = { { &value, 3 }, { (char*)&value + 3, 5 } }, there = { (void*)&word, 8 };
    value = 0;
    CHECK(process_vm_readv(pid, here, 2, &there, 1, 0) == 8 && value == 42);
    there.iov_base = (void*)8;
    FAILS(process_vm_readv(pid, here, 2, &there, 1, 0), EFAULT);
    FAILS(process_vm_readv(pid, here, 2, &there, 1, 1), EINVAL);
    there.iov_base = (void*)test_signals;
    FAILS(process_vm_writev(pid, here, 2, &there, 1, 0), EFAULT);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 5));
    there.iov_base = (void*)&word;
    FAILS(process_vm_readv(pid, here, 2, &there, 1, 0), ESRCH);

    // A large copy, over pages that do not exist yet
    size_t size = 300000;
    char* shared = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char* copy = malloc(size);
    pid = TRACED(for (size_t i = 0; i < size; i++) if (shared[i] != (char)(i * 7)) _exit(1));
    for (size_t i = 0; i < size; i++) copy[i] = i * 7;
    struct iovec a = { copy, size }, b = { shared, size };
    CHECK(process_vm_writev(pid, &a, 1, &b, 1, 0) == (ssize_t)size);
    CHECK(!shared[1]);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 0));
    free(copy);
    munmap(shared, size);
}

static long add(long a, long b) { return a * 3 + b; }

static void test_registers(void) {
    long (*volatile fn)(long, long) = add;
    pid_t pid = TRACED(__asm__ volatile("int3"); _exit(fn(4, 5)));
    struct user_regs_struct regs, again;

    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    CHECK(!ptrace(PTRACE_GETREGS, pid, 0, &regs));
    CHECK((unsigned char)ptrace(PTRACE_PEEKTEXT, pid, regs.rip - 1, 0) == 0xCC);
    CHECK(regs.cs == 0x33 && regs.ss == 0x2B);
    CHECK(regs.orig_rax == ~0UL && regs.fs_base);
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.rip), 0) == (long)regs.rip);
    FAILS(ptrace(PTRACE_PEEKUSER, pid, 3, 0), EIO);
    FAILS(ptrace(PTRACE_PEEKUSER, pid, 928, 0), EIO);
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, u_debugreg[6]), 0) == 0xFFFF0FF0);
    CHECK(!ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.r15), 99));
    CHECK(!ptrace(PTRACE_GETREGS, pid, 0, &again) && again.r15 == 99);

    struct iovec iov = { &again, sizeof(again) + 0 };
    memset(&again, 0, sizeof(again));
    CHECK(!ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &iov) && iov.iov_len == sizeof(again) && again.rip == regs.rip);
    iov.iov_len = 16;
    CHECK(!ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &iov) && iov.iov_len == 16);
    iov.iov_len = 15;
    FAILS(ptrace(PTRACE_GETREGSET, pid, NT_PRSTATUS, &iov), EINVAL);
    FAILS(ptrace(PTRACE_GETREGSET, pid, 0x7777, &iov), EINVAL);

    struct user_fpregs_struct fp;
    CHECK(!ptrace(PTRACE_GETFPREGS, pid, 0, &fp) && (fp.mxcsr & 0xFFFF) == 0x1F80);
    fp.xmm_space[0] = 0x1234;
    CHECK(!ptrace(PTRACE_SETFPREGS, pid, 0, &fp));
    fp.xmm_space[0] = 0;
    CHECK(!ptrace(PTRACE_GETFPREGS, pid, 0, &fp) && fp.xmm_space[0] == 0x1234);

    // Stops on a breakpoint and changes the arguments, like a debugger
    long code = ptrace(PTRACE_PEEKTEXT, pid, (void*)add, 0);
    CHECK(!ptrace(PTRACE_POKETEXT, pid, (void*)add, (code & ~0xFFL) | 0xCC));
    CHECK(!ptrace(PTRACE_SETREGS, pid, 0, &regs));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &regs);
    CHECK(regs.rip == (unsigned long)add + 1 && regs.rdi == 4 && regs.rsi == 5);
    ptrace(PTRACE_POKETEXT, pid, (void*)add, code);
    regs.rip--;
    regs.rdi = 10;
    CHECK(!ptrace(PTRACE_SETREGS, pid, 0, &regs));

    // Over the first instruction
    CHECK(!ptrace(PTRACE_SINGLESTEP, pid, 0, 0));
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    siginfo_t info;
    CHECK(!ptrace(PTRACE_GETSIGINFO, pid, 0, &info) && info.si_code == TRAP_TRACE);
    ptrace(PTRACE_GETREGS, pid, 0, &again);
    CHECK(again.rip > regs.rip && again.rip < regs.rip + 16 && !(again.eflags & 0x100));
    CHECK((unsigned long)info.si_addr == again.rip);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 35));
}

static void test_step(void) {
    // Steps over a system call and into a signal handler
    pid_t pid = TRACED(set_handler(SIGUSR1, handler, 0);
                       __asm__ volatile("int3; syscall; nop; nop" :: "a"(SYS_getpid) : "rcx", "r11");
                       __asm__ volatile("int3; nop"); _exit(got[SIGUSR1]));
    struct user_regs_struct regs, next;
    siginfo_t info;

    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &regs);
    ptrace(PTRACE_SINGLESTEP, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &next);
    CHECK(next.rip == regs.rip + 2 && next.rax == (unsigned long)pid);
    CHECK(!ptrace(PTRACE_GETSIGINFO, pid, 0, &info) && info.si_code == TRAP_BRKPT);
    ptrace(PTRACE_SINGLESTEP, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &next);
    CHECK(next.rip == regs.rip + 3);
    ptrace(PTRACE_SINGLESTEP, pid, 0, SIGUSR1);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &next);
    CHECK(next.rip == (unsigned long)handler && next.rdi == SIGUSR1);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_GETREGS, pid, 0, &next);
    CHECK(!(next.eflags & 0x100));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 1));

    // Many steps
    pid = TRACED(for (volatile int i = 0; i < 20; i++) { } _exit(3));
    int steps = 0, status;
    for (;;) {
        ptrace(PTRACE_SINGLESTEP, pid, 0, 0);
        status = wait_for(pid);
        if (!STOPPED(status, SIGTRAP)) break;
        steps++;
    }
    CHECK(EXITED(status, 3) && steps > 60);
}

static void test_syscalls(void) {
    pid_t pid = TRACED(long r = syscall(SYS_getppid, 11, 12, 13, 14, 15, 16); if (r != 777) _exit(1);
                       r = syscall(SYS_close, 1000); if (r != -1 || errno != EBADF) _exit(2);
                       errno = 0; r = syscall(SYS_getpid); _exit(r == -1 && errno == EPERM ? 9 : 3));
    struct __ptrace_syscall_info info;
    unsigned long message;

    CHECK(!ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESYSGOOD));
    FAILS(ptrace(PTRACE_SETOPTIONS, pid, 0, 0x10000000), EINVAL);
    CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) == 24 && info.op == PTRACE_SYSCALL_INFO_NONE);

    // raise() may still have system calls to make
    int status;
    for (int i = 0; i < 20; i++) {
        ptrace(PTRACE_SYSCALL, pid, 0, 0);
        status = wait_for(pid);
        CHECK(STOPPED(status, SIGTRAP | 0x80));
        CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) > 24);
        if (info.op == PTRACE_SYSCALL_INFO_ENTRY && info.entry.nr == SYS_getppid) break;
    }
    CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) == 80 && info.arch == 0xC000003E);
    CHECK(info.entry.args[0] == 11 && info.entry.args[3] == 14 && info.entry.args[5] == 16);
    CHECK(!ptrace(PTRACE_GETEVENTMSG, pid, 0, &message) && message == PTRACE_EVENTMSG_SYSCALL_ENTRY);
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.orig_rax), 0) == SYS_getppid);
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.rax), 0) == -ENOSYS);

    // Changes the result
    ptrace(PTRACE_SYSCALL, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP | 0x80));
    CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) == 33);
    CHECK(info.op == PTRACE_SYSCALL_INFO_EXIT && info.exit.rval == getpid() && !info.exit.is_error);
    ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.rax), 777);

    ptrace(PTRACE_SYSCALL, pid, 0, 0);
    wait_for(pid);
    ptrace(PTRACE_SYSCALL, pid, 0, 0);
    wait_for(pid);
    CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, pid, sizeof(info), &info) == 33 && info.exit.is_error);
    CHECK(info.exit.rval == -EBADF);

    // Skips the next one
    ptrace(PTRACE_SYSCALL, pid, 0, 0);
    wait_for(pid);
    ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.orig_rax), -1L);
    ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.rax), (long)-EPERM);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 9));

    // The tracer carries out system calls itself
    pid = TRACED(_exit(syscall(SYS_exit_group, 1) == 55 ? 4 : 5));
    for (int i = 0; i < 20; i++) {
        ptrace(PTRACE_SYSCALL, pid, 0, 0);
        wait_for(pid);
        if (ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.orig_rax), 0) == SYS_exit_group) break;
        ptrace(PTRACE_SYSCALL, pid, 0, 0);
        wait_for(pid);
    }
    ptrace(PTRACE_KILL, pid, 0, 0);
    CHECK(KILLED(wait_for(pid), SIGKILL));

    pid = TRACED(__asm__ volatile("int3"); _exit(syscall(SYS_exit_group, 1) == 55 ? 4 : 5));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_SYSEMU, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    ptrace(PTRACE_POKEUSER, pid, offsetof(struct user, regs.rax), 55);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 4));
}

static void* nothing(void* arg) { return arg; }

static void test_events(void) {
    unsigned long message;
    long options = PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC |
                   PTRACE_O_TRACEVFORKDONE | PTRACE_O_TRACEEXIT;
    pid_t pid = TRACED(pid_t c = fork(); if (!c) _exit(1); int s; waitpid(c, &s, 0); _exit(WEXITSTATUS(s) + 1));

    CHECK(!ptrace(PTRACE_SETOPTIONS, pid, 0, options));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_FORK));
    CHECK(!ptrace(PTRACE_GETEVENTMSG, pid, 0, &message));
    pid_t child = message;
    CHECK(STOPPED(wait_for(child), SIGSTOP));       // traced from its start
    ptrace(PTRACE_CONT, pid, 0, 0);
    ptrace(PTRACE_CONT, child, 0, 0);
    CHECK(EVENT(wait_for(child), PTRACE_EVENT_EXIT));
    CHECK(!ptrace(PTRACE_GETEVENTMSG, child, 0, &message) && message == 1 << 8);
    ptrace(PTRACE_CONT, child, 0, 0);
    CHECK(EXITED(wait_for(child), 1));              // first the tracer, then the parent
    CHECK(STOPPED(wait_for(pid), SIGCHLD));
    ptrace(PTRACE_CONT, pid, 0, SIGCHLD);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_EXIT));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 2));

    // exec without options is a SIGTRAP
    pid = TRACED(execl(self, self, "--exit", NULL));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGTRAP));
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.rax), 0) == 0);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 21));

    pid = TRACED(pid_t c = vfork(); if (!c) { execl(self, self, "--exit", NULL); _exit(1); } waitpid(c, 0, 0));
    ptrace(PTRACE_SETOPTIONS, pid, 0, options & ~PTRACE_O_TRACEEXIT);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_VFORK));
    ptrace(PTRACE_GETEVENTMSG, pid, 0, &message);
    child = message;
    CHECK(STOPPED(wait_for(child), SIGSTOP));
    ptrace(PTRACE_CONT, pid, 0, 0);
    ptrace(PTRACE_CONT, child, 0, 0);
    CHECK(EVENT(wait_for(child), PTRACE_EVENT_EXEC));
    CHECK(!ptrace(PTRACE_GETEVENTMSG, child, 0, &message) && message == (unsigned long)child);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_VFORK_DONE));
    ptrace(PTRACE_CONT, child, 0, 0);
    CHECK(EXITED(wait_for(child), 21));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGCHLD));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EXITED(wait_for(pid), 0));

    // Threads
    pid = TRACED(pthread_t t; pthread_create(&t, NULL, nothing, NULL); pthread_join(t, NULL); _exit(6));
    ptrace(PTRACE_SETOPTIONS, pid, 0, options & ~PTRACE_O_TRACEEXIT);
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_CLONE));
    ptrace(PTRACE_GETEVENTMSG, pid, 0, &message);
    child = message;
    CHECK(STOPPED(wait_for(child), SIGSTOP));
    ptrace(PTRACE_CONT, pid, 0, 0);
    ptrace(PTRACE_CONT, child, 0, 0);
    CHECK(WIFEXITED(wait_for(child)));             // its own code or that of the process
    CHECK(EXITED(wait_for(pid), 6));

    // A child of the traced process is hidden from its parent until the tracer
    // has seen its end; the tracer dies with EXITKILL
    int p[2];
    char c;
    pipe(p);
    int status = CHILD(
        pid_t t = TRACED(close(p[0]); write(p[1], "x", 1); pause());
        ptrace(PTRACE_SETOPTIONS, t, 0, PTRACE_O_EXITKILL);
        ptrace(PTRACE_CONT, t, 0, 0);
        read(p[0], &c, 1));
    CHECK(EXITED(status, 0));
    close(p[1]);
    CHECK(read(p[0], &c, 1) == 0);
    close(p[0]);
}

// Waits until a process sleeps, which can take long on a single busy CPU
static void wait_asleep(pid_t pid) {
    char path[32], state = 0;

    sprintf(path, "/proc/%d/stat", pid);
    for (int i = 0; i < 1000 && state != 'S'; i++) {
        FILE* f = fopen(path, "r");
        if (f) { fscanf(f, "%*d (%*[^)]) %c", &state); fclose(f); }
        if (state != 'S') sleep_ms(2);
    }
}

static void test_attach(void) {
    int p[2], q[2], status;
    char c;

    pipe(p);
    pipe(q);
    pid_t pid = fork();
    if (!pid) { set_handler(SIGUSR1, handler, SA_RESTART); write(p[1], "r", 1); _exit(read(q[0], &c, 1) == 1 ? c : 100); }
    read(p[0], &c, 1);
    wait_asleep(pid);
    CHECK(!ptrace(PTRACE_ATTACH, pid, 0, 0));
    CHECK(STOPPED(wait_for(pid), SIGSTOP));
    CHECK(ptrace(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.orig_rax), 0) == SYS_read);
    FAILS(ptrace(PTRACE_INTERRUPT, pid, 0, 0), EIO);
    CHECK(!ptrace(PTRACE_DETACH, pid, 0, SIGUSR1));
    CHECK(waitpid(pid, &status, WNOHANG | WUNTRACED) == 0);

    // The interrupted read goes on
    CHECK(!ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESYSGOOD));
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    CHECK(!ptrace(PTRACE_INTERRUPT, pid, 0, 0));
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_STOP));
    CHECK(!ptrace(PTRACE_CONT, pid, 0, 0));

    // A stop of the whole process, which SIGCONT ends while listening
    kill(pid, SIGSTOP);
    CHECK(STOPPED(wait_for(pid), SIGSTOP));
    CHECK(!ptrace(PTRACE_CONT, pid, 0, SIGSTOP));
    status = wait_for(pid);
    CHECK(status >> 8 == (SIGSTOP | PTRACE_EVENT_STOP << 8));
    CHECK(!ptrace(PTRACE_LISTEN, pid, 0, 0));
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    FAILS(ptrace(PTRACE_CONT, pid, 0, 0), ESRCH);
    kill(pid, SIGCONT);
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_STOP));
    ptrace(PTRACE_CONT, pid, 0, 0);
    CHECK(STOPPED(wait_for(pid), SIGCONT));
    ptrace(PTRACE_CONT, pid, 0, SIGCONT);
    write(q[1], "A", 1);
    CHECK(EXITED(wait_for(pid), 'A'));

    // Attaching to a stopped process, and leaving it stopped
    pid = fork();
    if (!pid) { pause(); _exit(0); }
    kill(pid, SIGSTOP);
    CHECK(waitpid(pid, &status, WUNTRACED) == pid && STOPPED(status, SIGSTOP));
    CHECK(!ptrace(PTRACE_SEIZE, pid, 0, 0));
    status = wait_for(pid);
    CHECK(status >> 8 == (SIGSTOP | PTRACE_EVENT_STOP << 8));
    CHECK(!ptrace(PTRACE_DETACH, pid, 0, 0));
    sleep_ms(5);
    kill(pid, SIGCONT);
    CHECK(waitpid(pid, &status, WCONTINUED) == pid && WIFCONTINUED(status));
    kill(pid, SIGKILL);
    CHECK(KILLED(wait_for(pid), SIGKILL));

    // A process of another parent, whose own wait still works
    int r[2];
    pipe(r);
    pid = fork();
    if (!pid) {
        pid_t t = fork();
        if (!t) { char d; read(q[0], &d, 1); _exit(12); }
        write(r[1], &t, sizeof(t));
        int s;
        _exit(waitpid(t, &s, 0) == t && EXITED(s, 12) ? 13 : 14);
    }
    pid_t t;
    CHECK(read(r[0], &t, sizeof(t)) == sizeof(t));
    CHECK(!ptrace(PTRACE_SEIZE, t, 0, 0));
    write(q[1], "B", 1);
    sleep_ms(5);
    CHECK(waitpid(pid, &status, WNOHANG) == 0);     // the parent has to wait for us
    CHECK(EXITED(wait_for(t), 12));
    CHECK(EXITED(wait_for(pid), 13));
    FAILS(ptrace(PTRACE_SEIZE, getpid(), 0, 0), EPERM);
    FAILS(ptrace(PTRACE_SEIZE, 99999999, 0, 0), ESRCH);
    for (int i = 0; i < 2; i++) { close(p[i]); close(q[i]); close(r[i]); }
}

static int spin_go;
static int spin_out;
static void* spin(void* arg) {
    pid_t tid = gettid();
    write(spin_out, &tid, sizeof(tid));
    while (!__atomic_load_n(&spin_go, __ATOMIC_RELAXED)) { }
    return arg;
}

// What ends a wait early must not show in its result, even if there is a stop
// at the end of the system call as well
static void test_restart(void) {
    int p[2];
    char c;

    pipe(p);
    pid_t pid = fork();
    if (!pid) {
        struct timespec t = { 0, 600000000 };
        int word = 1;

        write(p[1], "r", 1);
        for (int i = 0; i < 2; i++) {
            long result = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &t, NULL, 0);
            if (result != -1 || errno != ETIMEDOUT) _exit(1 + i);
        }
        _exit(23);
    }
    read(p[0], &c, 1);
    wait_asleep(pid);

    // Let it go right at the end of the call
    CHECK(!ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESYSGOOD));
    CHECK(!ptrace(PTRACE_INTERRUPT, pid, 0, 0));
    CHECK(EVENT(wait_for(pid), PTRACE_EVENT_STOP));
    CHECK(!ptrace(PTRACE_SYSCALL, pid, 0, 0));
    CHECK(STOPPED(wait_for(pid), SIGTRAP | 0x80)); // restart_syscall()
    CHECK(!ptrace(PTRACE_SYSCALL, pid, 0, 0));
    wait_asleep(pid);
    CHECK(waitpid(pid, NULL, WNOHANG) == 0); // it does wait
    CHECK(!ptrace(PTRACE_INTERRUPT, pid, 0, 0));
    CHECK(STOPPED(wait_for(pid), SIGTRAP | 0x80));
    CHECK(!ptrace(PTRACE_DETACH, pid, 0, 0));
    CHECK(EXITED(wait_for(pid), 23));
    close(p[0]); close(p[1]);
}

static void test_threads(void) {
    // Stops all threads of a busy process, again and again
    int p[2];
    pid_t tids[4] = { 0 };

    pipe(p);
    pid_t pid = fork();
    if (!pid) {
        pthread_t t[3];
        spin_out = p[1];
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, spin, NULL);
        spin(NULL);
        for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
        _exit(17);
    }
    for (int i = 0; i < 4; i++) CHECK(read(p[0], &tids[i], sizeof(tids[i])) == sizeof(tids[i]));
    int attached = 0;
    for (int i = 0; i < 4; i++) attached += !ptrace(PTRACE_SEIZE, tids[i], 0, 0);
    CHECK(attached == 4);
    if (attached == 4) {
        for (int round = 0; round < 50; round++) {
            for (int i = 0; i < 4; i++) ptrace(PTRACE_INTERRUPT, tids[i], 0, 0);
            for (int i = 0; i < 4; i++) {
                int status = wait_for(tids[i]);
                if (!EVENT(status, PTRACE_EVENT_STOP)) CHECK(!"unexpected stop");
            }
            for (int i = 0; i < 4; i++) ptrace(PTRACE_CONT, tids[i], 0, 0);
        }
        ptrace(PTRACE_INTERRUPT, pid, 0, 0);
        wait_for(pid);
        CHECK(!ptrace(PTRACE_POKEDATA, pid, &spin_go, 1L));
        ptrace(PTRACE_CONT, pid, 0, 0);
        for (int i = 0; i < 4; i++) if (tids[i] != pid) CHECK(WIFEXITED(wait_for(tids[i])));
    }
    CHECK(EXITED(wait_for(pid), 17));
    close(p[0]); close(p[1]);
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "signals", test_signals }, { "memory", test_memory }, { "registers", test_registers }, { "step", test_step },
        { "syscalls", test_syscalls }, { "events", test_events }, { "attach", test_attach }, { "restart", test_restart },
        { "threads", test_threads },
    };

    if (argc > 1 && !strcmp(argv[1], "--exit")) return 21;

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
