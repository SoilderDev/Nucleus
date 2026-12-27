#include <nucleus/kernel.h>
#include <nucleus/mem/slab.h>
#include <nucleus/time/timer.h>
#include <nucleus/fs/vfs.h>

struct poll_entry {
    wait_entry_t wait;
    wait_queue_head_t* wq;
    struct poll_entry* next;
};

static void poll_wake(wait_entry_t* entry) {
    poll_table_t* table = entry->private_data;

    // The wait queue wakes the task after this
    __atomic_store_n(&entry->woken, true, __ATOMIC_RELEASE);
    __atomic_store_n(&table->woken, true, __ATOMIC_RELEASE);
}

void poll_wait(struct file* file, wait_queue_head_t* wq, poll_table_t* table) {
    if (!table || !wq) return;

    if (table->queue_proc) {
        table->queue_proc(file, wq, table);
        return;
    }

    struct poll_entry* entry = kmalloc(sizeof(*entry));

    if (!entry) {
        table->error = -ENOMEM;
        return;
    }

    init_wait_entry(&entry->wait);
    entry->wait.func = poll_wake;
    entry->wait.private_data = table;
    entry->wq = wq;
    entry->next = table->entries;
    table->entries = entry;

    add_wait_queue(wq, &entry->wait);
}

static void poll_free(poll_table_t* table) {
    while (table->entries) {
        struct poll_entry* entry = table->entries;

        table->entries = entry->next;
        remove_wait_queue(entry->wq, &entry->wait);
        kfree(entry);
    }
}

static int poll_scan(pollfd_t* fds, struct file** files, usize count, poll_table_t* table) {
    int ready = 0;

    for (usize i = 0; i < count; i++) {
        struct file* file = files[i];

        fds[i].revents = 0;

        if (fds[i].fd < 0)
            continue;

        if (!file) {
            fds[i].revents = POLLNVAL;
        } else {
            short mask = file->f_op && file->f_op->poll ? file->f_op->poll(file, table) : DEFAULT_POLLMASK;

            fds[i].revents = mask & (fds[i].events | POLLERR | POLLHUP);
        }

        if (fds[i].revents)
            ready++;
    }

    return ready;
}

// Returns -ERESTARTSYS if a signal arrives first
int vfs_poll(pollfd_t* fds, usize count, i64 timeout_ms) {
    if ((!fds && count) || count > VFS_MAX_FDS) return -EINVAL;

    struct file** files = NULL;

    if (count) {
        files = kcalloc(count, sizeof(*files));
        if (!files) return -ENOMEM;
    }

    for (usize i = 0; i < count; i++)
        files[i] = fget(fds[i].fd);

    poll_table_t table = { 0 };
    u64 deadline = timeout_ms > 0 ? timer_ticks() + timeout_ms : 0;
    int ready = poll_scan(fds, files, count, timeout_ms ? &table : NULL);

    int error = 0;

    while (!ready && !table.error && timeout_ms) {
        error = wait_sleep_interruptible(&table.woken, deadline);
        if (error) break;

        __atomic_store_n(&table.woken, false, __ATOMIC_SEQ_CST);

        ready = poll_scan(fds, files, count, NULL);

        if (deadline && timer_ticks() >= deadline)
            break;
    }

    poll_free(&table);

    for (usize i = 0; i < count; i++)
        fput(files[i]);

    kfree(files);

    if (ready) return ready;

    return table.error ? table.error : error;
}
