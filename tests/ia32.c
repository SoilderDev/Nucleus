// 32-bit system calls and segments. Built for both: a 32-bit program tests the numbers and
// structures that its C library no longer uses, and a 64-bit one changes to 32-bit code by
// itself, as Wine does.
#include "check.h"
#include <asm/ldt.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <sys/uio.h>

typedef unsigned u32;
typedef unsigned short u16;
typedef unsigned long long u64;

static struct user_desc area(void* base, int number) {
    return (struct user_desc) { .entry_number = number, .base_addr = (unsigned long)base, .limit = 0xFFFFF,
                                .seg_32bit = 1, .limit_in_pages = 1, .useable = 1 };
}

#ifdef __i386__

long call(int nr, ...);
__asm__(".text; .globl call; call: push %ebx; push %esi; push %edi; push %ebp;"
        "mov 20(%esp), %eax; mov 24(%esp), %ebx; mov 28(%esp), %ecx; mov 32(%esp), %edx; mov 36(%esp), %esi;"
        "mov 40(%esp), %edi; mov 44(%esp), %ebp; int $0x80; pop %ebp; pop %edi; pop %esi; pop %ebx; ret");

#define PAD 0x5A5A5A5A

struct old_stat { u32 dev, ino; u16 mode, nlink, uid, gid; u32 rdev, size, blksize, blocks, times[6], unused[2], after; };
struct __attribute__((packed)) new_stat {
    u64 dev; u32 pad0, short_ino, mode, nlink, uid, gid; u64 rdev; u32 pad1; long long size; u32 blksize; u64 blocks;
    u32 times[6]; u64 ino; u32 after;
};
struct __attribute__((packed)) new_statfs {
    u32 type, bsize; u64 blocks, bfree, bavail, files, ffree; u32 fsid[2], namelen, frsize, flags, spare[4], after;
};

static void test_files(void) {
    char path[128];
    struct stat st;
    struct old_stat o = { .after = PAD };
    struct new_stat n = { .after = PAD };
    struct new_statfs f = { .after = PAD };
    u32 small[17];
    struct statfs sf;
    long long at = -1;

    snprintf(path, sizeof(path), "%s/file", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_LARGEFILE, 0640);
    CHECK(write(fd, "hello world", 11) == 11 && !fstat(fd, &st));
    for (int i = 0; i < 3; i++) {
        long arg = i == 2 ? fd : (long)path;
        o.after = n.after = PAD;
        CHECK(!call(106 + i, arg, &o) && o.after == PAD && o.size == 11 && o.ino == st.st_ino && o.mode == st.st_mode);
        CHECK(o.nlink == 1 && o.times[2] == st.st_mtime && o.blksize == st.st_blksize);
        CHECK(!call(195 + i, arg, &n) && n.after == PAD && n.size == 11 && n.ino == st.st_ino && n.mode == st.st_mode);
        CHECK(n.uid == getuid() && n.dev == st.st_dev && n.blocks == st.st_blocks && n.times[2] == st.st_mtime);
    }
    CHECK(!call(300, AT_FDCWD, path, &n, 0) && n.size == 11);
    CHECK(call(300, AT_FDCWD, "/none/none", &n, 0) == -ENOENT && call(195, path, 1) == -EFAULT);

    small[16] = PAD;
    CHECK(!statfs(path, &sf) && !call(268, path, 84, &f) && f.after == PAD && f.type == sf.f_type);
    CHECK(f.blocks == sf.f_blocks && f.namelen == sf.f_namelen && f.bsize == sf.f_bsize);
    CHECK(call(268, path, 80, &f) == -EINVAL && !call(269, fd, 84, &f) && f.files == sf.f_files);
    long result = call(99, path, small);
    CHECK(small[16] == PAD && (result == -EOVERFLOW || (!result && small[0] == sf.f_type && small[1] == sf.f_bsize)));

    // Offsets with 64 bits in two registers
    CHECK(!call(140, fd, 1, 5, &at, SEEK_SET) && at == 0x100000005LL);
    CHECK(call(19, fd, -1, SEEK_CUR) == -EOVERFLOW || call(140, fd, 0, 0, &at, SEEK_CUR) == 0);
    CHECK(call(19, fd, 6, SEEK_SET) == 6 && call(19, fd, -2, SEEK_END) == 9);
    // The file system in memory of Nucleus does not have files that large
    long huge = call(194, fd, 0, 1);
    if (huge != -EFBIG) {
        CHECK(!huge && !call(197, fd, &n) && n.size == 0x100000000LL);
        CHECK(call(108, fd, &o) == -EOVERFLOW);
        CHECK(call(181, fd, "far", 3, 0xFFFFFFF0, 0) == 3 && call(180, fd, path + 100, 3, 0xFFFFFFF0, 0) == 3);
        CHECK(!memcmp(path + 100, "far", 3));
        struct iovec v = { path + 100, 4 };
        CHECK(call(333, fd, &v, 1, 0xFFFFFFEF, 0) == 4 && !memcmp(path + 101, "far", 3));
    }
    CHECK(!call(193, path, 11, 0) && !fstat(fd, &st) && st.st_size == 11);
    CHECK(!call(93, fd, 12) && !call(92, path, 11));

    // sendfile() with both kinds of offsets
    int p[2], pos = 6;
    char buf[16];
    at = 6;
    pipe(p);
    CHECK(call(187, p[1], fd, &pos, 5) == 5 && pos == 11 && read(p[0], buf, 16) == 5 && !memcmp(buf, "world", 5));
    CHECK(call(239, p[1], fd, &at, 5) == 5 && at == 11 && read(p[0], buf, 16) == 5);
    close(p[0]), close(p[1]), close(fd);

    CHECK(call(17) == -ENOSYS && call(222) == -ENOSYS && call(100000) == -ENOSYS);
    CHECK(call(13, &pos) == pos && pos > 0);
}

