#ifndef _IA32_H
#define _IA32_H

#include <nucleus/kernel.h>
#include <nucleus/proc/sched.h>

// Structures of the i386 ABI, where long and pointers have 4 bytes and u64 is
// only aligned to 4

struct timeval32 {
    i32 tv_sec, tv_usec;
};

typedef struct {
    i32 si_signo;
    i32 si_errno;
    i32 si_code;

    union {
        struct {
            i32 pid;                // the timer's number for SI_TIMER
            u32 uid;                // the overrun

            union {
                u32 value;

                struct {
                    i32 status, utime, stime;
                };
            };
        };

        u32 addr;

        struct {
            u32 call_addr;
            i32 syscall;
            u32 arch;
        };

        u8 fill[116];
    };
} siginfo32_t;

_Static_assert(sizeof(siginfo32_t) == 128, "bad siginfo layout");

void siginfo_to_ia32(siginfo32_t* to, const siginfo_t* from);
void siginfo_from_ia32(siginfo_t* to, const siginfo32_t* from);

// set_thread_area()
struct user_desc {
    u32 entry_number;               // of the GDT, or -1 for any that is free
    u32 base_addr;
    u32 limit;
    u32 seg_32bit : 1;
    u32 contents : 2;
    u32 read_exec_only : 1;
    u32 limit_in_pages : 1;
    u32 seg_not_present : 1;
    u32 useable : 1;
    u32 lm : 1;
};

_Static_assert(sizeof(struct user_desc) == 16, "bad descriptor layout");

i64 ia32_set_thread_area(struct user_desc* user);
i64 ia32_get_thread_area(struct user_desc* user);

i64 ia32_sigreturn(void);
i64 ia32_rt_sigreturn(void);

// Memory below the stack of the program, where a system call can put a structure
// for the native one that it calls. Gone when the program goes on.
void* ia32_scratch(usize size);

#endif // _IA32_H
