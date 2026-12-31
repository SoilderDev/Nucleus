#include <nucleus/block/blkdev.h>
#include "internal.h"

#define FIONREAD 0x541B
#define FIONBIO  0x5421
#define FIONCLEX 0x5450
#define FIOCLEX  0x5451

#define CLOSE_RANGE_UNSHARE 2
#define CLOSE_RANGE_CLOEXEC 4

#define MNT_FORCE  1
#define MNT_DETACH 2
#define MS_MGC_VAL 0xC0ED0000
#define MS_MGC_MSK 0xFFFF0000
#define UMOUNT_NOFOLLOW 8

#define UTIME_NOW  ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)

#define VALID_OPEN_FLAGS (O_ACCMODE | O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_APPEND | O_NONBLOCK | \
                          O_LARGEFILE | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_PATH | O_TMPFILE | \
                          O_DIRECT | O_SYNC)

int getname(const char* user, char** out) {
    char* name = kmalloc(VFS_PATH_MAX);
    if (!name) return -ENOMEM;

    ssize_t length = strncpy_from_user(name, user, VFS_PATH_MAX);

    if (length < 0 || length == VFS_PATH_MAX) {
        kfree(name);
        return length < 0 ? length : -ENAMETOOLONG;
    }

    *out = name;

    return 0;
}

static i64 do_open(int dirfd, const char* path, int flags, mode_t mode) {
    // Unknown flags have always been ignored
    flags &= VALID_OPEN_FLAGS;

    return WITH_PATH(name, path, vfs_openat(dirfd, name, flags, mode & 07777));
}

SYSCALL_DEFINE3(open, const char*, path, int, flags, mode_t, mode) {
    return do_open(AT_FDCWD, path, flags, mode);
}

SYSCALL_DEFINE4(openat, int, dirfd, const char*, path, int, flags, mode_t, mode) {
    return do_open(dirfd, path, flags, mode);
}

SYSCALL_DEFINE2(creat, const char*, path, mode_t, mode) {
    return do_open(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

SYSCALL_DEFINE1(close, int, fd) {
    int result = vfs_close(fd);

    // The descriptor is gone, so the call must not be repeated
    return result <= -ERESTARTSYS && result >= -ERESTART_RESTARTBLOCK ? -EINTR : result;
}

SYSCALL_DEFINE3(close_range, u32, first, u32, last, u32, flags) {
    if (flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) return -EINVAL;
    if (first > last) return -EINVAL;

    struct files_struct* files = current->files;

    if ((flags & CLOSE_RANGE_UNSHARE) && __atomic_load_n(&files->count, __ATOMIC_ACQUIRE) > 1) {
        struct files_struct* copy = dup_files(files);
        if (!copy) return -ENOMEM;

        task_set_files(copy);
        files = copy;
    }

    for (u32 fd = first; fd <= last && fd < VFS_MAX_FDS; fd++) {
        if (flags & CLOSE_RANGE_CLOEXEC) {
            u64 irq = lock_acquire_irqsave(&files->lock);

            if (files->fd[fd])
                files->cloexec[fd] = true;

            lock_release_irqrestore(&files->lock, irq);
        } else {
            vfs_close(fd);
        }
    }

    return 0;
}

SYSCALL_DEFINE1(dup, int, fd) {
    return vfs_dup(fd);
}

SYSCALL_DEFINE2(dup2, int, old_fd, int, new_fd) {
    return vfs_dup2(old_fd, new_fd);
}

SYSCALL_DEFINE3(dup3, int, old_fd, int, new_fd, int, flags) {
    if ((flags & ~O_CLOEXEC) || old_fd == new_fd) return -EINVAL;

    return vfs_dup3(old_fd, new_fd, flags & O_CLOEXEC);
}

static i64 do_pipe(int* user, int flags) {
    int fds[2];
    int result = vfs_pipe(fds, flags);

    if (result < 0) return result;

    if (copy_to_user(user, fds, sizeof(fds))) {
        vfs_close(fds[0]);
        vfs_close(fds[1]);
        return -EFAULT;
    }

    return 0;
}

SYSCALL_DEFINE1(pipe, int*, fds) {
    return do_pipe(fds, 0);
}

SYSCALL_DEFINE2(pipe2, int*, fds, int, flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    return do_pipe(fds, flags);
}

SYSCALL_DEFINE3(fcntl, int, fd, int, cmd, u64, arg) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    bool path = file->flags & O_PATH;

    fput(file);

    // Descriptors that only name a file cannot do more than this
    if (path && cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC && cmd != F_GETFD && cmd != F_SETFD && cmd != F_GETFL)
        return -EBADF;

    return vfs_fcntl(fd, cmd, arg);
}

// Reading ahead happens by itself when a file is read in order, so both only check their arguments
SYSCALL_DEFINE4(fadvise64, int, fd, off_t, offset, off_t, length, int, advice) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = 0;

    (void)offset;

    if (file->flags & O_PATH)
        result = -EBADF;
    else if (S_ISFIFO(file->inode->mode))
        result = -ESPIPE;
    else if (length < 0 || advice < 0 || advice > 5)
        result = -EINVAL;

    fput(file);

    return result;
}

