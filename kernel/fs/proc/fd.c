#include "internal.h"

// /proc/PID/fd: links to the open files, and fdinfo: what is known about them

// Looks at an open file without a reference: dropping the last one could close
// it, and that is not possible with vfs_lock held
static bool peek_file(struct task_struct* task, int fd, struct path* path, u32* open_flags) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct files_struct* files = task->files;
    struct file* file = NULL;

    if (files && fd >= 0 && fd < VFS_MAX_FDS) {
        lock_acquire(&files->lock);
        file = files->fd[fd];

        if (file) {
            *open_flags = file->flags;

            if (path) {
                *path = file->path;
                path_get(path);
            }
        }

        lock_release(&files->lock);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return file;
}

static int fd_link(struct task_struct* task, int fd, struct path* out) {
    u32 flags;

    return peek_file(task, fd, out, &flags) ? 0 : -ENOENT;
}

// The permissions of the link are how the file was opened
static mode_t link_mode(u32 flags) {
    u32 access = flags & O_ACCMODE;

    if (flags & O_PATH) return S_IFLNK;

    return S_IFLNK | 0100 | (access != O_WRONLY ? 0400 : 0) | (access != O_RDONLY ? 0200 : 0);
}

static int show_fdinfo(struct seq_file* m, void* data) {
    struct inode* inode = data;
    int fd = PROC_I(inode)->fd;
    struct task_struct* task = proc_get_task(inode);
    struct files_struct* files = task ? get_task_files(task) : NULL;
    struct file* file = files ? files_get(files, fd) : NULL;
    bool cloexec = file && files->cloexec[fd];

    if (files)
        put_files(files);
    if (task)
        put_task_struct(task);
    if (!file) return -ENOENT;

    seq_printf(m, "pos:\t%lld\nflags:\t0%o\nmnt_id:\t%u\nino:\t%llu\n", (i64)file->pos,
               file->flags | (cloexec ? O_CLOEXEC : 0), file->path.mnt ? file->path.mnt->id : 0, file->inode->ino);

    if (file->f_op && file->f_op->show_fdinfo)
        file->f_op->show_fdinfo(m, file);

    fput(file);

    return 0;
}

static int fdinfo_open(struct inode* inode, struct file* file) {
    struct task_struct* task = proc_get_task(inode);
    if (!task) return -ESRCH;

    bool allowed = ptrace_may_access(task, PTRACE_MODE_READ | PTRACE_MODE_FSCREDS);

    put_task_struct(task);

    return allowed ? single_open(file, show_fdinfo, inode) : -EACCES;
}

static const struct file_operations fdinfo_file_fops = {
    .open = fdinfo_open,
    .release = single_release,
    .read = seq_read,
    .llseek = seq_lseek,
};

static const struct proc_entry fd_entry = { .name = "", .mode = S_IFLNK | 0700, .get_link = fd_link };
static const struct proc_entry fdinfo_entry = { .name = "", .mode = S_IFREG | 0444, .fops = &fdinfo_file_fops };

static int lookup(struct inode* dir, cstr name, const struct proc_entry* entry, struct inode** out) {
    int fd = proc_parse_number(name);
    struct task_struct* task = proc_get_task(dir);
    if (!task) return -ENOENT;

    int result = -ENOENT;
    u32 flags;

    if (peek_file(task, fd, NULL, &flags)) {
        *out = proc_new_inode(dir->sb, entry, task, fd);
        result = *out ? 0 : -ENOMEM;

        if (*out && S_ISLNK(entry->mode)) {
            (*out)->mode = link_mode(flags);
            (*out)->size = 64;
        }
    }

    put_task_struct(task);

    return result;
}

static int fd_lookup(struct inode* dir, cstr name, struct inode** out) {
    return lookup(dir, name, &fd_entry, out);
}

static int fdinfo_lookup(struct inode* dir, cstr name, struct inode** out) {
    return lookup(dir, name, &fdinfo_entry, out);
}

static bool fd_revalidate(struct inode* dir, cstr name, struct inode* inode) {
    if (!proc_task_revalidate(dir, name, inode)) return false;

    struct task_struct* task = proc_get_task(inode);
    if (!task) return false;

    u32 flags;
    bool open = peek_file(task, PROC_I(inode)->fd, NULL, &flags);

    if (open && S_ISLNK(inode->mode))
        inode->mode = link_mode(flags);

    put_task_struct(task);

    return open;
}

static int fd_iterate(struct file* dir, struct dirent* out) {
    if (proc_dot_entries(dir, out)) return 1;

    struct task_struct* task = proc_get_task(dir->inode);
    if (!task) return 0;

    int fd = dir->pos - 2;
    u32 flags;

    while (fd < VFS_MAX_FDS && !peek_file(task, fd, NULL, &flags))
        fd++;

    put_task_struct(task);

    if (fd >= VFS_MAX_FDS) return 0;

    char name[16];

    snprintf(name, sizeof(name), "%d", fd);

    return proc_dirent(dir, out, name, PROC_I(dir->inode)->entry->fops == &proc_fd_fops ? S_IFLNK : S_IFREG, fd + 3);
}

// A process can always see its own files, even when it changed its user
static int fd_permission(struct inode* inode, int mask) {
    if (PROC_I(inode)->pid == current->tgid || PROC_I(inode)->pid == current->pid) return 0;

    if (capable_wrt_inode(inode, CAP_DAC_OVERRIDE)) return 0;

    mode_t bits = current->cred.fsuid == inode->uid ? inode->mode >> 6 : in_group(inode->gid) ? inode->mode >> 3 : inode->mode;

    return (bits & mask) == (mode_t)mask ? 0 : -EACCES;
}

const struct inode_operations proc_fd_iops = {
    .lookup = fd_lookup,
    .revalidate = fd_revalidate,
    .permission = fd_permission,
};
const struct inode_operations proc_fdinfo_iops = {
    .lookup = fdinfo_lookup,
    .revalidate = fd_revalidate,
    .permission = fd_permission,
};
const struct file_operations proc_fd_fops = { .iterate = fd_iterate };
const struct file_operations proc_fdinfo_fops = { .iterate = fd_iterate };