struct __attribute__((packed)) lock64 { short type, whence; long long start, len; int pid; };
struct lock32 { short type, whence; int start, len, pid; };

static void test_locks(void) {
    char path[128];
    snprintf(path, sizeof(path), "%s/lock", dir);
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    struct lock64 big = { F_WRLCK, SEEK_SET, 0x200000000LL, 10, 0 };
    struct lock32 small = { F_WRLCK, SEEK_SET, 100, 10, 0 };
    CHECK(!call(221, fd, 13, &big) && !call(55, fd, 6, &small));
    CHECK(EXITED(CHILD({
        struct lock64 b = { F_WRLCK, SEEK_SET, 0, 0, 0 };
        struct lock32 s = { F_RDLCK, SEEK_SET, 105, 1, 0 };
        CHECK(!call(55, fd, 5, &s) && s.type == F_WRLCK && s.start == 100 && s.len == 10 && s.pid == getppid());
        b.start = 0x200000005LL;
        CHECK(!call(221, fd, 12, &b) && b.type == F_WRLCK && b.start == 0x200000000LL && b.len == 10);
        CHECK(call(221, fd, 13, &b) == -EAGAIN);
        // Its start does not fit
        s = (struct lock32) { F_RDLCK, SEEK_SET, 111, 0, 0 };
        CHECK(call(55, fd, 5, &s) == -EOVERFLOW);
    }), 0));
    close(fd);
}