SYSCALL_DEFINE3(readahead, int, fd, off_t, offset, usize, count) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = 0;

    (void)offset;
    (void)count;

    if (!(file->mode & FMODE_READ) || (file->flags & O_PATH))
        result = -EBADF;
    else if (!S_ISREG(file->inode->mode) && !S_ISBLK(file->inode->mode))
        result = -EINVAL;

    fput(file);

    return result;
}

SYSCALL_DEFINE2(flock, int, fd, int, operation) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = file->flags & O_PATH ? -EBADF : vfs_flock(file, operation);

    fput(file);

    return result;
}

SYSCALL_DEFINE3(ioctl, int, fd, u32, cmd, void*, arg) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    i64 result = file->flags & O_PATH ? -EBADF : 0;
    int value;

    if (result) {
        fput(file);
        return result;
    }

    switch (cmd) {
    case FIOCLEX:
    case FIONCLEX:
        result = vfs_fcntl(fd, F_SETFD, cmd == FIOCLEX ? FD_CLOEXEC : 0);
        break;
    case FIONBIO:
        if (get_user(value, (int*)arg))
            result = -EFAULT;
        else
            result = vfs_fcntl(fd, F_SETFL, (file->flags & O_APPEND) | (value ? O_NONBLOCK : 0));
        break;
    case FIONREAD:
        if (S_ISREG(file->inode->mode)) {
            value = file->inode->size - file->pos;
            result = put_user(value, (int*)arg);
            break;
        }
        // fall through
    default:
        result = file->f_op && file->f_op->ioctl ? file->f_op->ioctl(file, cmd, arg) : -ENOTTY;
        break;
    }

    fput(file);

    return result;
}

static i64 do_access(int dirfd, const char* path, int mode, int flags) {
    if (mode & ~(MAY_READ | MAY_WRITE | MAY_EXEC)) return -EINVAL;
    if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;

    return WITH_PATH(name, path, vfs_accessat(dirfd, name, mode, flags));
}

SYSCALL_DEFINE2(access, const char*, path, int, mode) {
    return do_access(AT_FDCWD, path, mode, 0);
}

SYSCALL_DEFINE3(faccessat, int, dirfd, const char*, path, int, mode) {
    return do_access(dirfd, path, mode, 0);
}

SYSCALL_DEFINE4(faccessat2, int, dirfd, const char*, path, int, mode, int, flags) {
    return do_access(dirfd, path, mode, flags);
}

SYSCALL_DEFINE2(mkdir, const char*, path, mode_t, mode) {
    return WITH_PATH(name, path, vfs_mkdirat(AT_FDCWD, name, mode));
}

SYSCALL_DEFINE3(mkdirat, int, dirfd, const char*, path, mode_t, mode) {
    return WITH_PATH(name, path, vfs_mkdirat(dirfd, name, mode));
}

static dev_t decode_dev(u32 dev) {
    return MKDEV((dev & 0xFFF00) >> 8, (dev & 0xFF) | ((dev >> 12) & 0xFFF00));
}

SYSCALL_DEFINE3(mknod, const char*, path, mode_t, mode, u32, dev) {
    return WITH_PATH(name, path, vfs_mknodat(AT_FDCWD, name, mode, decode_dev(dev)));
}

SYSCALL_DEFINE4(mknodat, int, dirfd, const char*, path, mode_t, mode, u32, dev) {
    return WITH_PATH(name, path, vfs_mknodat(dirfd, name, mode, decode_dev(dev)));
}

