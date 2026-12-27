#ifndef _SYSCALL_INTERNAL_H
#define _SYSCALL_INTERNAL_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/string.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>

#define MAX_RW_COUNT 0x7FFFF000ULL
#define IOV_MAX      1024
#define BOUNCE_SIZE  65536

struct iovec {
    void* iov_base;
    usize iov_len;
};

// A position in a list of user buffers
struct iov_iter {
    const struct iovec* iov;
    usize nr;
    usize offset;
    usize left;
};

// Copies a user iovec array to kernel memory, checks it and limits the total to
// MAX_RW_COUNT. Free *out with kfree().
int import_iovec(const struct iovec* user, usize nr, struct iovec** out, struct iov_iter* iter);

// Copy between kernel memory and the user buffers and advance. Return the
// number of bytes copied, which is less than asked for after a bad address.
usize copy_from_iter(void* to, usize size, struct iov_iter* iter);
usize copy_to_iter(const void* from, usize size, struct iov_iter* iter);

// Copies a path to kernel memory. Returns 0 or an error; free *out with kfree().
int getname(const char* user, char** out);

// Runs `expr`, which uses `name`, with the kernel copy of a user path
#define WITH_PATH(name, user, expr)                 \
    ({                                              \
        char* name;                                 \
        i64 result_ = getname(user, &name);         \
                                                    \
        if (!result_) {                             \
            result_ = (expr);                       \
            kfree(name);                            \
        }                                           \
                                                    \
        result_;                                    \
    })


#endif // _SYSCALL_INTERNAL_H
