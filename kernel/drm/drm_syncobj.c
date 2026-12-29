#include "internal.h"
#include <nucleus/fs/eventfd.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/workqueue.h>

// Objects for synchronisation. A plain one has one fence, or none yet. A timeline has a list
// of points, numbers that only grow: point 5 is reached when the fences of all points up to
// the first one from 5 on are signaled. Point 0 stands for the last one there is.

struct sync_point {
    struct list_head node;
    u64 value;
    struct dma_fence* fence;
};

struct drm_syncobj {
    u32 count;
    mutex_t lock;
    struct list_head points;        // in order. Those at the start that are signaled are removed.
    bool filled;                    // there was a fence, even if none is in the list any more
    u64 reached, last;              // points
    wait_queue_head_t wait;         // for new points
    struct list_head eventfds;
};

// A program wants to be told by an eventfd
struct sync_eventfd {
    struct list_head node;
    struct drm_syncobj* syncobj;    // with a reference, while it is in the list
    u64 point;
    bool available;                 // that there is a fence is enough
    struct file* file;
    struct dma_fence* fence;
    struct dma_fence_cb cb;
    struct work_struct work;
};

static struct drm_syncobj* syncobj_get(struct drm_syncobj* syncobj) {
    __atomic_add_fetch(&syncobj->count, 1, __ATOMIC_RELAXED);

    return syncobj;
}

static void clear_points(struct drm_syncobj* syncobj) {
    while (!list_empty(&syncobj->points)) {
        struct sync_point* point = list_entry(syncobj->points.next, struct sync_point, node);

        list_del(&point->node);
        dma_fence_put(point->fence);
        kfree(point);
    }
}

static void free_eventfd(struct work_struct* work) {
    struct sync_eventfd* entry = container_of(work, struct sync_eventfd, work);

    dma_fence_put(entry->fence);
    fput(entry->file);
    kfree(entry);
}

void drm_syncobj_put(struct drm_syncobj* syncobj) {
    if (!syncobj || __atomic_sub_fetch(&syncobj->count, 1, __ATOMIC_ACQ_REL)) return;

    clear_points(syncobj);

    while (!list_empty(&syncobj->eventfds)) {
        struct sync_eventfd* entry = list_entry(syncobj->eventfds.next, struct sync_eventfd, node);

        list_del(&entry->node);
        free_eventfd(&entry->work);
    }

    kfree(syncobj);
}

static void remove_reached(struct drm_syncobj* syncobj) {
    while (!list_empty(&syncobj->points)) {
        struct sync_point* point = list_entry(syncobj->points.next, struct sync_point, node);

        if (!dma_fence_is_signaled(point->fence)) break;

        syncobj->reached = point->value;
        list_del(&point->node);
        dma_fence_put(point->fence);
        kfree(point);
    }
}

// With the lock. Returns a reference, NULL if there is no fence for this point yet, or an error.
static struct dma_fence* get_fence(struct drm_syncobj* syncobj, u64 value) {
    struct sync_point* point;
    u32 count = 0;

    if (!syncobj->filled || value > syncobj->last) return NULL;

    remove_reached(syncobj);

    if ((value && value <= syncobj->reached) || list_empty(&syncobj->points)) return dma_fence_get_stub();

    list_for_each_entry(point, &syncobj->points, node) {
        count++;
        if (value && point->value >= value) break;
    }

    struct dma_fence* one = list_entry(syncobj->points.next, struct sync_point, node)->fence;

    if (count == 1) return dma_fence_get(one);

    struct dma_fence** fences = kmalloc(count * sizeof(*fences));

    if (!fences) return ERR_PTR(-ENOMEM);

    u32 i = 0;

    list_for_each_entry(point, &syncobj->points, node) {
        if (i == count) break;
        fences[i++] = point->fence;
    }

    struct dma_fence* merged = dma_fence_merge(fences, count);

    kfree(fences);

    return merged ? merged : ERR_PTR(-ENOMEM);
}

static void eventfd_callback(struct dma_fence* fence, struct dma_fence_cb* cb) {
    struct sync_eventfd* entry = container_of(cb, struct sync_eventfd, cb);

    (void)fence;
    eventfd_signal(entry->file, 1);
    schedule_work(&entry->work);
}

// The entry is not in the list any more, and its fence exists
static void arm_eventfd(struct sync_eventfd* entry, struct dma_fence* fence) {
    entry->fence = fence;

    if (entry->available || dma_fence_add_callback(fence, &entry->cb, eventfd_callback))
        eventfd_callback(fence, &entry->cb);
}