SYSCALL_DEFINE1(unlink, const char*, path) {
    return WITH_PATH(name, path, vfs_unlinkat(AT_FDCWD, name, 0));
}

SYSCALL_DEFINE1(rmdir, const char*, path) {
    return WITH_PATH(name, path, vfs_unlinkat(AT_FDCWD, name, AT_REMOVEDIR));
}

SYSCALL_DEFINE3(unlinkat, int, dirfd, const char*, path, int, flags) {
    if (flags & ~AT_REMOVEDIR) return -EINVAL;

    return WITH_PATH(name, path, vfs_unlinkat(dirfd, name, flags));
}

SYSCALL_DEFINE2(symlink, const char*, target, const char*, path) {
    return WITH_PATH(to, target, WITH_PATH(name, path, vfs_symlinkat(to, AT_FDCWD, name)));
}

SYSCALL_DEFINE3(symlinkat, const char*, target, int, dirfd, const char*, path) {
    return WITH_PATH(to, target, WITH_PATH(name, path, vfs_symlinkat(to, dirfd, name)));
}

SYSCALL_DEFINE2(link, const char*, old_path, const char*, new_path) {
    return WITH_PATH(from, old_path, WITH_PATH(to, new_path, vfs_linkat(AT_FDCWD, from, AT_FDCWD, to, 0)));
}

SYSCALL_DEFINE5(linkat, int, old_dirfd, const char*, old_path, int, new_dirfd, const char*, new_path, int, flags) {
    if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;

    return WITH_PATH(from, old_path, WITH_PATH(to, new_path, vfs_linkat(old_dirfd, from, new_dirfd, to, flags)));
}

static i64 do_rename(int old_dirfd, const char* old_path, int new_dirfd, const char* new_path, u32 flags) {
    return WITH_PATH(from, old_path, WITH_PATH(to, new_path, vfs_renameat(old_dirfd, from, new_dirfd, to, flags)));
}

