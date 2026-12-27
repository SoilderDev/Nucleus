#include <nucleus/proc/signal.h>
#include <nucleus/dev/device.h>
#include "internal.h"

#define SMALL_BUFFER 256

static bool regular(struct file* file) {
    return S_ISREG(file->inode->mode) || S_ISBLK(file->inode->mode);
}

// Whether a read should fill the whole buffer, even if that takes several steps
static bool endless(struct file* file) {
    dev_t dev = file->inode->rdev;

    // /dev/zero, full, random and urandom always have more
    return regular(file) || (S_ISCHR(file->inode->mode) && MAJOR(dev) == MEM_MAJOR && MINOR(dev) <= 9);
}

// Moves data between a file and user buffers through kernel memory
static ssize_t do_iter(struct file* file, struct iov_iter* iter, off_t* pos, bool writing) {
    u8 small[SMALL_BUFFER];
    u8* buf = small;
    usize size = sizeof(small);
    ssize_t done = 0;

    if (!(file->mode & (writing ? FMODE_WRITE : FMODE_READ))) return -EBADF;

    if (iter->left > size) {
        size = iter->left < BOUNCE_SIZE ? iter->left : BOUNCE_SIZE;
        buf = kmalloc(size);
        if (!buf) return -ENOMEM;
    }

    do {
        usize chunk = iter->left < size ? iter->left : size;
        ssize_t result;

        if (writing) {
            usize copied = copy_from_iter(buf, chunk, iter);

            if (copied < chunk && !copied)
                result = -EFAULT;
            else
                result = file_write(file, buf, copied, pos);
        } else {
            result = file_read(file, buf, chunk, pos);

            if (result > 0) {
                ssize_t copied = copy_to_iter(buf, result, iter);

                if (copied < result) {
                    // What was not delivered can be read again
                    if (regular(file))
                        *pos -= result - copied;

                    result = copied ? copied : -EFAULT;
                }
            }
        }

        if (result < 0) {
            if (!done)
                done = result;
            break;
        }

        done += result;

        // Pipes and devices return what they have; do not wait for more
        if ((usize)result < chunk || (!writing && !endless(file)))
            break;

        if (iter->left && fatal_signal_pending(current))
            break;

        cond_resched();
    } while (iter->left);

    if (buf != small)
        kfree(buf);

    return done;
}

// Transfers at the position of the file
static ssize_t do_stream(int fd, struct iov_iter* iter, bool writing) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    bool locked = regular(file);

    if (locked)
        mutex_lock(&file->pos_lock);

    ssize_t result = do_iter(file, iter, &file->pos, writing);

    if (locked)
        mutex_unlock(&file->pos_lock);

    fput(file);

    return result;
}

static ssize_t do_at(int fd, struct iov_iter* iter, off_t pos, bool writing) {
    if (pos < 0) return -EINVAL;

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    ssize_t result = file_seekable(file) ? do_iter(file, iter, &pos, writing) : -ESPIPE;

    fput(file);

    return result;
}

static int single(struct iovec* iov, struct iov_iter* iter, void* buf, usize count) {
    if ((ssize_t)count < 0) return -EINVAL;
    if (!access_ok(buf, count)) return -EFAULT;

    iov->iov_base = buf;
    iov->iov_len = count < MAX_RW_COUNT ? count : MAX_RW_COUNT;
    iter->iov = iov;
    iter->nr = 1;
    iter->offset = 0;
    iter->left = iov->iov_len;

    return 0;
}

static ssize_t simple_rw(int fd, void* buf, usize count, const off_t* pos, bool writing) {
    struct iovec iov;
    struct iov_iter iter;
    struct file* file = fget(fd);

    // A bad descriptor is reported before a bad buffer
    if (!file) return -EBADF;

    bool usable = file->mode & (writing ? FMODE_WRITE : FMODE_READ);

    fput(file);

    if (!usable) return -EBADF;

    int error = single(&iov, &iter, buf, count);
    if (error) return error;

    return pos ? do_at(fd, &iter, *pos, writing) : do_stream(fd, &iter, writing);
}

static ssize_t vector_rw(int fd, const struct iovec* user, usize nr, const off_t* pos, bool writing) {
    struct iovec* iov;
    struct iov_iter iter;
    int error = import_iovec(user, nr, &iov, &iter);

    if (error) return error;

    ssize_t result = pos ? do_at(fd, &iter, *pos, writing) : do_stream(fd, &iter, writing);

    kfree(iov);

    return result;
}