// With the lock, after a fence was added
static void tell_waiters(struct drm_syncobj* syncobj) {
    struct sync_eventfd* entry;
    struct sync_eventfd* next;

    list_for_each_entry_safe(entry, next, &syncobj->eventfds, node) {
        struct dma_fence* fence = get_fence(syncobj, entry->point);

        if (!fence || IS_ERR(fence)) continue;

        list_del(&entry->node);
        arm_eventfd(entry, fence);
    }

    wake_up_all(&syncobj->wait);
}

static int add_point_locked(struct drm_syncobj* syncobj, struct dma_fence* fence, u64 value) {
    struct sync_point* point = kmalloc(sizeof(*point));

    if (!point) return -ENOMEM;

    // Points in the wrong order are a mistake of the program. It gets the next possible one.
    if (value < syncobj->last)
        value = syncobj->last;

    point->value = value;
    point->fence = dma_fence_get(fence);
    list_add_tail(&point->node, &syncobj->points);
    syncobj->last = value;
    syncobj->filled = true;
    remove_reached(syncobj);
    tell_waiters(syncobj);

    return 0;
}

int drm_syncobj_add_point(struct drm_syncobj* syncobj, struct dma_fence* fence, u64 value) {
    mutex_lock(&syncobj->lock);
    int error = add_point_locked(syncobj, fence, value);
    mutex_unlock(&syncobj->lock);

    return error;
}

void drm_syncobj_replace_fence(struct drm_syncobj* syncobj, struct dma_fence* fence) {
    mutex_lock(&syncobj->lock);
    clear_points(syncobj);
    syncobj->filled = false;
    syncobj->reached = syncobj->last = 0;

    // Without memory for the entry, wait now instead of later
    if (fence && add_point_locked(syncobj, fence, 0)) {
        dma_fence_wait(fence, false, 0);
        syncobj->filled = true;
        tell_waiters(syncobj);
    }

    mutex_unlock(&syncobj->lock);
}

// Handles -----------------------------------------------------------------------------------------

void drm_syncobj_open_file(struct drm_file* file) {
    mutex_init(&file->syncobjs_lock);
    idr_init(&file->syncobjs);
}

void drm_syncobj_close_file(struct drm_file* file) {
    struct drm_syncobj* syncobj;

    for (u32 id = 1; (syncobj = idr_get_next(&file->syncobjs, &id)); id++)
        drm_syncobj_put(syncobj);

    idr_destroy(&file->syncobjs);
}

struct drm_syncobj* drm_syncobj_find(struct drm_file* file, u32 handle) {
    mutex_lock(&file->syncobjs_lock);

    struct drm_syncobj* syncobj = idr_find(&file->syncobjs, handle);

    if (syncobj)
        syncobj_get(syncobj);

    mutex_unlock(&file->syncobjs_lock);

    return syncobj;
}

int drm_syncobj_find_fence(struct drm_file* file, u32 handle, u64 point, struct dma_fence** fence) {
    struct drm_syncobj* syncobj = drm_syncobj_find(file, handle);

    if (!syncobj) return -ENOENT;

    mutex_lock(&syncobj->lock);
    *fence = get_fence(syncobj, point);
    mutex_unlock(&syncobj->lock);
    drm_syncobj_put(syncobj);

    return !*fence ? -EINVAL : IS_ERR(*fence) ? PTR_ERR(*fence) : 0;
}

// Takes over the reference if it succeeds
static int new_handle(struct drm_file* file, struct drm_syncobj* syncobj, u32* handle) {
    mutex_lock(&file->syncobjs_lock);
    int id = idr_alloc(&file->syncobjs, syncobj);
    mutex_unlock(&file->syncobjs_lock);

    if (id < 0) return id;

    *handle = id;

    return 0;
}

int drm_syncobj_create_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_create* args = data;

    (void)dev;

    if (args->flags & ~(u32)DRM_SYNCOBJ_CREATE_SIGNALED) return -EINVAL;

    struct drm_syncobj* syncobj = kzalloc(sizeof(*syncobj));

    if (!syncobj) return -ENOMEM;

    syncobj->count = 1;
    mutex_init(&syncobj->lock);
    INIT_LIST_HEAD(&syncobj->points);
    INIT_LIST_HEAD(&syncobj->eventfds);
    init_waitqueue_head(&syncobj->wait);
    syncobj->filled = args->flags & DRM_SYNCOBJ_CREATE_SIGNALED;

    int error = new_handle(file, syncobj, &args->handle);

    if (error)
        drm_syncobj_put(syncobj);

    return error;
}

