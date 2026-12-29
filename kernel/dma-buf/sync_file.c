#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/dev/dma_buf_uapi.h>
#include <nucleus/dev/dma_fence.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>

// Fences as files. Programs wait for them with poll(), and give them to drivers.

struct sync_file {
    struct dma_fence* fence;
    char name[32];
};

static void sync_file_release(struct inode* inode, struct file* file) {
    struct sync_file* sync = file->private_data;

    (void)inode;
    dma_fence_put(sync->fence);
    kfree(sync);
}

static short sync_file_poll(struct file* file, poll_table_t* table) {
    struct sync_file* sync = file->private_data;

    poll_wait(file, &sync->fence->wait, table);

    return dma_fence_is_signaled(sync->fence) ? POLLIN : 0;
}

static int fence_status(struct dma_fence* fence) {
    return !dma_fence_is_signaled(fence) ? 0 : fence->error ? fence->error : 1;
}

static int create(struct dma_fence* fence, cstr name);

static int merge(struct sync_file* sync, void* arg) {
    struct sync_merge_data data;

    if (copy_from_user(&data, arg, sizeof(data))) return -EFAULT;
    if (data.flags || data.pad) return -EINVAL;

    struct dma_fence* other = sync_file_get_fence(data.fd2);

    if (!other) return -ENOENT;

    struct dma_fence* fences[2] = { sync->fence, other };
    struct dma_fence* merged = dma_fence_merge(fences, 2);

    dma_fence_put(other);

    if (!merged) return -ENOMEM;

    data.name[sizeof(data.name) - 1] = '\0';
    data.fence = create(merged, data.name);
    dma_fence_put(merged);

    if (data.fence < 0) return data.fence;

    if (copy_to_user(arg, &data, sizeof(data))) {
        vfs_close(data.fence);
        return -EFAULT;
    }

    return 0;
}

static int file_info(struct sync_file* sync, void* arg) {
    struct sync_file_info info;
    u32 count = 0;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;
    if (info.flags || info.pad) return -EINVAL;

    while (dma_fence_unwrap(sync->fence, count))
        count++;

    if (info.num_fences) {
        if (info.num_fences < count) return -EINVAL;

        for (u32 i = 0; i < count; i++) {
            struct dma_fence* fence = dma_fence_unwrap(sync->fence, i);
            struct sync_fence_info one = { .status = fence_status(fence) };

            strncpy(one.obj_name, fence->ops->get_timeline_name(fence), sizeof(one.obj_name) - 1);
            strncpy(one.driver_name, fence->ops->get_driver_name(fence), sizeof(one.driver_name) - 1);
            one.timestamp_ns = one.status ? fence->timestamp : 0;

            if (copy_to_user((struct sync_fence_info*)info.sync_fence_info + i, &one, sizeof(one))) return -EFAULT;
        }
    }

    memset(info.name, 0, sizeof(info.name));
    strncpy(info.name, sync->name, sizeof(info.name) - 1);
    info.status = fence_status(sync->fence);
    info.num_fences = count;

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int sync_file_ioctl(struct file* file, u64 cmd, void* arg) {
    struct sync_file* sync = file->private_data;

    switch ((u32)cmd) {
    case SYNC_IOC_MERGE:
        return merge(sync, arg);
    case SYNC_IOC_FILE_INFO:
        return file_info(sync, arg);
    case SYNC_IOC_SET_DEADLINE: {
        // Only a hint
        struct sync_set_deadline deadline;

        if (copy_from_user(&deadline, arg, sizeof(deadline))) return -EFAULT;

        return deadline.pad ? -EINVAL : 0;
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations sync_file_fops = {
    .release = sync_file_release, .poll = sync_file_poll, .ioctl = sync_file_ioctl,
};

static int create(struct dma_fence* fence, cstr name) {
    struct sync_file* sync = kzalloc(sizeof(*sync));

    if (!sync) return -ENOMEM;

    sync->fence = dma_fence_get(fence);

    if (name)
        strncpy(sync->name, name, sizeof(sync->name) - 1);
    else
        snprintf(sync->name, sizeof(sync->name), "%s-%s%llu-%llu", fence->ops->get_driver_name(fence),
                 fence->ops->get_timeline_name(fence), fence->context, fence->seqno);

    int fd = anon_inode_getfd("sync_file", &sync_file_fops, sync, O_CLOEXEC);

    if (fd < 0) {
        dma_fence_put(fence);
        kfree(sync);
    }

    return fd;
}

int sync_file_create(struct dma_fence* fence) {
    return create(fence, NULL);
}

struct dma_fence* sync_file_get_fence(int fd) {
    struct file* file = fget(fd);
    struct dma_fence* fence = NULL;

    if (file && file->f_op == &sync_file_fops)
        fence = dma_fence_get(((struct sync_file*)file->private_data)->fence);

    fput(file);

    return fence;
}
