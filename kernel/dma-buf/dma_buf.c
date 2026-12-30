#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/dev/dma_buf.h>
#include <nucleus/dev/dma_buf_uapi.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>

static void stop_poll(struct dma_buf_poll* poll) {
    if (poll->fence)
        dma_fence_remove_callback(poll->fence, &poll->cb);

    dma_fence_put(poll->fence);
}

static void dma_buf_release(struct inode* inode, struct file* file) {
    struct dma_buf* buf = file->private_data;

    (void)inode;
    stop_poll(&buf->poll_in);
    stop_poll(&buf->poll_out);
    buf->ops->release(buf);
    kfree(buf);
}

static off_t dma_buf_llseek(struct file* file, off_t offset, int whence) {
    struct dma_buf* buf = file->private_data;

    // Only to find out the size
    if (offset || (whence != SEEK_SET && whence != SEEK_END)) return -EINVAL;

    return whence == SEEK_END ? (off_t)buf->size : 0;
}

static void poll_callback(struct dma_fence* fence, struct dma_fence_cb* cb) {
    (void)fence;
    wake_up_all(&container_of(cb, struct dma_buf_poll, cb)->buf->poll);
}

// Whether nobody has to be waited for. Otherwise the queue is woken when that may have changed.
static bool poll_fences(struct dma_buf_poll* poll, bool write) {
    struct dma_buf* buf = poll->buf;
    struct dma_fence* fence;
    struct dma_fence* old = NULL;

    if (dma_resv_get_singleton(buf->resv, dma_resv_usage_rw(write), &fence) || !fence) return true;

    u64 flags = lock_acquire_irqsave(&buf->lock);
    bool ready = false;

    // One that is active wakes the queue, and then this comes again
    if (!poll->fence || dma_fence_is_signaled(poll->fence)) {
        old = poll->fence;

        // It can be signaled, but not have come to this callback yet
        if (old)
            dma_fence_remove_callback(old, &poll->cb);

        poll->fence = fence;
        ready = dma_fence_add_callback(fence, &poll->cb, poll_callback);

        if (ready)
            poll->fence = NULL;
        else
            fence = NULL;
    }

    lock_release_irqrestore(&buf->lock, flags);
    dma_fence_put(old);
    dma_fence_put(fence);

    return ready;
}

static short dma_buf_poll(struct file* file, poll_table_t* table) {
    struct dma_buf* buf = file->private_data;

    poll_wait(file, &buf->poll, table);

    return (poll_fences(&buf->poll_in, false) ? POLLIN : 0) | (poll_fences(&buf->poll_out, true) ? POLLOUT : 0);
}

static int sync_access(struct dma_buf* buf, void* arg) {
    struct dma_buf_sync sync;
    int error = 0;

    if (copy_from_user(&sync, arg, sizeof(sync))) return -EFAULT;
    if (sync.flags & ~(u64)(DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END) || !(sync.flags & DMA_BUF_SYNC_RW)) return -EINVAL;

    bool write = sync.flags & DMA_BUF_SYNC_WRITE;

    if (sync.flags & DMA_BUF_SYNC_END) return buf->ops->end_cpu_access ? buf->ops->end_cpu_access(buf, write) : 0;

    if (buf->ops->begin_cpu_access)
        error = buf->ops->begin_cpu_access(buf, write);

    return error ? error : dma_resv_wait(buf->resv, dma_resv_usage_rw(write), true, 0);
}

static int export_fence(struct dma_buf* buf, void* arg) {
    struct dma_buf_export_sync_file data;
    struct dma_fence* fence;

    if (copy_from_user(&data, arg, sizeof(data))) return -EFAULT;
    if (data.flags & ~(u32)DMA_BUF_SYNC_RW || !(data.flags & DMA_BUF_SYNC_RW)) return -EINVAL;

    int error = dma_resv_get_singleton(buf->resv, dma_resv_usage_rw(data.flags & DMA_BUF_SYNC_WRITE), &fence);
    if (error) return error;

    if (!fence)
        fence = dma_fence_get_stub();

    data.fd = sync_file_create(fence);
    dma_fence_put(fence);

    if (data.fd < 0) return data.fd;

    if (copy_to_user(arg, &data, sizeof(data))) {
        vfs_close(data.fd);
        return -EFAULT;
    }

    return 0;
}