int drm_syncobj_destroy_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_destroy* args = data;

    (void)dev;

    if (args->pad) return -EINVAL;

    mutex_lock(&file->syncobjs_lock);
    struct drm_syncobj* syncobj = idr_remove(&file->syncobjs, args->handle);
    mutex_unlock(&file->syncobjs_lock);

    if (!syncobj) return -EINVAL;

    drm_syncobj_put(syncobj);

    return 0;
}

static void syncobj_file_release(struct inode* inode, struct file* file) {
    (void)inode;
    drm_syncobj_put(file->private_data);
}

static const struct file_operations syncobj_file_fops = { .release = syncobj_file_release };

int drm_syncobj_handle_to_fd_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_handle* args = data;
    bool sync_file = args->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
    bool timeline = args->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE;

    (void)dev;

    if (args->pad || args->flags & ~3U || (timeline && !sync_file) || (!timeline && args->point)) return -EINVAL;

    if (sync_file) {
        struct dma_fence* fence;
        int error = drm_syncobj_find_fence(file, args->handle, args->point, &fence);

        if (error) return error;

        args->fd = sync_file_create(fence);
        dma_fence_put(fence);
    } else {
        struct drm_syncobj* syncobj = drm_syncobj_find(file, args->handle);

        if (!syncobj) return -EINVAL;

        args->fd = anon_inode_getfd("syncobj_file", &syncobj_file_fops, syncobj, O_CLOEXEC);

        if (args->fd < 0)
            drm_syncobj_put(syncobj);
    }

    return args->fd < 0 ? args->fd : 0;
}

int drm_syncobj_fd_to_handle_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_handle* args = data;
    bool sync_file = args->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
    bool timeline = args->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE;
    int error = 0;

    (void)dev;

    if (args->pad || args->flags & ~3U || (timeline && !sync_file) || (!timeline && args->point)) return -EINVAL;

    if (sync_file) {
        struct dma_fence* fence = sync_file_get_fence(args->fd);

        if (!fence) return -EINVAL;

        struct drm_syncobj* syncobj = drm_syncobj_find(file, args->handle);

        if (!syncobj)
            error = -ENOENT;
        else if (args->point)
            error = drm_syncobj_add_point(syncobj, fence, args->point);
        else
            drm_syncobj_replace_fence(syncobj, fence);

        drm_syncobj_put(syncobj);
        dma_fence_put(fence);

        return error;
    }

    struct file* other = fget(args->fd);

    if (!other || other->f_op != &syncobj_file_fops) {
        fput(other);
        return -EINVAL;
    }

    struct drm_syncobj* syncobj = syncobj_get(other->private_data);

    error = new_handle(file, syncobj, &args->handle);

    if (error)
        drm_syncobj_put(syncobj);

    fput(other);

    return error;
}

// Waiting --------------------------------------------------------------------------------------------

struct wait_context {
    wait_queue_head_t wait;
    bool woken;
};

struct wait_item {
    struct drm_syncobj* syncobj;
    u64 point;
    struct dma_fence* fence;
    struct dma_fence_cb cb;
    bool has_callback;
    wait_entry_t entry;             // for the time until there is a fence
    struct wait_context* context;
};

static void wake_context(struct wait_context* context) {
    __atomic_store_n(&context->woken, true, __ATOMIC_RELEASE);
    wake_up_all(&context->wait);
}

static void item_signaled(struct dma_fence* fence, struct dma_fence_cb* cb) {
    (void)fence;
    wake_context(container_of(cb, struct wait_item, cb)->context);
}

static void item_filled(wait_entry_t* entry) {
    wake_context(entry->private_data);
}

// Whether there is nothing more to wait for with this one, or an error
static int check_item(struct wait_item* item, u32 flags) {
    if (!item->fence) {
        mutex_lock(&item->syncobj->lock);
        struct dma_fence* fence = get_fence(item->syncobj, item->point);
        mutex_unlock(&item->syncobj->lock);

        if (IS_ERR(fence)) return PTR_ERR(fence);

        if (!fence)
            return flags & (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) ? 0
                                                                                                          : -EINVAL;

        item->fence = fence;
    }

    if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) return 1;

    if (!item->has_callback) {
        if (dma_fence_add_callback(item->fence, &item->cb, item_signaled)) return 1;
        item->has_callback = true;
    }

    return dma_fence_is_signaled(item->fence);
}

