#include <nucleus/errno.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/proc/nsproxy.h>
#include <nucleus/proc/pidfd.h>
#include <nucleus/proc/sched.h>

static short pidfd_poll(struct file* file, poll_table_t* table) {
    struct signal_struct* signal = file->private_data;

    poll_wait(file, &signal->wait_exit, table);

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* leader = signal->leader;
    bool ended = !leader || (leader->exit_state && signal->nr_threads == 1);

    lock_release_irqrestore(&tasklist_lock, flags);

    return ended ? POLLIN | POLLRDNORM | (leader ? 0 : POLLHUP) : 0;
}

static void pidfd_release(struct inode* inode, struct file* file) {
    (void)inode;
    put_signal_struct(file->private_data);
}

static void pidfd_show(struct seq_file* m, struct file* file) {
    struct signal_struct* signal = file->private_data;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t pid = signal->leader ? pid_vnr(signal->leader->pid) : -1;

    lock_release_irqrestore(&tasklist_lock, flags);
    seq_printf(m, "Pid:\t%d\nNSpid:\t%d\n", pid, pid);
}

static const struct file_operations pidfd_fops = {
    .poll = pidfd_poll,
    .release = pidfd_release,
    .show_fdinfo = pidfd_show,
};

struct file* pidfd_file(struct signal_struct* signal, u32 flags) {
    struct file* file = anon_inode_getfile("pidfd", &pidfd_fops, signal, O_RDWR | (flags & O_NONBLOCK));

    if (file)
        __atomic_add_fetch(&signal->count, 1, __ATOMIC_RELAXED);

    return file;
}

struct signal_struct* pidfd_process(const struct file* file) {
    return file->f_op == &pidfd_fops ? file->private_data : NULL;
}

i64 pidfd_open(struct task_struct* task, u32 flags) {
    struct file* file = pidfd_file(task->signal, flags);
    if (!file) return -ENOMEM;

    int fd = fd_install(file, 0, true);

    if (fd < 0)
        fput(file);

    return fd;
}

pid_t pidfd_pid(int fd, bool* nonblock) {
    struct file* file = fget(fd);
    struct signal_struct* signal = file ? pidfd_process(file) : NULL;
    pid_t pid = -EBADF;

    if (signal) {
        u64 flags = lock_acquire_irqsave(&tasklist_lock);

        pid = signal->leader ? signal->leader->pid : 0;
        lock_release_irqrestore(&tasklist_lock, flags);
        *nonblock = file->flags & O_NONBLOCK;
    }

    fput(file);

    return pid;
}
