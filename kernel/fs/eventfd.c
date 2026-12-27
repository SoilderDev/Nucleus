#include <nucleus/kernel.h>
#include <nucleus/fs/eventfd.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>

#define EFD_SEMAPHORE 1
#define EFD_MAX (~0ULL - 1)

struct eventfd {
    mutex_t lock;
    wait_queue_head_t wait;
    u64 count;
    int flags;
};

static u64 load(struct eventfd* ctx) {
    return __atomic_load_n(&ctx->count, __ATOMIC_ACQUIRE);
}

static ssize_t eventfd_read(struct file* file, void* buf, usize size, off_t* pos) {
    (void)pos;

    struct eventfd* ctx = file->private_data;

    if (size < sizeof(u64)) return -EINVAL;

    for (;;) {
        mutex_lock(&ctx->lock);
        u64 value = ctx->count;

        if (value) {
            if (ctx->flags & EFD_SEMAPHORE)
                value = 1;

            __atomic_sub_fetch(&ctx->count, value, __ATOMIC_ACQ_REL);
            mutex_unlock(&ctx->lock);
            wake_up_poll(&ctx->wait, POLLOUT | POLLWRNORM);
            *(u64*)buf = value;

            return sizeof(value);
        }

        mutex_unlock(&ctx->lock);

        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(ctx->wait, load(ctx));
        if (error) return error;
    }
}

static ssize_t eventfd_write(struct file* file, const void* buf, usize size, off_t* pos) {
    (void)pos;

    struct eventfd* ctx = file->private_data;
    u64 value;

    if (size < sizeof(u64)) return -EINVAL;

    value = *(const u64*)buf;

    if (value == ~0ULL) return -EINVAL;

    for (;;) {
        mutex_lock(&ctx->lock);

        if (value <= EFD_MAX - ctx->count) {
            __atomic_add_fetch(&ctx->count, value, __ATOMIC_ACQ_REL);
            mutex_unlock(&ctx->lock);

            // Even adding 0 is an event, as in Linux
            wake_up_poll(&ctx->wait, POLLIN | POLLRDNORM);
            return sizeof(value);
        }

        mutex_unlock(&ctx->lock);

        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(ctx->wait, value <= EFD_MAX - load(ctx));
        if (error) return error;
    }
}

static short eventfd_poll(struct file* file, poll_table_t* table) {
    struct eventfd* ctx = file->private_data;

    poll_wait(file, &ctx->wait, table);

    u64 count = load(ctx);
    short mask = 0;

    if (count)
        mask |= POLLIN;
    if (count < EFD_MAX)
        mask |= POLLOUT;

    return mask;
}

static void eventfd_release(struct inode* inode, struct file* file) {
    (void)inode;
    kfree(file->private_data);
}

static void eventfd_show(struct seq_file* m, struct file* file) {
    struct eventfd* ctx = file->private_data;

    seq_printf(m, "eventfd-count: %16llx\n", load(ctx));
}

static const struct file_operations eventfd_fops = {
    .read = eventfd_read,
    .write = eventfd_write,
    .poll = eventfd_poll,
    .release = eventfd_release,
    .show_fdinfo = eventfd_show,
};

int do_eventfd(u32 count, int flags) {
    if (flags & ~(EFD_SEMAPHORE | O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    struct eventfd* ctx = kzalloc(sizeof(*ctx));
    if (!ctx) return -ENOMEM;

    mutex_init(&ctx->lock);
    init_waitqueue_head(&ctx->wait);
    ctx->count = count;
    ctx->flags = flags;

    int fd = anon_inode_getfd("eventfd", &eventfd_fops, ctx, O_RDWR | flags);

    if (fd < 0)
        kfree(ctx);

    return fd;
}