SYSCALL_DEFINE3(read, int, fd, void*, buf, usize, count) {
    return simple_rw(fd, buf, count, NULL, false);
}

SYSCALL_DEFINE3(write, int, fd, void*, buf, usize, count) {
    return simple_rw(fd, buf, count, NULL, true);
}

SYSCALL_DEFINE4(pread64, int, fd, void*, buf, usize, count, off_t, pos) {
    return simple_rw(fd, buf, count, &pos, false);
}

SYSCALL_DEFINE4(pwrite64, int, fd, void*, buf, usize, count, off_t, pos) {
    return simple_rw(fd, buf, count, &pos, true);
}

SYSCALL_DEFINE3(readv, int, fd, const struct iovec*, iov, usize, nr) {
    return vector_rw(fd, iov, nr, NULL, false);
}

SYSCALL_DEFINE3(writev, int, fd, const struct iovec*, iov, usize, nr) {
    return vector_rw(fd, iov, nr, NULL, true);
}

// A 64-bit program passes the whole offset in the low half
SYSCALL_DEFINE5(preadv, int, fd, const struct iovec*, iov, usize, nr, off_t, pos, u64, high) {
    (void)high;
    return vector_rw(fd, iov, nr, &pos, false);
}

SYSCALL_DEFINE5(pwritev, int, fd, const struct iovec*, iov, usize, nr, off_t, pos, u64, high) {
    (void)high;
    return vector_rw(fd, iov, nr, &pos, true);
}

SYSCALL_DEFINE6(preadv2, int, fd, const struct iovec*, iov, usize, nr, off_t, pos, u64, high, int, flags) {
    (void)high;

    if (flags) return -EOPNOTSUPP;

    return vector_rw(fd, iov, nr, pos == -1 ? NULL : &pos, false);
}

SYSCALL_DEFINE6(pwritev2, int, fd, const struct iovec*, iov, usize, nr, off_t, pos, u64, high, int, flags) {
    (void)high;

    if (flags) return -EOPNOTSUPP;

    return vector_rw(fd, iov, nr, pos == -1 ? NULL : &pos, true);
}

SYSCALL_DEFINE3(lseek, int, fd, off_t, offset, int, whence) {
    return vfs_lseek(fd, offset, whence);
}

static ssize_t do_sendfile(struct file* in, struct file* out, off_t* pos, usize count) {
    u8* buf = kmalloc(BOUNCE_SIZE);
    if (!buf) return -ENOMEM;

    ssize_t done = 0;
    bool locked = regular(out);

    if (locked)
        mutex_lock(&out->pos_lock);

    while (count) {
        off_t start = *pos;
        ssize_t size = file_read(in, buf, count < BOUNCE_SIZE ? count : BOUNCE_SIZE, pos);
        ssize_t written = size > 0 ? file_write(out, buf, size, &out->pos) : size;

        if (written < size) {
            // Continue later with what was not written
            *pos = start + (written > 0 ? written : 0);
        }

        if (written > 0)
            done += written;
        else if (!done)
            done = written;

        if (written <= 0 || written < size || fatal_signal_pending(current)) break;

        count -= written;
        cond_resched();
    }

    if (locked)
        mutex_unlock(&out->pos_lock);

    kfree(buf);

    return done;
}

SYSCALL_DEFINE4(sendfile, int, out_fd, int, in_fd, off_t*, user_pos, usize, count) {
    off_t pos = 0;

    if (user_pos && get_user(pos, user_pos)) return -EFAULT;
    if (pos < 0 || (ssize_t)count < 0) return -EINVAL;

    struct file* in = fget(in_fd);
    struct file* out = fget(out_fd);
    ssize_t result = 0;

    if (count > MAX_RW_COUNT)
        count = MAX_RW_COUNT;

    if (!in || !out || !(in->mode & FMODE_READ) || !(out->mode & FMODE_WRITE))
        result = -EBADF;
    else if (!regular(in) || (out->flags & O_APPEND) || in == out)
        result = -EINVAL;
    else if (user_pos)
        result = do_sendfile(in, out, &pos, count);
    else {
        pos = in->pos;
        result = do_sendfile(in, out, &pos, count);

        if (result > 0)
            in->pos = pos;
    }

    fput(in);
    fput(out);

    if (user_pos && result > 0 && put_user(pos, user_pos)) return -EFAULT;

    return result;
}