static int wait_items(struct wait_item* items, u32 count, u32 flags, i64 timeout, u32* first) {
    struct wait_context context = { 0 };
    u64 deadline = 0;
    int result = 0;

    init_waitqueue_head(&context.wait);

    if (timeout != INT64_MAX) {
        i64 left = timeout - (i64)ktime_get_ns();

        deadline = left > 0 ? timer_ticks() + ns_to_ticks(left) + 1 : 1;
    }

    for (u32 i = 0; i < count; i++) {
        items[i].context = &context;
        init_wait_entry(&items[i].entry);
        items[i].entry.func = item_filled;
        items[i].entry.private_data = &context;
        items[i].entry.task = NULL;
        add_wait_queue(&items[i].syncobj->wait, &items[i].entry);
    }

    for (;;) {
        u32 done = 0;

        __atomic_store_n(&context.woken, false, __ATOMIC_SEQ_CST);

        for (u32 i = 0; i < count; i++) {
            result = check_item(&items[i], flags);

            if (result < 0) goto out;

            if (result && !done++)
                *first = i;
        }

        result = 0;

        if (done == count || (done && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL))) break;

        if (deadline && (i64)(deadline - timer_ticks()) <= 0) {
            result = -ETIME;
            break;
        }

        result = wait_event_interruptible_deadline(context.wait, __atomic_load_n(&context.woken, __ATOMIC_ACQUIRE),
                                                   deadline);

        // Look once more at the end
        if (result && result != -ETIME) break;
    }

out:
    for (u32 i = 0; i < count; i++) {
        remove_wait_queue(&items[i].syncobj->wait, &items[i].entry);

        if (items[i].has_callback)
            dma_fence_remove_callback(items[i].fence, &items[i].cb);

        dma_fence_put(items[i].fence);
    }

    return result;
}

static void put_syncobjs(struct drm_syncobj** list, u32 count) {
    for (u32 i = 0; i < count; i++)
        drm_syncobj_put(list[i]);

    kfree(list);
}

#define MAX_HANDLES 65536

static void* copy_array(u64 user, u32 count, usize size) {
    if (count > MAX_HANDLES) return ERR_PTR(-EINVAL);

    void* copy = kmalloc(count * size);

    if (!copy) return ERR_PTR(-ENOMEM);

    if (copy_from_user(copy, user_ptr(user), count * size)) {
        kfree(copy);
        return ERR_PTR(-EFAULT);
    }

    return copy;
}

static struct drm_syncobj** find_syncobjs(struct drm_file* file, u64 user, u32 count) {
    u32* handles = copy_array(user, count, sizeof(*handles));

    if (IS_ERR(handles)) return (void*)handles;

    struct drm_syncobj** list = kzalloc(count * sizeof(*list));

    for (u32 i = 0; list && i < count; i++) {
        list[i] = drm_syncobj_find(file, handles[i]);

        if (!list[i]) {
            put_syncobjs(list, i);
            list = ERR_PTR(-ENOENT);
            break;
        }
    }

    kfree(handles);

    return list ? list : ERR_PTR(-ENOMEM);
}

static int wait_syncobjs(struct drm_file* file, u64 handles, u64 points, u32 count, u32 flags, i64 timeout,
                         u32* first) {
    if (!count) return 0;

    struct drm_syncobj** list = find_syncobjs(file, handles, count);

    if (IS_ERR(list)) return PTR_ERR(list);

    struct wait_item* items = kzalloc(count * sizeof(*items));
    u64* values = points ? copy_array(points, count, sizeof(*values)) : NULL;
    int result = !items ? -ENOMEM : IS_ERR(values) ? PTR_ERR(values) : 0;

    if (!result) {
        for (u32 i = 0; i < count; i++) {
            items[i].syncobj = list[i];
            items[i].point = values ? values[i] : 0;
        }

        result = wait_items(items, count, flags, timeout, first);
    }

    if (!IS_ERR(values))
        kfree(values);

    kfree(items);
    put_syncobjs(list, count);

    return result;
}

int drm_syncobj_wait_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_wait* args = data;

    (void)dev;

    if (args->flags & ~(u32)(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                             DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)) return -EINVAL;

    return wait_syncobjs(file, args->handles, 0, args->count_handles, args->flags, args->timeout_nsec,
                         &args->first_signaled);
}

int drm_syncobj_timeline_wait_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_timeline_wait* args = data;

    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    if (args->flags & ~15U) return -EINVAL;

    return wait_syncobjs(file, args->handles, args->points, args->count_handles, args->flags, args->timeout_nsec,
                         &args->first_signaled);
}

