#ifndef _SYSCALL_H
#define _SYSCALL_H

#include <nucleus/kernel.h>
#include <nucleus/unistd.h>

typedef i64 (*syscall_fn_t)(u64, u64, u64, u64, u64, u64);

struct syscall_define {
    u64 nr;
    cstr name;
    syscall_fn_t fn;
};

// Collected by linker.ld between __syscall_defines_start and _end
#define SYSCALL_REGISTER(sname)                                         \
    __attribute__((used, aligned(8), section(".syscall_defines")))      \
    static struct syscall_define __syscall_define_##sname = {           \
        __NR_##sname, #sname, __se_sys_##sname                          \
    }

// SYSCALL_DEFINE3(read, int, fd, void*, buf, usize, count) { ... }
// defines and registers a system call by the name used in <nucleus/unistd.h>.
// Arguments are converted from the registers to the declared types. Pointers
// come from the user program: only use them with <nucleus/uaccess.h>.
#define SYSCALL_WRAP(sname, params, args)                               \
    static i64 __do_sys_##sname params;                                 \
    static i64 __se_sys_##sname(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) { \
        (void)a, (void)b, (void)c, (void)d, (void)e, (void)f;           \
        return __do_sys_##sname args;                                   \
    }                                                                   \
    SYSCALL_REGISTER(sname);                                            \
    static i64 __do_sys_##sname params

#define SYSCALL_DEFINE0(sname) SYSCALL_WRAP(sname, (void), ())
#define SYSCALL_DEFINE1(sname, t1, a1) \
    SYSCALL_WRAP(sname, (t1 a1), ((t1)a))
#define SYSCALL_DEFINE2(sname, t1, a1, t2, a2) \
    SYSCALL_WRAP(sname, (t1 a1, t2 a2), ((t1)a, (t2)b))
#define SYSCALL_DEFINE3(sname, t1, a1, t2, a2, t3, a3) \
    SYSCALL_WRAP(sname, (t1 a1, t2 a2, t3 a3), ((t1)a, (t2)b, (t3)c))
#define SYSCALL_DEFINE4(sname, t1, a1, t2, a2, t3, a3, t4, a4) \
    SYSCALL_WRAP(sname, (t1 a1, t2 a2, t3 a3, t4 a4), ((t1)a, (t2)b, (t3)c, (t4)d))
#define SYSCALL_DEFINE5(sname, t1, a1, t2, a2, t3, a3, t4, a4, t5, a5) \
    SYSCALL_WRAP(sname, (t1 a1, t2 a2, t3 a3, t4 a4, t5 a5), \
                 ((t1)a, (t2)b, (t3)c, (t4)d, (t5)e))
#define SYSCALL_DEFINE6(sname, t1, a1, t2, a2, t3, a3, t4, a4, t5, a5, t6, a6) \
    SYSCALL_WRAP(sname, (t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6), \
                 ((t1)a, (t2)b, (t3)c, (t4)d, (t5)e, (t6)f))

void syscall_init(void);
i64 syscall_dispatch(u32 nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f);

// personality()
#define ADDR_NO_RANDOMIZE 0x0040000

// The names that uname() reports
#define UTS_LENGTH 64

enum uts_name { UTS_SYSNAME, UTS_NODENAME, UTS_RELEASE, UTS_VERSION, UTS_DOMAINNAME };

void uts_get(enum uts_name which, char out[UTS_LENGTH + 1]);
void uts_set(enum uts_name which, cstr name, usize length);
struct uts_namespace;
void uts_copy_names(struct uts_namespace* from, struct uts_namespace* to);

// Kernel time formats of the ABI
struct timespec {
    i64 tv_sec;
    i64 tv_nsec;
};

struct timeval {
    i64 tv_sec;
    i64 tv_usec;
};

struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    i64 ru_maxrss;
    i64 ru_ixrss;
    i64 ru_idrss;
    i64 ru_isrss;
    i64 ru_minflt;
    i64 ru_majflt;
    i64 ru_nswap;
    i64 ru_inblock;
    i64 ru_oublock;
    i64 ru_msgsnd;
    i64 ru_msgrcv;
    i64 ru_nsignals;
    i64 ru_nvcsw;
    i64 ru_nivcsw;
};

// Copies one in the format that the system call has. 32-bit programs have two of them.
int copy_timespec_from_user(struct timespec* to, const struct timespec* user);

// The one behind another in user memory
struct timespec* next_timespec(const struct timespec* user);

// Read a timespec: 0, -EFAULT or -EINVAL if it is negative or malformed
int get_timespec_ns(const struct timespec* user, u64* ns);
int put_timespec_ns(struct timespec* user, u64 ns);
struct timeval ns_to_timeval(u64 ns);

#endif // _SYSCALL_H
