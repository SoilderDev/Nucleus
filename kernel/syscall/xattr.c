#include "internal.h"

// Extended attributes. No filesystem has any, and that is what programs are told: they ask for
// them all the time, and take an unknown system call for a more serious problem.

#define XATTR_CREATE  1
#define XATTR_REPLACE 2

static i64 check_path(const char* path, bool follow) {
    struct kstat st;

    return WITH_PATH(name, path, vfs_statat(AT_FDCWD, name, follow ? 0 : AT_SYMLINK_NOFOLLOW, &st));
}

static i64 check_fd(int fd) {
    struct file* file = fget(fd);
    i64 result = !file || (file->flags & O_PATH) ? -EBADF : 0;

    fput(file);

    return result;
}

#define XATTR_CALLS(prefix, type, target, check)                                                              \
    SYSCALL_DEFINE5(prefix##setxattr, type, target, const char*, name, const void*, value, usize, size,       \
                    int, flags) {                                                                             \
        (void)name;                                                                                           \
        (void)value;                                                                                          \
        (void)size;                                                                                           \
                                                                                                              \
        return flags & ~(XATTR_CREATE | XATTR_REPLACE) ? -EINVAL : (check) ?: -EOPNOTSUPP;                    \
    }                                                                                                         \
                                                                                                              \
    SYSCALL_DEFINE4(prefix##getxattr, type, target, const char*, name, void*, value, usize, size) {           \
        (void)name;                                                                                           \
        (void)value;                                                                                          \
        (void)size;                                                                                           \
                                                                                                              \
        return (check) ?: -EOPNOTSUPP;                                                                        \
    }                                                                                                         \
                                                                                                              \
    SYSCALL_DEFINE3(prefix##listxattr, type, target, char*, list, usize, size) {                              \
        (void)list;                                                                                           \
        (void)size;                                                                                           \
                                                                                                              \
        return check;                                                                                         \
    }                                                                                                         \
                                                                                                              \
    SYSCALL_DEFINE2(prefix##removexattr, type, target, const char*, name) {                                   \
        (void)name;                                                                                           \
                                                                                                              \
        return (check) ?: -EOPNOTSUPP;                                                                        \
    }

XATTR_CALLS(, const char*, path, check_path(path, true))
XATTR_CALLS(l, const char*, path, check_path(path, false))
XATTR_CALLS(f, int, fd, check_fd(fd))