int drm_syncobj_eventfd_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_eventfd* args = data;

    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    if (args->flags & ~(u32)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE || args->pad) return -EINVAL;

    struct drm_syncobj* syncobj = drm_syncobj_find(file, args->handle);

    if (!syncobj) return -ENOENT;

    struct file* event = fget(args->fd);
    struct sync_eventfd* entry = kzalloc(sizeof(*entry));
    int error = !event ? -EBADF : !is_eventfd(event) ? -EINVAL : !entry ? -ENOMEM : 0;

    if (error) {
        fput(event);
        kfree(entry);
        drm_syncobj_put(syncobj);
        return error;
    }

    entry->point = args->point;
    entry->available = args->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
    entry->file = event;
    INIT_LIST_HEAD(&entry->node);
    init_work(&entry->work, free_eventfd);

    mutex_lock(&syncobj->lock);

    struct dma_fence* fence = get_fence(syncobj, args->point);

    if (IS_ERR(fence)) {
        error = PTR_ERR(fence);
        free_eventfd(&entry->work);
    } else if (fence) {
        arm_eventfd(entry, fence);
    } else {
        list_add_tail(&entry->node, &syncobj->eventfds);
    }

    mutex_unlock(&syncobj->lock);
    drm_syncobj_put(syncobj);

    return error;
}

// Changes by programs ------------------------------------------------------------------------------------

static int wait_for_fence(struct drm_file* file, u32 handle, u64 point, u32 flags, struct dma_fence** fence) {
    int error = drm_syncobj_find_fence(file, handle, point, fence);

    if (error != -EINVAL || !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) return error;

    struct wait_item item = { .syncobj = drm_syncobj_find(file, handle), .point = point };
    u32 first;

    if (!item.syncobj) return -ENOENT;

    error = wait_items(&item, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, INT64_MAX, &first);
    drm_syncobj_put(item.syncobj);

    return error ? error : drm_syncobj_find_fence(file, handle, point, fence);
}

int drm_syncobj_transfer_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_transfer* args = data;
    struct dma_fence* fence;

    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    if (args->pad || args->flags & ~(u32)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) return -EINVAL;

    int error = wait_for_fence(file, args->src_handle, args->src_point, args->flags, &fence);

    if (error) return error;

    struct drm_syncobj* target = drm_syncobj_find(file, args->dst_handle);

    if (!target)
        error = -ENOENT;
    else if (args->dst_point)
        error = drm_syncobj_add_point(target, fence, args->dst_point);
    else
        drm_syncobj_replace_fence(target, fence);

    drm_syncobj_put(target);
    dma_fence_put(fence);

    return error;
}

static int change_all(struct drm_file* file, void* data, struct dma_fence* fence) {
    struct drm_syncobj_array* args = data;

    if (args->pad || !args->count_handles) return -EINVAL;

    struct drm_syncobj** list = find_syncobjs(file, args->handles, args->count_handles);

    if (IS_ERR(list)) return PTR_ERR(list);

    for (u32 i = 0; i < args->count_handles; i++)
        drm_syncobj_replace_fence(list[i], fence);

    put_syncobjs(list, args->count_handles);

    return 0;
}

int drm_syncobj_reset_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    (void)dev;

    return change_all(file, data, NULL);
}

int drm_syncobj_signal_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct dma_fence* stub = dma_fence_get_stub();
    int error = change_all(file, data, stub);

    (void)dev;
    dma_fence_put(stub);

    return error;
}

int drm_syncobj_timeline_signal_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_timeline_array* args = data;

    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    if (args->flags || !args->count_handles) return -EINVAL;

    struct drm_syncobj** list = find_syncobjs(file, args->handles, args->count_handles);

    if (IS_ERR(list)) return PTR_ERR(list);

    u64* points = args->points ? copy_array(args->points, args->count_handles, sizeof(*points)) : NULL;
    struct dma_fence* stub = dma_fence_get_stub();
    int error = IS_ERR(points) ? PTR_ERR(points) : 0;

    for (u32 i = 0; !error && i < args->count_handles; i++)
        error = drm_syncobj_add_point(list[i], stub, points ? points[i] : 0);

    if (!IS_ERR(points))
        kfree(points);

    dma_fence_put(stub);
    put_syncobjs(list, args->count_handles);

    return error;
}

int drm_syncobj_query_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_syncobj_timeline_array* args = data;

    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    if (args->flags & ~(u32)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED || !args->count_handles) return -EINVAL;

    struct drm_syncobj** list = find_syncobjs(file, args->handles, args->count_handles);

    if (IS_ERR(list)) return PTR_ERR(list);

    int error = 0;

    for (u32 i = 0; !error && i < args->count_handles; i++) {
        mutex_lock(&list[i]->lock);
        remove_reached(list[i]);

        u64 value = args->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED ? list[i]->last : list[i]->reached;

        mutex_unlock(&list[i]->lock);
        error = put_user(value, (u64*)user_ptr(args->points) + i);
    }

    put_syncobjs(list, args->count_handles);

    return error;
}
