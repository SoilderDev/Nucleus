#ifndef _UACCESS_H
#define _UACCESS_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>

// End of the user address space. The last page is never mapped, so that a
// SYSCALL at its end cannot produce a non-canonical return address.
#define TASK_SIZE 0x00007FFFFFFFF000ULL

static inline bool access_ok(const void* ptr, usize size) {
    return size <= TASK_SIZE && (u64)ptr <= TASK_SIZE - size;
}

// Return the number of bytes that could NOT be copied, as in Linux. They may
// sleep: a fault can read a file or wait for memory.
usize copy_from_user(void* to, const void* from, usize size);
usize copy_to_user(void* to, const void* from, usize size);
usize clear_user(void* to, usize size);

// Copies a string of at most `size` bytes with its terminator. Returns its
// length, `size` if it did not fit, or -EFAULT.
ssize_t strncpy_from_user(char* to, const char* from, usize size);

// Atomic compare and exchange on a user word. Stores the previous value in
// `old`; returns 0 or -EFAULT.
int cmpxchg_user(u32* ptr, u32 expected, u32 desired, u32* old);

// While faults are disabled, user access fails instead of sleeping
void pagefault_disable(void);
void pagefault_enable(void);

// Single values of any type. Return 0 or -EFAULT.
#define get_user(x, ptr) (copy_from_user(&(x), (ptr), sizeof(*(ptr))) ? -EFAULT : 0)
#define put_user(x, ptr)                                        \
    ({                                                          \
        __typeof__(*(ptr)) value_ = (x);                        \
        copy_to_user((ptr), &value_, sizeof(value_)) ? -EFAULT : 0; \
    })

// Structures that only have longs and pointers, in the size that the program has them. The
// first one extends them as unsigned numbers, the second one as signed ones. Return 0 or
// -EFAULT.
int get_user_words(void* to, const void* from, usize count);
int get_user_longs(void* to, const void* from, usize count);
int put_user_words(void* to, const void* from, usize count);

#endif // _UACCESS_H