SYSCALL_DEFINE2(rename, const char*, old_path, const char*, new_path) {
    return do_rename(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

SYSCALL_DEFINE4(renameat, int, old_dirfd, const char*, old_path, int, new_dirfd, const char*, new_path) {
    return do_rename(old_dirfd, old_path, new_dirfd, new_path, 0);
}

SYSCALL_DEFINE5(renameat2, int, old_dirfd, const char*, old_path, int, new_dirfd, const char*, new_path, u32, flags) {
    return do_rename(old_dirfd, old_path, new_dirfd, new_path, flags);
}

static i64 do_readlink(int dirfd, const char* path, char* buf, int size) {
    if (size <= 0) return -EINVAL;
    if (size > VFS_PATH_MAX)
        size = VFS_PATH_MAX;

    char* target = kmalloc(size);
    if (!target) return -ENOMEM;

    i64 result = WITH_PATH(name, path, vfs_readlinkat(dirfd, name, target, size));

    if (result > 0 && copy_to_user(buf, target, result))
        result = -EFAULT;

    kfree(target);

    return result;
}

SYSCALL_DEFINE3(readlink, const char*, path, char*, buf, int, size) {
    return do_readlink(AT_FDCWD, path, buf, size);
}

SYSCALL_DEFINE4(readlinkat, int, dirfd, const char*, path, char*, buf, int, size) {
    return do_readlink(dirfd, path, buf, size);
}

SYSCALL_DEFINE2(chmod, const char*, path, mode_t, mode) {
    return WITH_PATH(name, path, *name ? vfs_chmodat(AT_FDCWD, name, mode) : -ENOENT);
}

SYSCALL_DEFINE3(fchmodat, int, dirfd, const char*, path, mode_t, mode) {
    return WITH_PATH(name, path, *name ? vfs_chmodat(dirfd, name, mode) : -ENOENT);
}

SYSCALL_DEFINE2(fchmod, int, fd, mode_t, mode) {
    return vfs_fchmod(fd, mode);
}

// To the ids of the kernel. -1 means no change.
static bool map_owner(uid_t* uid, gid_t* gid) {
    const struct user_namespace* ns = current->cred.user_ns;
    uid_t kuid = make_kuid(ns, *uid);
    gid_t kgid = make_kgid(ns, *gid);
    bool found = (*uid == INVALID_ID || kuid != INVALID_ID) && (*gid == INVALID_ID || kgid != INVALID_ID);

    *uid = kuid;
    *gid = kgid;

    return found;
}

static i64 do_chown(int dirfd, const char* path, uid_t uid, gid_t gid, int flags) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    if (!map_owner(&uid, &gid)) return -EINVAL;

    return WITH_PATH(name, path, vfs_chownat(dirfd, name, uid, gid, flags));
}

SYSCALL_DEFINE3(chown, const char*, path, uid_t, uid, gid_t, gid) {
    return do_chown(AT_FDCWD, path, uid, gid, 0);
}

SYSCALL_DEFINE3(lchown, const char*, path, uid_t, uid, gid_t, gid) {
    return do_chown(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW);
}

SYSCALL_DEFINE5(fchownat, int, dirfd, const char*, path, uid_t, uid, gid_t, gid, int, flags) {
    return do_chown(dirfd, path, uid, gid, flags);
}

SYSCALL_DEFINE3(fchown, int, fd, uid_t, uid, gid_t, gid) {
    return map_owner(&uid, &gid) ? vfs_fchown(fd, uid, gid) : -EINVAL;
}

SYSCALL_DEFINE2(truncate, const char*, path, off_t, size) {
    if (size < 0) return -EINVAL;

    return WITH_PATH(name, path, vfs_truncate(name, size));
}

SYSCALL_DEFINE2(ftruncate, int, fd, off_t, size) {
    if (size < 0) return -EINVAL;

    return vfs_ftruncate(fd, size);
}

SYSCALL_DEFINE4(fallocate, int, fd, int, mode, off_t, offset, off_t, length) {
    return vfs_fallocate(fd, mode, offset, length);
}

SYSCALL_DEFINE1(chdir, const char*, path) {
    return WITH_PATH(name, path, vfs_chdir(name));
}

SYSCALL_DEFINE1(fchdir, int, fd) {
    return vfs_fchdir(fd);
}

SYSCALL_DEFINE1(chroot, const char*, path) {
    return WITH_PATH(name, path, vfs_chroot(name));
}

// Returns the length with the terminator, unlike the library function
SYSCALL_DEFINE2(getcwd, char*, buf, usize, size) {
    char* path = kmalloc(VFS_PATH_MAX);
    if (!path) return -ENOMEM;

    i64 result = vfs_getcwd(path, VFS_PATH_MAX);

    if (result >= 0) {
        usize length = strlen(path) + 1;

        result = length > size ? -ERANGE : copy_to_user(buf, path, length) ? -EFAULT : (i64)length;
    }

    kfree(path);

    return result;
}

SYSCALL_DEFINE1(umask, int, mask) {
    return __atomic_exchange_n(&current->fs->umask, mask & 0777, __ATOMIC_RELAXED);
}

static i64 do_fsync(int fd) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    i64 result = file_fsync(file);

    fput(file);

    return result;
}

SYSCALL_DEFINE1(fsync, int, fd) {
    return do_fsync(fd);
}

SYSCALL_DEFINE1(fdatasync, int, fd) {
    return do_fsync(fd);
}

SYSCALL_DEFINE0(sync) {
    sync_filesystems();
    sync_blockdevs();
    return 0;
}

SYSCALL_DEFINE1(syncfs, int, fd) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    i64 result = file->flags & O_PATH ? -EBADF : 0;
    struct super_block* sb = file->inode->sb;

    if (!result && sb->bdev) {
        u32 errors = sb->bdev->mapping.errors;

        sync_filesystems();
        result = blkdev_issue_flush(sb->bdev);

        if (errors != sb->bdev->mapping.errors)
            result = -EIO;
    }

    fput(file);

    return result;
}

struct linux_dirent64 {
    u64 d_ino;
    i64 d_off;
    u16 d_reclen;
    u8 d_type;
    char d_name[];
} __attribute__((packed));

struct linux_dirent {
    u64 d_ino;
    u64 d_off;
    u16 d_reclen;
    char d_name[];
} __attribute__((packed));

