#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define PIPE_BUF  4096

#define FIONREAD 0x541B

#define PIPEFS_MAGIC 0x50495045

struct pipe {
    mutex_t lock;
    wait_queue_head_t wait;
    u8* data;
    usize start;
    usize length;
    u32 readers, writers;
    u32 reader_opens, writer_opens; // counts all opens, for the FIFO handshake
};

static const struct file_operations pipe_fops;
static struct super_block pipefs = { .next_ino = 1, .magic = PIPEFS_MAGIC, .dev = MKDEV(0, 0xFFFF0) };
static mutex_t fifo_lock = MUTEX_INIT;

static struct pipe* pipe_alloc(void) {
    struct pipe* pipe = kzalloc(sizeof(*pipe));
    if (!pipe) return NULL;

    pipe->data = kvmalloc(PIPE_SIZE);

    if (!pipe->data) {
        kfree(pipe);
        return NULL;
    }

    mutex_init(&pipe->lock);
    init_waitqueue_head(&pipe->wait);

    return pipe;
}

// Called when the inode of a pipe or FIFO goes away
void pipe_free(struct inode* inode) {
    struct pipe* pipe = inode->pipe;

    if (!pipe) return;

    kvfree(pipe->data);
    kfree(pipe);
    inode->pipe = NULL;
}

static const struct super_operations pipefs_sops = { .evict_inode = pipe_free };

static struct pipe* file_pipe(struct file* file) {
    return file->inode->pipe;
}

static void copy_out(struct pipe* pipe, u8* buf, usize count) {
    usize first = PIPE_SIZE - pipe->start;

    if (first > count)
        first = count;

    memcpy(buf, pipe->data + pipe->start, first);
    memcpy(buf + first, pipe->data, count - first);

    pipe->start = (pipe->start + count) % PIPE_SIZE;
    pipe->length -= count;
}

static void copy_in(struct pipe* pipe, const u8* buf, usize count) {
    usize end = (pipe->start + pipe->length) % PIPE_SIZE;
    usize first = PIPE_SIZE - end;

    if (first > count)
        first = count;

    memcpy(pipe->data + end, buf, first);
    memcpy(pipe->data, buf + first, count - first);

    pipe->length += count;
}

static u32 load(const u32* value) {
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
}

static usize pipe_length(struct pipe* pipe) {
    return __atomic_load_n(&pipe->length, __ATOMIC_ACQUIRE);
}

// For splice(). What several programs read at the same time can be seen twice.

bool is_pipe(const struct file* file) {
    return file->f_op == &pipe_fops;
}

// Copies without taking anything out. Returns 0 at the end.
ssize_t pipe_peek(struct file* file, void* buf, usize count, bool nonblock) {
    struct pipe* pipe = file_pipe(file);

    for (;;) {
        mutex_lock(&pipe->lock);

        if (pipe->length) {
            usize start = pipe->start, length = pipe->length;

            if (count > length)
                count = length;

            copy_out(pipe, buf, count);
            pipe->start = start;
            pipe->length = length;
            mutex_unlock(&pipe->lock);

            return count;
        }

        bool ended = !load(&pipe->writers);

        mutex_unlock(&pipe->lock);

        if (ended) return 0;
        if (nonblock || (file->flags & O_NONBLOCK)) return -EAGAIN;

        int error = wait_event_interruptible(pipe->wait, pipe_length(pipe) || !load(&pipe->writers));
        if (error) return error;
    }
}

void pipe_consume(struct file* file, usize count) {
    struct pipe* pipe = file_pipe(file);

    mutex_lock(&pipe->lock);

    if (count > pipe->length)
        count = pipe->length;

    pipe->start = (pipe->start + count) % PIPE_SIZE;
    pipe->length -= count;
    mutex_unlock(&pipe->lock);
    wake_up_poll(&pipe->wait, POLLOUT | POLLWRNORM);
}

// Waits until there is room, and returns how much
ssize_t pipe_room(struct file* file, bool nonblock) {
    struct pipe* pipe = file_pipe(file);

    for (;;) {
        if (!load(&pipe->readers)) {
            send_sig(SIGPIPE, current, false);
            return -EPIPE;
        }

        usize room = PIPE_SIZE - pipe_length(pipe);

        if (room) return room;
        if (nonblock || (file->flags & O_NONBLOCK)) return -EAGAIN;

        int error = wait_event_interruptible(pipe->wait, pipe_length(pipe) < PIPE_SIZE || !load(&pipe->readers));
        if (error) return error;
    }
}

static ssize_t pipe_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct pipe* pipe = file_pipe(file);

    if (!count) return 0;

    for (;;) {
        mutex_lock(&pipe->lock);

        if (pipe->length) {
            if (count > pipe->length)
                count = pipe->length;

            copy_out(pipe, buf, count);
            mutex_unlock(&pipe->lock);
            wake_up_poll(&pipe->wait, POLLOUT | POLLWRNORM);

            return count;
        }

        bool ended = !load(&pipe->writers);

        mutex_unlock(&pipe->lock);

        if (ended) return 0;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(pipe->wait, pipe_length(pipe) || !load(&pipe->writers));
        if (error) return error;
    }
}

