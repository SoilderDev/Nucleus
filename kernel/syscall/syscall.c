#include <nucleus/stdio.h>
#include "internal.h"

extern const struct syscall_define __syscall_defines_start[];
extern const struct syscall_define __syscall_defines_end[];

static const struct syscall_define* syscall_table[NR_SYSCALLS];

void syscall_init(void) {
    usize count = 0;

    for (const struct syscall_define* def = __syscall_defines_start; def < __syscall_defines_end; def++) {
        if (def->nr >= NR_SYSCALLS || syscall_table[def->nr]) {
            pr_err("syscall: bad definition of %s\n", def->name);
            continue;
        }

        syscall_table[def->nr] = def;
        count++;
    }

    pr_notice("syscall: %llu system calls\n", (u64)count);
}

i64 syscall_dispatch(u32 nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    const struct syscall_define* def = nr < NR_SYSCALLS ? syscall_table[nr] : NULL;

#ifdef CONFIG_SYSCALL_TRACE
    if (def)
        debugf("%s[%d] %s(%llx, %llx, %llx, %llx, %llx, %llx)\n", current->comm, current->pid,
               def->name, a, b, c, d, e, f);
    else
        debugf("%s[%d] unknown system call %u\n", current->comm, current->pid, nr);
#endif

    i64 result = def ? def->fn(a, b, c, d, e, f) : -ENOSYS;

#ifdef CONFIG_SYSCALL_TRACE
    debugf("%s[%d] = %lld\n", current->comm, current->pid, result);
#endif

    return result;
}