// Writes one entry in either format. Returns its size, or 0 if it does not fit.
static usize put_entry(u8* out, usize room, const struct dirent* entry, off_t next, bool old_format) {
    usize length = strlen(entry->d_name) + 1;
    usize header = old_format ? sizeof(struct linux_dirent) + 1 : sizeof(struct linux_dirent64);
    usize size = (header + length + 7) & ~7ULL;

    if (size > room) return 0;

    memset(out, 0, size);

    if (old_format) {
        struct linux_dirent* d = (struct linux_dirent*)out;

        d->d_ino = entry->d_ino;
        d->d_off = next;
        d->d_reclen = size;
        memcpy(d->d_name, entry->d_name, length);
        out[size - 1] = entry->d_type; // the type hides in the last byte
    } else {
        struct linux_dirent64* d = (struct linux_dirent64*)out;

        d->d_ino = entry->d_ino;
        d->d_off = next;
        d->d_reclen = size;
        d->d_type = entry->d_type;
        memcpy(d->d_name, entry->d_name, length);
    }

    return size;
}

static i64 do_getdents(int fd, void* user, u32 count, bool old_format) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    if (count > BOUNCE_SIZE / 2)
        count = BOUNCE_SIZE / 2;

    u8* buf = kmalloc(count ? count : 1);
    struct dirent* entry = kmalloc(sizeof(*entry));
    i64 result = buf && entry ? 0 : -ENOMEM;
    usize used = 0;

    mutex_lock(&file->pos_lock);
    off_t start = file->pos;

    while (!result) {
        off_t before = file->pos;

        result = file_readdir(file, entry);
        if (result <= 0) break;

        usize size = put_entry(buf + used, count - used, entry, file->pos, old_format);

        if (!size) {
            // Comes first next time
            file->pos = before;
            result = used ? 0 : -EINVAL;
            break;
        }

        used += size;
        result = 0;
    }

    if (result >= 0 || used) {
        result = used;

        if (copy_to_user(user, buf, used)) {
            file->pos = start;
            result = -EFAULT;
        }
    }

    mutex_unlock(&file->pos_lock);
    kfree(entry);
    kfree(buf);
    fput(file);

    return result;
}

SYSCALL_DEFINE3(getdents, int, fd, void*, buf, u32, count) {
    return do_getdents(fd, buf, count, true);
}

SYSCALL_DEFINE3(getdents64, int, fd, void*, buf, u32, count) {
    return do_getdents(fd, buf, count, false);
}

// Binding, moving and propagation, which need no type or options. Returns 1 if it is none of these.
static i64 change_mount(const char* source, const char* target, u64 flags) {
    const u64 propagation = MS_SHARED | MS_PRIVATE | MS_SLAVE | MS_UNBINDABLE;

    if (flags & propagation) {
        u64 kind = flags & propagation;

        // One kind only, and no other flags
        if ((kind & (kind - 1)) || (flags & ~(propagation | MS_REC | MS_SILENT))) return -EINVAL;

        // Mounts do not spread to other places. Whoever asks for that has to know.
        if (kind == MS_SHARED) return -EINVAL;

        return WITH_PATH(to, target, vfs_change_propagation(to));
    }

    if ((flags & (MS_BIND | MS_REMOUNT)) == MS_BIND || (flags & MS_MOVE)) {
        bool move = !(flags & MS_BIND);

        if (!source) return -EINVAL;

        return WITH_PATH(from, source, WITH_PATH(to, target, *from ? vfs_bind_mount(from, to, flags & MS_REC, move)
                                                                   : -ENOENT));
    }

    return 1;
}

SYSCALL_DEFINE5(mount, const char*, source, const char*, target, const char*, type, u64, flags, void*, data) {
    if ((flags & MS_MGC_MSK) == MS_MGC_VAL)
        flags &= ~(u64)MS_MGC_MSK;

    if (!(flags & MS_REMOUNT)) {
        i64 changed = change_mount(source, target, flags);
        if (changed <= 0) return changed;
    }

    if (!type && !(flags & MS_REMOUNT)) return -EINVAL;

    if (flags & (MS_NOATIME | MS_STRICTATIME))
        flags &= ~MS_RELATIME;
    else
        flags |= MS_RELATIME;

    flags &= MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS | MS_REMOUNT | MS_BIND | MS_NOATIME |
             MS_NODIRATIME | MS_RELATIME | MS_STRICTATIME | MS_SILENT;

    // Options of the file system. All of ours use text.
    char* options = NULL;

    if (data) {
        options = kmalloc(PAGE_SIZE);
        if (!options) return -ENOMEM;

        i64 length = strncpy_from_user(options, data, PAGE_SIZE);

        if (length < 0 || length >= (i64)PAGE_SIZE) {
            kfree(options);
            return length < 0 ? length : -EINVAL;
        }
    }

    i64 result;

    if (flags & MS_REMOUNT)
        result = WITH_PATH(to, target, vfs_remount(to, flags, options));
    else
        result = WITH_PATH(fstype, type, WITH_PATH(to, target,
            source ? WITH_PATH(from, source, vfs_mount(from, to, fstype, flags, options))
                   : vfs_mount(NULL, to, fstype, flags, options)));

    kfree(options);

    return result;
}

