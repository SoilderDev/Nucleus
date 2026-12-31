#include "internal.h"

#define SPLICE_F_MOVE     1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE     4
#define SPLICE_F_GIFT     8
#define SPLICE_F_ALL      15

// Moves data between a pipe and something else, or between two files, without a detour through
// the program. It is copied in the kernel, not moved in whole pages as on Linux.

static bool regular(const struct file* file) {
    return S_ISREG(file->inode->mode) || S_ISBLK(file->inode->mode);
}

// `buf` has room for `size` bytes
static ssize_t splice_step(struct file* in, off_t* in_pos, struct file* out, off_t* out_pos, u8* buf, usize size,
                           bool nonblock) {
    if (is_pipe(out)) {
        ssize_t room = pipe_room(out, nonblock);

        if (room < 0) return room;
        if (size > (usize)room)
            size = room;
    }

    ssize_t got = is_pipe(in) ? pipe_peek(in, buf, size, nonblock) : file_read(in, buf, size, in_pos);
    if (got <= 0) return got;

    ssize_t written = file_write(out, buf, got, out_pos);

    if (is_pipe(in) && written > 0)
        pipe_consume(in, written);
    else if (!is_pipe(in) && regular(in) && written < got)
        *in_pos -= got - (written > 0 ? written : 0);

    return written;
}

// The positions of the files themselves are used where there is no other
static i64 with_positions(int in_fd, off_t* user_in, int out_fd, off_t* user_out,
                          i64 (*fn)(struct file*, off_t*, struct file*, off_t*, usize, u32), usize count, u32 flags) {
    struct file* in = fget(in_fd);
    struct file* out = fget(out_fd);
    off_t in_pos = 0, out_pos = 0;
    i64 result = 0;

    if (!in || !out || !(in->mode & FMODE_READ) || !(out->mode & FMODE_WRITE))
        result = -EBADF;
    else if ((user_in && is_pipe(in)) || (user_out && is_pipe(out)))
        result = -ESPIPE;
    else if ((user_in && !file_seekable(in)) || (user_out && !file_seekable(out)))
        result = -EINVAL;
    else if ((user_in && get_user(in_pos, user_in)) || (user_out && get_user(out_pos, user_out)))
        result = -EFAULT;
    else if (in_pos < 0 || out_pos < 0)
        result = -EINVAL;

    if (!result) {
        if (!user_in)
            in_pos = in->pos;
        if (!user_out)
            out_pos = out->pos;

        result = fn(in, &in_pos, out, &out_pos, count > MAX_RW_COUNT ? MAX_RW_COUNT : count, flags);

        if (!user_in && !is_pipe(in))
            in->pos = in_pos;
        if (!user_out && !is_pipe(out))
            out->pos = out_pos;
        if ((user_in && put_user(in_pos, user_in)) || (user_out && put_user(out_pos, user_out)))
            result = -EFAULT;
    }

    fput(in);
    fput(out);

    return result;
}

static i64 do_splice(struct file* in, off_t* in_pos, struct file* out, off_t* out_pos, usize count, u32 flags) {
    bool nonblock = flags & SPLICE_F_NONBLOCK;

    if (!is_pipe(in) && !is_pipe(out)) return -EINVAL;
    if (is_pipe(in) && is_pipe(out) && in->inode == out->inode) return -EINVAL;
    if (!is_pipe(out) && (out->flags & O_APPEND)) return -EINVAL;
    if (!count) return 0;

    usize size = count < PIPE_SIZE ? count : PIPE_SIZE;
    u8* buf = kmalloc(size);
    if (!buf) return -ENOMEM;

    ssize_t done = splice_step(in, in_pos, out, out_pos, buf, size, nonblock);

    // To a file as much as there is, but do not wait for more
    while (done > 0 && (usize)done < count && is_pipe(in) && !is_pipe(out) && !signal_pending(current)) {
        ssize_t more = splice_step(in, in_pos, out, out_pos, buf, count - done < size ? count - done : size, true);

        if (more <= 0) break;

        done += more;
    }

    kfree(buf);

    return done;
}

SYSCALL_DEFINE6(splice, int, in_fd, off_t*, in_pos, int, out_fd, off_t*, out_pos, usize, count, u32, flags) {
    if (flags & ~SPLICE_F_ALL) return -EINVAL;

    return with_positions(in_fd, in_pos, out_fd, out_pos, do_splice, count, flags);
}

static i64 do_tee(struct file* in, off_t* in_pos, struct file* out, off_t* out_pos, usize count, u32 flags) {
    (void)in_pos;
    (void)out_pos;

    if (!is_pipe(in) || !is_pipe(out) || in->inode == out->inode) return -EINVAL;
    if (!count) return 0;

    ssize_t room = pipe_room(out, flags & SPLICE_F_NONBLOCK);
    if (room < 0) return room;

    usize size = count < (usize)room ? count : (usize)room;
    u8* buf = kmalloc(size);
    if (!buf) return -ENOMEM;

    ssize_t got = pipe_peek(in, buf, size, flags & SPLICE_F_NONBLOCK);

    if (got > 0)
        got = file_write(out, buf, got, NULL);

    kfree(buf);

    return got;
}

SYSCALL_DEFINE4(tee, int, in_fd, int, out_fd, usize, count, u32, flags) {
    if (flags & ~SPLICE_F_ALL) return -EINVAL;

    return with_positions(in_fd, NULL, out_fd, NULL, do_tee, count, flags);
}

SYSCALL_DEFINE4(vmsplice, int, fd, const struct iovec*, iov, usize, nr, u32, flags) {
    if (flags & ~SPLICE_F_ALL) return -EINVAL;

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    bool writing = file->mode & FMODE_WRITE;
    i64 result = is_pipe(file) ? 0 : -EBADF;

    if (!result && writing && (flags & SPLICE_F_NONBLOCK)) {
        result = pipe_room(file, true);

        if (result > 0)
            result = 0;
    }

    fput(file);

    return result ? result : vector_rw(fd, iov, nr, NULL, writing);
}

static i64 do_copy(struct file* in, off_t* in_pos, struct file* out, off_t* out_pos, usize count, u32 flags) {
    (void)flags;

    if (S_ISDIR(in->inode->mode) || S_ISDIR(out->inode->mode)) return -EISDIR;
    if (!S_ISREG(in->inode->mode) || !S_ISREG(out->inode->mode)) return -EINVAL;
    if (out->flags & O_APPEND) return -EBADF;
    if (in->inode == out->inode && *in_pos < *out_pos + (off_t)count && *out_pos < *in_pos + (off_t)count) return -EINVAL;

    u8* buf = kmalloc(BOUNCE_SIZE);
    if (!buf) return -ENOMEM;

    i64 done = 0;

    while ((usize)done < count) {
        ssize_t step = splice_step(in, in_pos, out, out_pos, buf, count - done < BOUNCE_SIZE ? count - done : BOUNCE_SIZE, false);

        if (step <= 0) {
            if (!done)
                done = step;
            break;
        }

        done += step;

        if (signal_pending(current)) break;

        cond_resched();
    }

    kfree(buf);

    return done;
}

SYSCALL_DEFINE6(copy_file_range, int, in_fd, off_t*, in_pos, int, out_fd, off_t*, out_pos, usize, count, u32, flags) {
    if (flags) return -EINVAL;

    return with_positions(in_fd, in_pos, out_fd, out_pos, do_copy, count, 0);
}