static void test_memory(void) {
    u32 args[6] = { 0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 };
    char* p = (void*)call(90, args);
    CHECK((unsigned long)p < -4096UL && !((unsigned long)p % 4096));
    p[8191] = 1;
    CHECK(!munmap(p, 8192));
    args[5] = 5;
    CHECK(call(90, args) == -EINVAL);

    // The offset is in pages
    int fd = memfd_create("pages", 0);
    ftruncate(fd, 8192);
    pwrite(fd, "second", 6, 4096);
    p = (void*)call(192, 0, 4096, PROT_READ, MAP_SHARED, fd, 1);
    CHECK((unsigned long)p < -4096UL && !memcmp(p, "second", 6));
    close(fd);

    // Nearly all of the 4 GiB can be used, but nothing behind them
    size_t total = 0;
    CHECK(EXITED(CHILD({
        while (mmap(NULL, 64 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != MAP_FAILED) total++;
        CHECK(errno == ENOMEM && total > 48 && total < 64);
    }), 0));
    CHECK((unsigned long)&fd > 0xF0000000);
    CHECK(call(192, 0xFFFFF000, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == -ENOMEM);
}

static void test_values(void) {
    u32 v[20], limit[3] = { 0, 0, PAD };
    struct rlimit rl;
    int tv[3] = { 0, 0, PAD };
    memset(v, 0x5A, sizeof(v));
    CHECK(!getrlimit(RLIMIT_CORE, &rl) && !call(191, RLIMIT_CORE, limit) && limit[0] == rl.rlim_cur && limit[2] == PAD);
    CHECK(!call(76, RLIMIT_CPU, limit) && limit[1] == 0x7FFFFFFF);
    CHECK(!call(191, RLIMIT_CPU, limit) && limit[1] == 0xFFFFFFFF && !call(75, RLIMIT_CPU, limit));
    CHECK(!getrlimit(RLIMIT_CPU, &rl) && rl.rlim_max == RLIM_INFINITY);
    CHECK(!call(77, 0, v) && v[18] == PAD && v[1] < 1000000);
    memset(v, 0x5A, sizeof(v));
    CHECK(!call(116, v) && v[16] == PAD && v[4] && v[5] <= v[4] && (u64)v[4] * v[13] > 16 << 20);
    CHECK(!call(78, tv, 0) && tv[2] == PAD && tv[0] - time(NULL) <= 0 && tv[0] - time(NULL) > -5);
    v[4] = PAD;
    CHECK(call(43, v) > 0 && v[4] == PAD);
    CHECK(call(24) == (getuid() > 0xFFFF ? 65534 : getuid()) && !call(203, -1, -1) && !call(70, 0xFFFF, 0xFFFF));
    int ts[3] = { 0, 1000000, PAD };
    CHECK(!call(162, ts, NULL) && !call(265, CLOCK_MONOTONIC, ts) && ts[2] == PAD);
    long long ts64[3] = { 0, 1000000 | 0x7700000000LL, PAD };
    CHECK(!call(407, CLOCK_MONOTONIC, 0, ts64, NULL));      // the upper half does not count
    CHECK(!call(403, CLOCK_MONOTONIC, ts64) && ts64[0] - ts[0] >= 0 && ts64[0] - ts[0] < 5 && ts64[2] == PAD);
    u32 sel[5] = { 0, 0, 0, 0, (u32)tv };
    tv[0] = 0, tv[1] = 1000;
    CHECK(!call(82, sel) && !tv[0] && !tv[1]);
}

static volatile int signals;
static volatile u32 seen[4];

// Without SA_SIGINFO, the registers follow the number
static void old_handler(int sig, struct sigcontext sc) {
    signals++;
    seen[0] = sig, seen[1] = sc.ebx, seen[2] = sc.cs, seen[3] = sc.ds;
    ((volatile struct sigcontext*)&sc)->ebx ^= 0xFF;
    __asm__ volatile("pxor %%xmm5, %%xmm5; fninit" ::: "xmm5");
}

extern char old_restorer[];
__asm__(".text; .globl old_restorer; old_restorer: pop %eax; mov $119, %eax; int $0x80");

static void test_signals(void) {
    struct { void* handler; u32 mask, flags; void* restorer; } act = { old_handler, 1 << (SIGUSR2 - 1), 0x04000000, old_restorer }, old;
    CHECK(!call(67, SIGUSR1, &act, NULL) && !call(67, SIGUSR1, NULL, &old));
    CHECK(old.handler == act.handler && old.mask == act.mask && old.flags == act.flags && old.restorer == act.restorer);

    // The handler can change a register, and the FPU state is kept
    int bx = 0, result = 37;
    double out = 0, in = 1.5, back = 0;
    __asm__ volatile("fldl %4; movsd %4, %%xmm5; push %%ebx; mov %5, %%ebx; int $0x80; mov %%ebx, %%edx; pop %%ebx;"
                     "movsd %%xmm5, %1; fstpl %2; mov %%edx, %3"
                     : "+a"(result), "=m"(out), "=m"(back), "=m"(bx) : "m"(in), "S"(getpid()), "c"(SIGUSR1) : "memory", "xmm5", "edx");
    CHECK(!result && out == 1.5 && back == 1.5 && signals == 1 && bx == (getpid() ^ 0xFF));
    CHECK(seen[0] == SIGUSR1 && seen[1] == getpid() && seen[2] == 0x23 && seen[3] == 0x2B);

    u32 set = 1 << (SIGUSR1 - 1), was = 7, pending = 0;
    CHECK(!call(126, SIG_BLOCK, &set, &was) && !(was & set));
    raise(SIGUSR1);
    CHECK(!call(73, &pending) && pending == set && signals == 1);
    CHECK(call(72, 0, 0, 0) == -EINTR && signals == 2);
    CHECK(!call(126, SIG_SETMASK, &was, &set) && set == 1 << (SIGUSR1 - 1) && call(126, 9, &set, NULL) == -EINVAL);

    // A register context that cannot be restored
    CHECK(KILLED(CHILD({ __asm__("mov $0x1000, %esp; mov $119, %eax; int $0x80"); }), SIGSEGV));
    CHECK(KILLED(CHILD({ __asm__("mov $0x1000, %esp; mov $173, %eax; int $0x80"); }), SIGSEGV));
}

static __thread int in_thread = 7;
static volatile int clone_ok;
static int thread_data[4];

static int thread_main(void* arg) {
    int value;
    __asm__ volatile("mov %%gs:4, %0" : "=r"(value));
    clone_ok = value == 1234;
    call(1, 0);
    return 0;
}

static void test_segments(void) {
    int data[2] = { 111, 222 }, other[2] = { 333, 444 }, value;
    struct user_desc d = area(data, -1), got = { .entry_number = 12 };
    CHECK(!call(243, &d) && d.entry_number >= 12 && d.entry_number <= 14);
    u32 selector = d.entry_number * 8 + 3;
    __asm__ volatile("mov %1, %%fs; mov %%fs:4, %0" : "=r"(value) : "r"(selector));
    CHECK(value == 222);
    got.entry_number = d.entry_number;
    CHECK(!call(244, &got) && !memcmp(&got, &d, sizeof(d)));

    // It stays when others run, and a new base is used at once
    CHECK(EXITED(CHILD({ __asm__ volatile("mov %%fs:0, %0" : "=r"(value)); _exit(value == 111 ? 3 : 4); }), 3));
    for (int i = 0; i < 20; i++) sched_yield();
    sleep_ms(5);
    __asm__ volatile("mov %%fs:0, %0" : "=r"(value));
    CHECK(value == 111 && in_thread == 7);
    d = area(other, d.entry_number);
    CHECK(!call(243, &d));
    __asm__ volatile("mov %1, %%fs; mov %%fs:4, %0; mov %2, %%fs" : "=&r"(value) : "r"(selector), "r"(0));
    CHECK(value == 444);

    // No code, no 16-bit segments, no others
    struct user_desc bad = d;
    bad.contents = 2;
    CHECK(call(243, &bad) == -EINVAL);
    bad = d, bad.seg_32bit = 0;
    CHECK(call(243, &bad) == -EINVAL);
    bad = d, bad.entry_number = 3;
    CHECK(call(243, &bad) == -EINVAL && call(243, 1) == -EFAULT);
    // An empty one makes it free
    struct user_desc empty = { .entry_number = d.entry_number, .read_exec_only = 1, .seg_not_present = 1 };
    CHECK(!call(243, &empty));
    CHECK(KILLED(CHILD({ __asm__ volatile("mov %0, %%fs" :: "r"(selector)); }), SIGSEGV));

    // clone() for a thread with its own segment
    u16 gs;
    __asm__ volatile("mov %%gs, %0" : "=r"(gs));
    thread_data[1] = 1234;
    d = area(thread_data, gs / 8);
    char* stack = malloc(65536);
    int tid = clone(thread_main, stack + 65536, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SETTLS |
                    CLONE_SYSVSEM, NULL, NULL, &d);
    for (int i = 0; i < 200 && !clone_ok; i++) sleep_ms(5);
    CHECK(tid > 0 && clone_ok && in_thread == 7);
    sleep_ms(20);
}

static void test_sockets(void) {
    int fds[2], one = 1;
    u32 args[6] = { AF_UNIX, SOCK_STREAM, 0, (u32)fds };
    char buf[8];
    CHECK(!call(102, 8, args));
    u32 out[4] = { fds[0], (u32)"hey", 3, 0 }, in[4] = { fds[1], (u32)buf, 8, 0 };
    CHECK(call(102, 9, out) == 3 && call(102, 10, in) == 3 && !memcmp(buf, "hey", 3));
    CHECK(call(102, 0, args) == -EINVAL && call(102, 21, args) == -EINVAL);

    // Times in options have the size of the program's
    int tv[3] = { 0, 30000, PAD }, len = 12;
    CHECK(!call(366, fds[1], SOL_SOCKET, 20, tv, 8));
    tv[0] = tv[1] = 9;
    CHECK(!call(365, fds[1], SOL_SOCKET, 20, tv, &len) && len == 8 && !tv[0] && tv[1] >= 30000 && tv[1] < 50000 && tv[2] == PAD);
    long start = now_ms();
    CHECK(call(102, 10, in) == -EAGAIN && now_ms() - start >= 25);

    // Descriptors and credentials in control messages
    setsockopt(fds[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof(one));
    int pass = open("/dev/null", O_RDWR);
    char control[64] = { 0 };
    struct iovec v = { buf, 1 };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = CMSG_SPACE(4) };
    *CMSG_FIRSTHDR(&m) = (struct cmsghdr) { CMSG_LEN(4), SOL_SOCKET, SCM_RIGHTS };
    memcpy(CMSG_DATA(CMSG_FIRSTHDR(&m)), &pass, 4);
    CHECK(call(370, fds[0], &m, 0) == 1);
    memset(control, 0, sizeof(control));
    m.msg_controllen = sizeof(control);
    CHECK(call(372, fds[1], &m, 0) == 1 && m.msg_controllen == CMSG_SPACE(12) + CMSG_SPACE(4) && !m.msg_flags);
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    CHECK(c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(12) && *(int*)CMSG_DATA(c) == getpid());
    c = CMSG_NXTHDR(&m, c);
    CHECK(c && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(4) && *(int*)CMSG_DATA(c) > pass);
    close(fds[0]), close(fds[1]);

    // Requests for interfaces
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct { struct ifreq r; u32 after; } q = { .after = PAD };
    struct ifreq list[8];
    struct ifconf conf = { .ifc_len = sizeof(list), .ifc_req = list };
    strcpy(q.r.ifr_name, "lo");
    CHECK(sizeof(struct ifreq) == 32 && !ioctl(s, SIOCGIFFLAGS, &q) && q.r.ifr_flags & IFF_LOOPBACK && q.after == PAD);
    CHECK(!ioctl(s, SIOCGIFMTU, &q) && q.r.ifr_mtu >= 1500 && q.after == PAD);
    CHECK(!ioctl(s, SIOCGIFCONF, &conf) && !(conf.ifc_len % 32));
    int found = 0;
    for (int i = 0; i < conf.ifc_len / 32; i++)
        found |= !strcmp(list[i].ifr_name, "lo") && ((struct sockaddr_in*)&list[i].ifr_addr)->sin_addr.s_addr == htonl(0x7F000001);
    CHECK(found || !(q.r.ifr_flags & IFF_UP));
    close(s);
}

static void test_ipc(void) {
    u32 ds[23], address = 0;
    ds[21] = PAD;
    int id = call(117, 23, IPC_PRIVATE, 5000, 0600);
    CHECK(id >= 0 && !call(117, 21, id, 0, &address, 0) && address);
    *(int*)address = 42;
    CHECK(!call(117, 24, id, IPC_STAT | 0x100, 0, ds) && ds[21] == PAD && ds[1] == getuid() && ds[5] == 0600);
    CHECK(ds[9] == 5000 && ds[10] && !ds[11] && !ds[12] && ds[14] && ds[16] == getpid() && ds[18] == 1);
    CHECK(!call(396, id, IPC_RMID, 0) && !call(117, 22, 0, 0, 0, address));

    int sem = call(117, 2, IPC_PRIVATE, 2, 0600);
    u32 value = 5;
    struct { u16 num; short op, flags; } op = { 1, -6, 0 };
    int ts[2] = { 0, 20000000 };
    ds[16] = PAD;
    CHECK(sem >= 0 && !call(117, 3, sem, 1, 16, &value) && call(394, sem, 1, 12, 0) == 5);
    CHECK(call(117, 4, sem, 1, 0, &op, ts) == -EAGAIN);
    value = (u32)ds;
    CHECK(!call(117, 3, sem, 0, IPC_STAT | 0x100, &value) && ds[16] == PAD && ds[13] == 2 && ds[11] && ds[5] == 0600);
    CHECK(!call(394, sem, 0, IPC_RMID, 0));

    int queue = call(117, 13, IPC_PRIVATE, 0600);
    struct { int type; char text[8]; } message = { 3, "message" };
    ds[22] = PAD;
    CHECK(queue >= 0 && !call(117, 11, queue, 8, 0, &message));
    CHECK(!call(402, queue, IPC_STAT, ds) && ds[22] == PAD && ds[15] == 8 && ds[16] == 1 && ds[18] == getpid());
    memset(&message, 0, sizeof(message));
    struct { u32 pointer; int type; } pair = { (u32)&message, 3 };
    CHECK(call(117, 12, queue, 8, 0, &pair) == 8 && message.type == 3 && !strcmp(message.text, "message"));
    CHECK(!call(402, queue, IPC_RMID, 0));
}

static const struct test tests[] = {
    { "files", test_files }, { "locks", test_locks }, { "memory", test_memory }, { "values", test_values },
    { "signals", test_signals }, { "segments", test_segments }, { "sockets", test_sockets }, { "ipc", test_ipc },
};

#else

extern long enter32(void* function);
extern char wait32[], syscall32[], loop32[];
volatile int flag32;
char stack32[65536] __attribute__((aligned(16)));
long saved_rsp;

__asm__(".text; .globl enter32; enter32: push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15;"
        "mov %rsp, saved_rsp; mov $stack32 + 60000, %esp; sub $8, %rsp; movl $0x23, 4(%rsp); mov %edi, (%rsp); lretl;"
        "back64: mov saved_rsp, %rsp; pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx; ret;"
        ".code32;"
        // Loads the data segments and waits for the flag. Returns getpid().
        ".globl wait32; wait32: mov $0x2b, %eax; mov %eax, %ds; mov %eax, %es; mov $20, %eax; int $0x80; mov %eax, %ebx;"
        "1: cmpl $0, flag32; je 1b; mov %ebx, %eax; ljmp $0x33, $back64;"
        ".globl loop32; loop32: jmp loop32;"
        ".globl syscall32; syscall32: mov $20, %eax; syscall; ljmp $0x33, $back64;"
        ".code64");

static long int80(long nr, long b, long c, long d, long e, long f) {
    register long r12 __asm__("r12") = 0x1122334455667788;
    __asm__ volatile("int $0x80" : "+a"(nr), "+r"(r12) : "b"(b), "c"(c), "d"(d), "S"(e), "D"(f) : "memory", "r8", "r9", "r10", "r11");
    return r12 == 0x1122334455667788 ? nr : -1000;
}

static void test_int80(void) {
    CHECK(int80(20, 0, 0, 0, 0, 0) == getpid());
    CHECK(int80(20 | 0x700000000, 0, 0, 0, 0, 0) == getpid());
    CHECK(int80(6, 12345 | 0x700000000, 0, 0, 0, 0) == -EBADF);
    long p = int80(192, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    CHECK(p > 0 && p < 1L << 32);
    *(int*)p = 1;
}

static volatile int seen_cs, seen_ds, seen_ss;
static void see(int sig, siginfo_t* info, void* context) {
    ucontext_t* c = context;
    seen_cs = c->uc_mcontext.gregs[REG_CSGSFS] & 0xFFFF;
    seen_ss = (c->uc_mcontext.gregs[REG_CSGSFS] >> 48) & 0xFFFF;
    __asm__ volatile("mov %%ds, %0" : "=r"(seen_ds));
    flag32 = 1;
}

static void test_mode(void) {
    struct sigaction action = { .sa_sigaction = see, .sa_flags = SA_SIGINFO };
    struct itimerval it = { { 0, 0 }, { 0, 20000 } };
    // Long enough that others run meanwhile, with other segments
    pid_t other = fork();
    if (!other) for (;;) sched_yield();
    sigaction(SIGALRM, &action, NULL);
    for (int i = 0; i < 5; i++) {
        flag32 = seen_cs = 0;
        setitimer(ITIMER_REAL, &it, NULL);
        CHECK(enter32(wait32) == getpid() && seen_cs == 0x23 && seen_ss == 0x2B && seen_ds == 0x2B);
    }
    kill(other, SIGKILL);
    waitpid(other, NULL, 0);

    signal(SIGALRM, SIG_DFL);
    // The kernel must survive it, whatever comes out. Only AMD has it, and Linux needs more.
    CHILD({ alarm(2); enter32(syscall32); });
    CHECK(KILLED(CHILD({ alarm(1); enter32(loop32); }), SIGALRM));
}

static int data[2] __attribute__((aligned(16))) = { 111, 222 };

static void test_segments(void) {
    struct user_desc d = area(data, -1);
    struct user_desc* low = (void*)int80(192, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    int value;
    unsigned long base;
    char* own = __builtin_thread_pointer();
    *low = d;
    CHECK(!int80(243, (long)low, 0, 0, 0, 0) && low->entry_number >= 12 && low->entry_number <= 14);
    int selector = low->entry_number * 8 + 3;
    __asm__ volatile("mov %1, %%gs; mov %%gs:4, %0" : "=r"(value) : "r"(selector));
    CHECK(value == 222);
    for (int i = 0; i < 20; i++) sched_yield();
    CHECK(EXITED(CHILD({ __asm__ volatile("mov %%gs:4, %0" : "=r"(value)); _exit(value == 222 ? 3 : 4); }), 3));
    sleep_ms(5);
    __asm__ volatile("mov %%gs:0, %0" : "=r"(value));
    CHECK(value == 111 && __builtin_thread_pointer() == own);
    // A base without a segment
    CHECK(!syscall(SYS_arch_prctl, 0x1001, data + 1) && !syscall(SYS_arch_prctl, 0x1004, &base) && base == (long)(data + 1));
    int now;
    __asm__ volatile("mov %%gs:0, %0; mov %%gs, %1" : "=r"(value), "=r"(now));
    CHECK(value == 222 && !now);
    sched_yield();
    __asm__ volatile("mov %%gs:0, %0" : "=r"(value));
    CHECK(value == 222);
}

static int bad_cs, bad_ss;
static void bad_segments(int sig, siginfo_t* info, void* context) {
    greg_t* r = &((ucontext_t*)context)->uc_mcontext.gregs[REG_CSGSFS];
    if (bad_cs) *r = (*r & ~0xFFFFL) | bad_cs;
    if (bad_ss) *r = (*r & ~(0xFFFFL << 48)) | (long)bad_ss << 48;
}

static volatile int recovered;
static void recover(int sig, siginfo_t* info, void* context) { recovered++; _exit(5); }

// The kernel has to notice that it cannot return with these
static void test_bad(void) {
    static const int values[] = { 0x1000 * 8 + 3, 0x10, 0x13, 0x18, 0x1B, 0x43, 0x7B, 0x2F, 4 };
    for (int i = 0; i < 9 * 2; i++) {
        bad_cs = i < 9 ? values[i] : 0;
        bad_ss = i < 9 ? 0 : values[i - 9];
        if (bad_ss == 0x7B) continue;           // a segment that Linux has
        for (int with = 0; with < 2; with++) {
            int status = CHILD({
                char* alt = malloc(65536);
                sigaltstack(&(stack_t) { .ss_sp = alt, .ss_size = 65536 }, NULL);
                struct sigaction action = { .sa_sigaction = bad_segments, .sa_flags = SA_SIGINFO };
                sigaction(SIGUSR1, &action, NULL);
                action = (struct sigaction) { .sa_sigaction = recover, .sa_flags = SA_SIGINFO | SA_ONSTACK };
                if (with) { sigaction(SIGSEGV, &action, NULL); sigaction(SIGBUS, &action, NULL); }
                raise(SIGUSR1);
                _exit(6);
            });
            CHECK(with ? EXITED(status, 5) : KILLED(status, SIGSEGV) || KILLED(status, SIGBUS));
            if (failures) printf("cs %x ss %x status %x\n", bad_cs, bad_ss, status);
        }
    }
}

static const struct test tests[] = {
    { "int80", test_int80 }, { "mode", test_mode }, { "segments", test_segments }, { "bad", test_bad },
};

#endif

int main(int argc, char** argv) {
    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}
