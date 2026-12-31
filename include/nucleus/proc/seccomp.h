#ifndef _SECCOMP_H
#define _SECCOMP_H

#include <nucleus/arch/idt.h>
#include <nucleus/kernel.h>

// Filters that decide which system calls a task may use. They stay for good, and go to its
// children. See seccomp(2).

#define SECCOMP_MODE_DISABLED 0
#define SECCOMP_MODE_STRICT   1
#define SECCOMP_MODE_FILTER   2

struct seccomp_filter;
struct task_struct;

struct seccomp {
    int mode;
    struct seccomp_filter* filter;  // the newest one, which leads to the others
};

void put_seccomp(struct task_struct* task);
void copy_seccomp(struct task_struct* task);        // from the current one; with tasklist_lock held
// Returns the number of the system call to run, or -1 to run none
i32 seccomp_enter(interrupt_frame_t* regs);
i64 prctl_set_seccomp(u64 mode, const void* filter);
u32 seccomp_filter_count(const struct task_struct* task);

#endif // _SECCOMP_H