SYSCALL_DEFINE2(umount2, const char*, target, int, flags) {
    // Nothing here can hang for so long that MNT_FORCE would be needed
    if (flags & ~(UMOUNT_NOFOLLOW | MNT_DETACH | MNT_FORCE)) return -EINVAL;

    return WITH_PATH(name, target, vfs_umount(name, !(flags & UMOUNT_NOFOLLOW), flags & MNT_DETACH));
}

SYSCALL_DEFINE2(pivot_root, const char*, new_root, const char*, put_old) {
    return WITH_PATH(new, new_root, WITH_PATH(old, put_old, vfs_pivot_root(new, old)));
}

static int utime_value(const struct timespec* ts, i64 now, i64* out) {
    if (ts->tv_nsec == UTIME_NOW) {
        *out = now;
    } else if (ts->tv_nsec == UTIME_OMIT) {
        *out = TIME_OMIT;
    } else {
        if (ts->tv_nsec < 0 || ts->tv_nsec >= NSEC_PER_SEC) return -EINVAL;

        i64 limit = INT64_MAX / NSEC_PER_SEC - 1;
        i64 sec = ts->tv_sec > limit ? limit : ts->tv_sec < -limit ? -limit : ts->tv_sec;

        *out = sec * NSEC_PER_SEC + ts->tv_nsec;
    }

    return 0;
}

static i64 do_utimes(int dirfd, const char* path, const struct timespec* times, int flags) {
    i64 now = ktime_get_real_ns();
    i64 atime = now, mtime = now;
    bool only_now = true;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;

    if (times) {
        int error = utime_value(&times[0], now, &atime);

        if (!error)
            error = utime_value(&times[1], now, &mtime);

        if (error) return error;
        if (atime == TIME_OMIT && mtime == TIME_OMIT) return 0;

        only_now = times[0].tv_nsec == UTIME_NOW && times[1].tv_nsec == UTIME_NOW;
    }

    if (!path) {
        if (dirfd == AT_FDCWD) return -EFAULT;
        if (flags) return -EINVAL;

        return vfs_utimesat(dirfd, NULL, atime, mtime, only_now, 0);
    }

    return WITH_PATH(name, path, vfs_utimesat(dirfd, name, atime, mtime, only_now, flags));
}

SYSCALL_DEFINE4(utimensat, int, dirfd, const char*, path, const struct timespec*, user, int, flags) {
    struct timespec times[2];

    if (user && (copy_timespec_from_user(&times[0], user) || copy_timespec_from_user(&times[1], next_timespec(user))))
        return -EFAULT;

    return do_utimes(dirfd, path, user ? times : NULL, flags);
}

static i64 do_futimesat(int dirfd, const char* path, const struct timeval* user) {
    struct timeval tv[2];
    struct timespec times[2];

    if (user) {
        if (get_user_longs(tv, user, 4)) return -EFAULT;

        for (int i = 0; i < 2; i++) {
            if (tv[i].tv_usec < 0 || tv[i].tv_usec >= 1000000) return -EINVAL;

            times[i].tv_sec = tv[i].tv_sec;
            times[i].tv_nsec = tv[i].tv_usec * NSEC_PER_USEC;
        }
    }

    return do_utimes(dirfd, path, user ? times : NULL, 0);
}

SYSCALL_DEFINE2(utimes, const char*, path, const struct timeval*, times) {
    return do_futimesat(AT_FDCWD, path, times);
}

SYSCALL_DEFINE3(futimesat, int, dirfd, const char*, path, const struct timeval*, times) {
    return do_futimesat(dirfd, path, times);
}

SYSCALL_DEFINE2(utime, const char*, path, const i64*, user) {
    struct timespec times[2] = { { 0 } };
    i64 seconds[2];

    if (user) {
        if (get_user_longs(seconds, user, 2)) return -EFAULT;

        times[0].tv_sec = seconds[0];
        times[1].tv_sec = seconds[1];
    }

    return do_utimes(AT_FDCWD, path, user ? times : NULL, 0);
}