static int import_fence(struct dma_buf* buf, void* arg) {
    struct dma_buf_import_sync_file data;
    struct dma_fence* part;

    if (copy_from_user(&data, arg, sizeof(data))) return -EFAULT;
    if (data.flags & ~(u32)DMA_BUF_SYNC_RW || !(data.flags & DMA_BUF_SYNC_RW)) return -EINVAL;

    struct dma_fence* fence = sync_file_get_fence(data.fd);

    if (!fence) return -EINVAL;

    for (u32 i = 0; (part = dma_fence_unwrap(fence, i)); i++)
        dma_resv_add_fence(buf->resv, part,
                           data.flags & DMA_BUF_SYNC_WRITE ? DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ);

    dma_fence_put(fence);

    return 0;
}

static int dma_buf_ioctl(struct file* file, u64 cmd, void* arg) {
    struct dma_buf* buf = file->private_data;

    switch ((u32)cmd) {
    case DMA_BUF_IOCTL_SYNC:
        return sync_access(buf, arg);
    case DMA_BUF_SET_NAME_A:
    case DMA_BUF_SET_NAME_B: {
        char name[DMA_BUF_NAME_LEN];
        ssize_t length = strncpy_from_user(name, arg, sizeof(name));

        if (length < 0) return length;
        if (length == sizeof(name)) return -EINVAL;

        u64 flags = lock_acquire_irqsave(&buf->lock);

        memcpy(buf->name, name, length + 1);
        lock_release_irqrestore(&buf->lock, flags);

        return 0;
    }
    case DMA_BUF_IOCTL_EXPORT_SYNC_FILE:
        return export_fence(buf, arg);
    case DMA_BUF_IOCTL_IMPORT_SYNC_FILE:
        return import_fence(buf, arg);
    default:
        return -ENOTTY;
    }
}

static int dma_buf_mmap_check(struct file* file, off_t offset, u64 length, u64* flags) {
    struct dma_buf* buf = file->private_data;

    (void)flags;

    return offset < 0 || (u64)offset > buf->size || length > buf->size - offset ? -EINVAL : 0;
}

static int dma_buf_get_page(struct file* file, u64 index, u64* phys) {
    struct dma_buf* buf = file->private_data;

    if (index >= buf->size / PAGE_SIZE) return -EIO;

    const u64* pages = buf->ops->pages(buf);

    // Memory of a card is only mapped through the card
    if (!pages) return -EIO;

    *phys = pages[index];
    pmm_get_page((void*)*phys);

    return 0;
}

static void dma_buf_fdinfo(struct seq_file* m, struct file* file) {
    struct dma_buf* buf = file->private_data;
    char name[DMA_BUF_NAME_LEN];
    u64 flags = lock_acquire_irqsave(&buf->lock);

    memcpy(name, buf->name, sizeof(name));
    lock_release_irqrestore(&buf->lock, flags);
    seq_printf(m, "size:\t%llu\ncount:\t%u\nexp_name:\t%s\n", (u64)buf->size, file->count, buf->exp_name);

    if (name[0])
        seq_printf(m, "name:\t%s\n", name);
}

static const struct file_operations dma_buf_fops = {
    .release = dma_buf_release, .llseek = dma_buf_llseek, .poll = dma_buf_poll, .ioctl = dma_buf_ioctl,
    .mmap_check = dma_buf_mmap_check, .get_page = dma_buf_get_page, .show_fdinfo = dma_buf_fdinfo,
};

struct dma_buf* dma_buf_export(const struct dma_buf_ops* ops, cstr exp_name, usize size, struct dma_resv* resv,
                               void* priv, u32 flags) {
    struct dma_buf* buf = kzalloc(sizeof(*buf));

    if (!buf) return NULL;

    buf->ops = ops;
    buf->size = size;
    buf->priv = priv;
    buf->exp_name = exp_name;
    buf->resv = resv;
    buf->poll_in.buf = buf->poll_out.buf = buf;
    lock_init(&buf->lock);
    init_waitqueue_head(&buf->poll);
    buf->file = anon_inode_getfile("/dmabuf:", &dma_buf_fops, buf, flags & O_ACCMODE);

    if (!buf->file) {
        kfree(buf);
        return NULL;
    }

    return buf;
}

int dma_buf_fd(struct dma_buf* buf, u32 flags) {
    return fd_install(buf->file, 0, flags & O_CLOEXEC);
}

struct dma_buf* dma_buf_get(int fd) {
    struct file* file = fget(fd);

    if (!file) return ERR_PTR(-EBADF);
    if (file->f_op == &dma_buf_fops) return file->private_data;

    fput(file);

    return ERR_PTR(-EINVAL);
}