static ssize_t pipe_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)pos;

    struct pipe* pipe = file_pipe(file);
    usize done = 0;

    while (done < count) {
        // Writes up to PIPE_BUF bytes are not split
        usize needed = count <= PIPE_BUF ? count : 1;

        mutex_lock(&pipe->lock);

        if (!load(&pipe->readers)) {
            mutex_unlock(&pipe->lock);

            if (done) return done;

            send_sig(SIGPIPE, current, false);
            return -EPIPE;
        }

        usize space = PIPE_SIZE - pipe->length;

        if (space >= needed) {
            usize chunk = count - done < space ? count - done : space;

            copy_in(pipe, (const u8*)buf + done, chunk);
            done += chunk;
            mutex_unlock(&pipe->lock);
            wake_up_poll(&pipe->wait, POLLIN | POLLRDNORM);
            continue;
        }

        mutex_unlock(&pipe->lock);

        if (file->flags & O_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;

        int error = wait_event_interruptible(pipe->wait, PIPE_SIZE - pipe_length(pipe) >= needed ||
                                                         !load(&pipe->readers));
        if (error) return done ? (ssize_t)done : error;
    }

    return done;
}

static short pipe_poll(struct file* file, poll_table_t* table) {
    struct pipe* pipe = file_pipe(file);
    short mask = 0;

    poll_wait(file, &pipe->wait, table);

    if (file->mode & FMODE_READ) {
        if (pipe_length(pipe))
            mask |= POLLIN | POLLRDNORM;

        // A FIFO that never had a writer has not hung up
        if (!load(&pipe->writers) && load(&pipe->writer_opens))
            mask |= POLLHUP;
    }

    if (file->mode & FMODE_WRITE) {
        if (PIPE_SIZE - pipe_length(pipe) >= PIPE_BUF)
            mask |= POLLOUT | POLLWRNORM;

        if (!load(&pipe->readers))
            mask |= POLLERR;
    }

    return mask;
}

static void pipe_attach(struct pipe* pipe, u32 mode) {
    if (mode & FMODE_READ) {
        __atomic_add_fetch(&pipe->readers, 1, __ATOMIC_ACQ_REL);
        __atomic_add_fetch(&pipe->reader_opens, 1, __ATOMIC_ACQ_REL);
    }

    if (mode & FMODE_WRITE) {
        __atomic_add_fetch(&pipe->writers, 1, __ATOMIC_ACQ_REL);
        __atomic_add_fetch(&pipe->writer_opens, 1, __ATOMIC_ACQ_REL);
    }

    wake_up_all(&pipe->wait);
}

static void pipe_detach(struct pipe* pipe, u32 mode) {
    if (mode & FMODE_READ)
        __atomic_sub_fetch(&pipe->readers, 1, __ATOMIC_ACQ_REL);

    if (mode & FMODE_WRITE)
        __atomic_sub_fetch(&pipe->writers, 1, __ATOMIC_ACQ_REL);

    wake_up_all(&pipe->wait);
}

static void pipe_release(struct inode* inode, struct file* file) {
    pipe_detach(inode->pipe, file->mode);
}

static int pipe_ioctl(struct file* file, u64 cmd, void* arg) {
    if (cmd != FIONREAD) return -ENOTTY;

    return put_user((int)pipe_length(file_pipe(file)), (int*)arg);
}

static const struct file_operations pipe_fops = {
    .release = pipe_release,
    .read = pipe_read,
    .write = pipe_write,
    .poll = pipe_poll,
    .ioctl = pipe_ioctl,
};

// Opening a FIFO waits for the other side, unless O_NONBLOCK or O_RDWR is used
static int fifo_open(struct inode* inode, struct file* file) {
    mutex_lock(&fifo_lock);

    if (!inode->pipe)
        inode->pipe = pipe_alloc();

    struct pipe* pipe = inode->pipe;

    mutex_unlock(&fifo_lock);

    if (!pipe) return -ENOMEM;

    file->f_op = &pipe_fops;

    bool nonblock = file->flags & O_NONBLOCK;
    int error = 0;

    if (file->mode == FMODE_WRITE && nonblock && !load(&pipe->readers)) return -ENXIO;

    u32 reader_opens = load(&pipe->reader_opens);
    u32 writer_opens = load(&pipe->writer_opens);

    pipe_attach(pipe, file->mode);

    if (file->mode == FMODE_READ && !nonblock)
        error = wait_event_interruptible(pipe->wait, load(&pipe->writers) ||
                                                     load(&pipe->writer_opens) != writer_opens);
    else if (file->mode == FMODE_WRITE)
        error = wait_event_interruptible(pipe->wait, load(&pipe->readers) ||
                                                     load(&pipe->reader_opens) != reader_opens);

    if (error)
        pipe_detach(pipe, file->mode);

    return error;
}

const struct file_operations fifo_fops = { .open = fifo_open };

int vfs_pipe(int fds[2], u32 flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    pipefs.s_op = &pipefs_sops;

    struct inode* inode = new_inode(&pipefs, S_IFIFO | 0600);
    if (!inode) return -ENOMEM;

    inode->uid = current->cred.fsuid;
    inode->gid = current->cred.fsgid;
    inode->pipe = pipe_alloc();

    struct file* files[2] = { NULL, NULL };

    if (inode->pipe) {
        files[0] = alloc_file_pseudo(inode, &pipe_fops, O_RDONLY | (flags & O_NONBLOCK), "pipe");
        files[1] = alloc_file_pseudo(inode, &pipe_fops, O_WRONLY | (flags & O_NONBLOCK), "pipe");
    }

    for (int i = 0; i < 2; i++) {
        if (files[i])
            pipe_attach(inode->pipe, files[i]->mode);
    }

    iput(inode);

    int result = files[0] && files[1] ? 0 : -ENOMEM;

    if (!result)
        result = fds[0] = fd_install(files[0], 0, flags & O_CLOEXEC);

    if (result < 0) {
        fput(files[0]);
        fput(files[1]);
        return result;
    }

    result = fds[1] = fd_install(files[1], 0, flags & O_CLOEXEC);

    if (result < 0) {
        vfs_close(fds[0]);
        fput(files[1]);
        return result;
    }

    return 0;
}
