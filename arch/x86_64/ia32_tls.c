#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/process.h>
#include <nucleus/uaccess.h>
#include "ia32.h"

// Thread-local storage in 32-bit programs: segments with a base, as arch_prctl() does not
// exist for them

#ifdef CONFIG_IA32_EMULATION

#define DESC_ACCESSED (1ULL << 40)
#define DESC_WRITABLE (1ULL << 41)
#define DESC_DOWN     (1ULL << 42)
#define DESC_USER     (7ULL << 44)      // a data segment for privilege level 3
#define DESC_PRESENT  (1ULL << 47)
#define DESC_USEABLE  (1ULL << 52)
#define DESC_32BIT    (1ULL << 54)
#define DESC_PAGES    (1ULL << 55)

static bool is_empty(const struct user_desc* info) {
    return !info->base_addr && !info->limit && !info->contents && !info->seg_32bit && !info->limit_in_pages &&
           !info->useable && info->read_exec_only == info->seg_not_present;
}

// Only data segments: 16-bit ones would show bits of the kernel's stack pointer
static bool is_allowed(const struct user_desc* info) {
    return is_empty(info) || (info->seg_32bit && info->contents <= 1 && !info->seg_not_present);
}

static u64 make_descriptor(const struct user_desc* info) {
    if (is_empty(info)) return 0;

    u64 base = info->base_addr;
    u64 limit = info->limit;

    return (limit & 0xFFFF) | (base & 0xFFFFFF) << 16 | (limit >> 16 & 0xF) << 48 | base >> 24 << 56 |
           DESC_ACCESSED | DESC_USER | DESC_PRESENT | DESC_32BIT |
           (info->read_exec_only ? 0 : DESC_WRITABLE) | (info->contents ? DESC_DOWN : 0) |
           (info->limit_in_pages ? DESC_PAGES : 0) | (info->useable ? DESC_USEABLE : 0);
}

static void read_descriptor(struct user_desc* info, u64 d) {
    memset(info, 0, sizeof(*info));
    info->base_addr = (d >> 16 & 0xFFFFFF) | d >> 56 << 24;
    info->limit = (d & 0xFFFF) | (d >> 48 & 0xF) << 16;
    info->seg_32bit = !!(d & DESC_32BIT);
    info->contents = !!(d & DESC_DOWN);
    info->read_exec_only = !(d & DESC_WRITABLE);
    info->limit_in_pages = !!(d & DESC_PAGES);
    info->seg_not_present = !(d & DESC_PRESENT);
    info->useable = !!(d & DESC_USEABLE);
}

static int set_area(struct task_struct* task, struct user_desc* user, bool may_choose) {
    struct user_desc info;

    if (copy_from_user(&info, user, sizeof(info))) return -EFAULT;
    if (!is_allowed(&info)) return -EINVAL;

    u32 slot = info.entry_number - GDT_TLS_FIRST;

    if (info.entry_number == ~0U && may_choose) {
        for (slot = 0; slot < GDT_TLS_COUNT && task->thread.tls[slot]; slot++)
            ;

        if (slot == GDT_TLS_COUNT) return -ESRCH;
        if (put_user(slot + GDT_TLS_FIRST, &user->entry_number)) return -EFAULT;
    }

    if (slot >= GDT_TLS_COUNT) return -EINVAL;

    task->thread.tls[slot] = make_descriptor(&info);

    // A new thread already has the segment of its creator loaded
    if (task != current && task->thread.fs / 8U == slot + GDT_TLS_FIRST)
        task->thread.fsbase = info.base_addr;
    if (task != current && task->thread.gs / 8U == slot + GDT_TLS_FIRST)
        task->thread.gsbase = info.base_addr;

    return 0;
}

i64 ia32_set_thread_area(struct user_desc* user) {
    int result = set_area(current, user, true);

    // The CPU keeps what it read of a segment until it is loaded again
    if (!result) {
        arch_save_state();
        arch_load_segments();
    }

    return result;
}

i64 ia32_get_thread_area(struct user_desc* user) {
    struct user_desc info;
    u32 number;

    if (get_user(number, &user->entry_number)) return -EFAULT;

    u32 slot = number - GDT_TLS_FIRST;

    if (slot >= GDT_TLS_COUNT) return -EINVAL;

    read_descriptor(&info, current->thread.tls[slot]);
    info.entry_number = number;

    return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
}

#endif

int arch_set_tls(struct task_struct* task, u64 tls) {
#ifdef CONFIG_IA32_EMULATION
    if (in_ia32_syscall()) return set_area(task, (struct user_desc*)tls, false);

    task->thread.fs = 0;
#endif

    // Loading an address that is not canonical would fault
    if (tls >= TASK_SIZE) return -EPERM;

    task->thread.fsbase = tls;

    return 0;
}
