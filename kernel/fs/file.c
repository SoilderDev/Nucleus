#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/fs/fsnotify.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/dev/device.h>
#include <nucleus/mem/pagemap.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

#define SETFL_MASK (O_APPEND | O_NONBLOCK | O_DIRECT)

struct file* alloc_file(struct inode* inode, const struct file_operations* fops, u32 flags) {
    struct file* file = kzalloc(sizeof(*file));
    if (!file) return NULL;

    u32 access = flags & O_ACCMODE;

    file->inode = ihold(inode);
    file->f_op = fops;
    file->flags = flags;
    file->mode = flags & O_PATH ? 0 :
                 access == O_RDONLY ? FMODE_READ :
                 access == O_WRONLY ? FMODE_WRITE : FMODE_READ | FMODE_WRITE;
    file->count = 1;
    mutex_init(&file->pos_lock);
    INIT_LIST_HEAD(&file->epitems);

    return file;
}

int pseudo_path(struct inode* inode, cstr name, struct path* out) {
    char full[64];

    snprintf(full, sizeof(full), "%s:[%llu]", name, inode->ino);

    struct dentry* dentry = d_alloc(NULL, full, inode);

    if (!dentry) {
        iput(inode);
        return -ENOMEM;
    }

    *out = (struct path) { &pseudo_mount, dentry };
    __atomic_add_fetch(&pseudo_mount.count, 1, __ATOMIC_RELAXED);

    return 0;
}

struct file* alloc_file_pseudo(struct inode* inode, const struct file_operations* fops, u32 flags, cstr name) {
    char full[VFS_NAME_MAX];
    struct file* file = alloc_file(inode, fops, flags);
    if (!file) return NULL;

    if (strchr(name, ':') || strchr(name, '/'))
        snprintf(full, sizeof(full), "%s", name);
    else
        snprintf(full, sizeof(full), "%s:[%llu]", name, inode->ino);

    struct dentry* dentry = d_alloc(NULL, full, ihold(inode));

    if (!dentry) {
        iput(inode);
        iput(inode);
        kfree(file);
        return NULL;
    }

    file->path = (struct path) { &pseudo_mount, dentry };
    __atomic_add_fetch(&pseudo_mount.count, 1, __ATOMIC_RELAXED);

    return file;
}

static struct super_block anon_sb = { .next_ino = 1, .magic = 0x09041934, .dev = MKDEV(0, 0xFFFF1) };

struct file* anon_inode_getfile(cstr name, const struct file_operations* fops, void* private_data, u32 flags) {
    char full[64];
    struct inode* inode = new_inode(&anon_sb, 0600);
    if (!inode) return NULL;

    snprintf(full, sizeof(full), strchr(name, '/') ? "%s" : "anon_inode:[%s]", name);

    struct file* file = alloc_file_pseudo(inode, fops, flags & (O_ACCMODE | O_NONBLOCK), full);

    iput(inode);

    if (file)
        file->private_data = private_data;

    return file;
}

int anon_inode_getfd(cstr name, const struct file_operations* fops, void* private_data, u32 flags) {
    struct file* file = anon_inode_getfile(name, fops, private_data, flags);
    if (!file) return -ENOMEM;

    int fd = fd_install(file, 0, flags & O_CLOEXEC);

    if (fd < 0) {
        // The caller frees the object
        file->f_op = NULL;
        fput(file);
    }

    return fd;
}

static void free_file(struct file* file) {
    if (file->writer)
        __atomic_sub_fetch(&file->inode->sb->writers, 1, __ATOMIC_RELEASE);

    path_put(&file->path);
    iput(file->inode);
    kfree(file);
}

void fput(struct file* file) {
    if (!file || __atomic_sub_fetch(&file->count, 1, __ATOMIC_ACQ_REL)) return;

    if (!list_empty(&file->epitems))
        eventpoll_release(file);

    locks_remove_file(file);
    fsnotify_file(file, file->mode & FMODE_WRITE ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);

    if (file->f_op && file->f_op->release)
        file->f_op->release(file->inode, file);

    free_file(file);
}

struct file* get_file(struct file* file) {
    __atomic_add_fetch(&file->count, 1, __ATOMIC_RELAXED);
    return file;
}

struct file* fget(int fd) {
    return files_get(current->files, fd);
}

struct file* files_get(struct files_struct* files, int fd) {
    if (fd < 0 || fd >= VFS_MAX_FDS) return NULL;

    u64 flags = lock_acquire_irqsave(&files->lock);
    struct file* file = files->fd[fd];

    if (file)
        get_file(file);

    lock_release_irqrestore(&files->lock, flags);

    return file;
}

void task_set_files(struct files_struct* files) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct files_struct* old = current->files;

    current->files = files;
    lock_release_irqrestore(&tasklist_lock, flags);
    put_files(old);
}

void task_set_fs(struct fs_struct* fs) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct fs_struct* old = current->fs;

    current->fs = fs;
    lock_release_irqrestore(&tasklist_lock, flags);
    put_fs(old);
}

struct files_struct* get_task_files(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct files_struct* files = task->files;

    if (files)
        __atomic_add_fetch(&files->count, 1, __ATOMIC_RELAXED);

    lock_release_irqrestore(&tasklist_lock, flags);

    return files;
}

struct fs_struct* get_task_fs(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct fs_struct* fs = task->fs;

    if (fs)
        __atomic_add_fetch(&fs->count, 1, __ATOMIC_RELAXED);

    lock_release_irqrestore(&tasklist_lock, flags);

    return fs;
}

static int fd_limit(void) {
    u64 limit = rlimit(RLIMIT_NOFILE);

    return limit < VFS_MAX_FDS ? limit : VFS_MAX_FDS;
}

int fd_install(struct file* file, int min_fd, bool cloexec) {
    int limit = fd_limit();

    if (min_fd < 0 || min_fd >= limit) return min_fd ? -EINVAL : -EMFILE;

    struct files_struct* files = current->files;
    int result = -EMFILE;
    u64 flags = lock_acquire_irqsave(&files->lock);

    for (int fd = min_fd; fd < limit; fd++) {
        if (!files->fd[fd]) {
            files->fd[fd] = file;
            files->cloexec[fd] = cloexec;
            result = fd;
            break;
        }
    }

    lock_release_irqrestore(&files->lock, flags);

    return result;
}

struct files_struct* dup_files(struct files_struct* old) {
    struct files_struct* files = kzalloc(sizeof(*files));
    if (!files) return NULL;

    files->count = 1;
    lock_init(&files->lock);

    u64 flags = lock_acquire_irqsave(&old->lock);

    for (int fd = 0; fd < VFS_MAX_FDS; fd++) {
        if (!old->fd[fd])
            continue;

        files->fd[fd] = get_file(old->fd[fd]);
        files->cloexec[fd] = old->cloexec[fd];
    }

    lock_release_irqrestore(&old->lock, flags);

    return files;
}

static int close_file(struct files_struct* files, struct file* file) {
    int result = file->f_op && file->f_op->flush ? file->f_op->flush(file) : 0;

    locks_remove_posix(file, files);
    fput(file);

    return result;
}

void put_files(struct files_struct* files) {
    if (!files || __atomic_sub_fetch(&files->count, 1, __ATOMIC_ACQ_REL)) return;

    for (int fd = 0; fd < VFS_MAX_FDS; fd++) {
        if (files->fd[fd])
            close_file(files, files->fd[fd]);
    }

    kfree(files);
}

struct fs_struct* dup_fs(struct fs_struct* old) {
    struct fs_struct* fs = kzalloc(sizeof(*fs));
    if (!fs) return NULL;

    fs->count = 1;
    vfs_lock_acquire();

    fs->root = old->root;
    fs->pwd = old->pwd;
    fs->umask = old->umask;
    path_get(&fs->root);
    path_get(&fs->pwd);

    vfs_lock_release();

    return fs;
}

void put_fs(struct fs_struct* fs) {
    if (!fs || __atomic_sub_fetch(&fs->count, 1, __ATOMIC_ACQ_REL)) return;

    path_put(&fs->root);
    path_put(&fs->pwd);
    kfree(fs);
}

// Closes every descriptor marked close-on-exec
void files_close_on_exec(struct files_struct* files) {
    for (int fd = 0; fd < VFS_MAX_FDS; fd++) {
        struct file* file = NULL;
        u64 flags = lock_acquire_irqsave(&files->lock);

        if (files->cloexec[fd]) {
            file = files->fd[fd];
            files->fd[fd] = NULL;
            files->cloexec[fd] = false;
        }

        lock_release_irqrestore(&files->lock, flags);

        if (file)
            close_file(files, file);
    }
}

int dir_get(int dirfd, cstr name, struct file** dir) {
    *dir = NULL;

    if (dirfd == AT_FDCWD || (name && *name == '/')) return 0;

    struct file* file = fget(dirfd);
    if (!file) return -EBADF;

    // An empty name stands for the descriptor itself, where that is allowed
    if (!file->path.dentry || (name && *name && !S_ISDIR(file->inode->mode))) {
        fput(file);
        return -ENOTDIR;
    }

    *dir = file;
    return 0;
}

struct path dir_path(struct file* dir) {
    return dir ? dir->path : current->fs->pwd;
}

int mnt_want_write(const struct path* path) {
    return (path->mnt->flags & MS_RDONLY) || (path->mnt->sb->flags & SB_RDONLY) ? -EROFS : 0;
}

i64 current_time(void) {
    return ktime_get_real_ns();
}

// Creates the file that a dangling symlink points to
static int create_through_link(const struct path* base, cstr name, mode_t mode, int depth, struct path* out) {
    struct path link, parent;
    char last[VFS_NAME_MAX + 1];

    if (path_lookup(base, name, false, &link) || !S_ISLNK(link.dentry->inode->mode))
        return path_create(base, name, mode, 0, NULL, out);

    if (depth > 8) return -ELOOP;

    int result = path_parent(base, name, &parent, last);
    if (result < 0) return result;

    struct inode* inode = link.dentry->inode;
    char* target = kmalloc(VFS_PATH_MAX);
    if (!target) return -ENOMEM;

    ssize_t size = inode->i_op->readlink(inode, target, VFS_PATH_MAX - 1);

    if (size >= 0) {
        target[size] = '\0';
        result = create_through_link(&parent, target, mode, depth + 1, out);
    } else {
        result = size;
    }

    kfree(target);

    return result;
}

static int open_path(const struct path* base, cstr name, u32 flags, mode_t mode, struct path* out, bool* created) {
    struct path path;
    bool follow = !(flags & O_NOFOLLOW) && !((flags & O_CREAT) && (flags & O_EXCL));
    int result = path_lookup(base, name, follow, &path);

    *created = false;

    if (result == -ENOENT && (flags & O_CREAT)) {
        mode = S_IFREG | (mode & 07777 & ~current->fs->umask);
        result = follow ? create_through_link(base, name, mode, 0, &path)
                        : path_create(base, name, mode, 0, NULL, &path);
        *created = !result;
    } else if (!result && (flags & O_CREAT) && (flags & O_EXCL)) {
        result = -EEXIST;
    }

    if (result < 0) return result;

    struct inode* inode = path.dentry->inode;
    u32 access = flags & O_ACCMODE;
    bool writing = access != O_RDONLY || (flags & O_TRUNC);

    if ((flags & O_DIRECTORY) && !S_ISDIR(inode->mode)) return -ENOTDIR;

    if (flags & O_PATH) {
        *out = path;
        return 0;
    }

    if (S_ISLNK(inode->mode)) return -ELOOP;
    if (S_ISSOCK(inode->mode)) return -ENXIO;
    if (S_ISDIR(inode->mode) && (writing || (flags & O_CREAT))) return -EISDIR;

    bool device = S_ISCHR(inode->mode) || S_ISBLK(inode->mode);

    if (device && (path.mnt->flags & MS_NODEV)) return -EACCES;

    if (writing && !device && !S_ISFIFO(inode->mode)) {
        result = mnt_want_write(&path);
        if (result < 0) return result;
    }

    if (!*created) {
        int mask = 0;

        if (flags & FMODE_EXEC) {
            if (!S_ISREG(inode->mode) || (path.mnt->flags & MS_NOEXEC)) return -EACCES;

            mask |= MAY_EXEC;
        } else if (access != O_WRONLY) {
            mask |= MAY_READ;
        }

        if (writing)
            mask |= MAY_WRITE;

        result = inode_permission(inode, mask);
        if (result < 0) return result;

        if (writing && (inode->flags & S_APPEND) && (!(flags & O_APPEND) || (flags & O_TRUNC))) return -EPERM;
    }

    *out = path;
    return 0;
}

static int truncate_inode(struct inode* inode, off_t size) {
    if (S_ISDIR(inode->mode)) return -EISDIR;
    if (!S_ISREG(inode->mode) || size < 0) return -EINVAL;
    if (!inode->i_op || !inode->i_op->truncate) return -EPERM;
    if (inode->flags & (S_APPEND | S_IMMUTABLE)) return -EPERM;

    int result = inode->i_op->truncate(inode, size);

    if (!result)
        unmap_mapping_range(inode, size);

    return result;
}

static bool can_be_direct(struct inode* inode) {
    return S_ISREG(inode->mode) || S_ISBLK(inode->mode);
}

int filp_open(int dirfd, cstr name, u32 flags, mode_t mode, struct file** out) {
    struct path path;
    struct file* dir;
    bool created = false;

    if ((flags & O_TMPFILE) == O_TMPFILE) return -EOPNOTSUPP;

    // The other flags have no meaning for a descriptor that only names a file
    if (flags & O_PATH)
        flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);

    result = open_path(&base, name, flags, mode, &path, &created);

    if (!result)
        path_get(&path);

    vfs_lock_release();
    fput(dir);

    if (result < 0) return result;

    struct inode* inode = path.dentry->inode;
    const struct file_operations* fops = inode->i_fop;

    if (flags & O_PATH)
        fops = NULL;
    else if (S_ISCHR(inode->mode))
        fops = &def_chr_fops;
    else if (S_ISBLK(inode->mode))
        fops = &def_blk_fops;
    else if (S_ISFIFO(inode->mode))
        fops = &fifo_fops;

    if ((flags & O_DIRECT) && !can_be_direct(inode)) {
        path_put(&path);
        return -EINVAL;
    }

    struct file* file = alloc_file(inode, fops, flags & ~(O_CREAT | O_NOCTTY | O_TRUNC | O_CLOEXEC));

    if (!file) {
        path_put(&path);
        return -ENOMEM;
    }

    file->path = path;

    if (file->f_op && file->f_op->open) {
        result = file->f_op->open(inode, file);

        if (result < 0) {
            free_file(file);
            return result;
        }
    }

    // Only block devices want to know
    file->flags &= ~O_EXCL;

    if ((file->mode & FMODE_WRITE) && S_ISREG(inode->mode)) {
        __atomic_add_fetch(&inode->sb->writers, 1, __ATOMIC_ACQUIRE);
        file->writer = true;
    }

    if (inode->mapping)
        file->write_errors = inode->mapping->errors;

    if ((flags & O_TRUNC) && !created && S_ISREG(inode->mode) && inode->i_op && inode->i_op->truncate) {
        result = truncate_inode(inode, 0);

        if (result < 0) {
            fput(file);
            return result;
        }
    }

    if ((flags & O_TRUNC) && !created && S_ISREG(inode->mode))
        fsnotify_file(file, IN_MODIFY);

    fsnotify_file(file, IN_OPEN);
    *out = file;
    return 0;
}

int file_fsync(struct file* file) {
    mode_t mode = file->inode->mode;

    if (file->flags & O_PATH) return -EBADF;
    if (file->f_op && file->f_op->fsync) return file->f_op->fsync(file);

    return S_ISREG(mode) || S_ISDIR(mode) ? 0 : -EINVAL;
}

int vfs_openat(int dirfd, cstr name, u32 flags, mode_t mode) {
    struct file* file;
    int result = filp_open(dirfd, name, flags & ~FMODE_EXEC, mode, &file);

    if (result < 0) return result;

    result = fd_install(file, 0, flags & O_CLOEXEC);

    if (result < 0)
        fput(file);

    return result;
}

int vfs_open(cstr path, u32 flags, mode_t mode) {
    return vfs_openat(AT_FDCWD, path, flags, mode);
}

int vfs_close(int fd) {
    if (fd < 0 || fd >= VFS_MAX_FDS) return -EBADF;

    struct files_struct* files = current->files;
    u64 flags = lock_acquire_irqsave(&files->lock);
    struct file* file = files->fd[fd];
    files->fd[fd] = NULL;
    files->cloexec[fd] = false;
    lock_release_irqrestore(&files->lock, flags);

    return file ? close_file(files, file) : -EBADF;
}

static bool seekable_data(struct file* file) {
    return S_ISREG(file->inode->mode) || S_ISBLK(file->inode->mode);
}

bool file_seekable(struct file* file) {
    mode_t mode = file->inode->mode;

    return !S_ISFIFO(mode) && !S_ISSOCK(mode) && !(S_ISCHR(mode) && file->f_op && file->f_op->poll);
}

ssize_t file_read(struct file* file, void* buf, usize count, off_t* pos) {
    if (!(file->mode & FMODE_READ)) return -EBADF;
    if (S_ISDIR(file->inode->mode)) return -EISDIR;
    if (!file->f_op || !file->f_op->read) return -EINVAL;

    ssize_t result = file->f_op->read(file, buf, count, pos);

    if (result > 0)
        fsnotify_file(file, IN_ACCESS);

    return result;
}

ssize_t file_write(struct file* file, const void* buf, usize count, off_t* pos) {
    if (!(file->mode & FMODE_WRITE)) return -EBADF;
    if (!file->f_op || !file->f_op->write) return -EINVAL;

    ssize_t result = file->f_op->write(file, buf, count, pos);

    if (result > 0)
        fsnotify_file(file, IN_MODIFY);

    return result;
}

static ssize_t transfer(int fd, void* buf, usize count, bool writing) {
    if (!buf && count) return -EINVAL;

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    bool locked = seekable_data(file);

    if (locked)
        mutex_lock(&file->pos_lock);

    ssize_t result = writing ? file_write(file, buf, count, &file->pos)
                             : file_read(file, buf, count, &file->pos);

    if (locked)
        mutex_unlock(&file->pos_lock);

    fput(file);

    return result;
}

ssize_t vfs_read(int fd, void* buf, usize count) {
    return transfer(fd, buf, count, false);
}

ssize_t vfs_write(int fd, const void* buf, usize count) {
    return transfer(fd, (void*)buf, count, true);
}

off_t vfs_lseek(int fd, off_t offset, int whence) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    if (file->flags & O_PATH) {
        fput(file);
        return -EBADF;
    }

    off_t result;

    mutex_lock(&file->pos_lock);

    if (file->f_op && file->f_op->llseek) {
        result = file->f_op->llseek(file, offset, whence);
    } else if (!file_seekable(file)) {
        result = -ESPIPE;
    } else if (whence < SEEK_SET || whence > SEEK_END) {
        result = -EINVAL;
    } else {
        off_t base = whence == SEEK_CUR ? file->pos :
                     whence == SEEK_END ? (off_t)file->inode->size : 0;

        if (__builtin_add_overflow(base, offset, &result) || result < 0)
            result = -EINVAL;
        else
            file->pos = result;
    }

    mutex_unlock(&file->pos_lock);
    fput(file);

    return result;
}

int vfs_ioctl(int fd, u64 cmd, void* arg) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = file->f_op && file->f_op->ioctl ? file->f_op->ioctl(file, cmd, arg) : -ENOTTY;

    fput(file);

    return result;
}

int vfs_mmap_page(int fd, off_t offset, u64* phys) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = file->f_op && file->f_op->mmap ? file->f_op->mmap(file, offset, phys) : -ENODEV;

    fput(file);

    return result;
}

int file_readdir(struct file* file, struct dirent* out) {
    if (!S_ISDIR(file->inode->mode)) return -ENOTDIR;
    if (!file->f_op) return -EBADF; // O_PATH
    if (!file->f_op->iterate) return -ENOTDIR;

    vfs_lock_acquire();
    int result = file->f_op->iterate(file, out);
    vfs_lock_release();

    if (result >= 0)
        fsnotify_file(file, IN_ACCESS);

    return result;
}

int vfs_readdir(int fd, struct dirent* out) {
    if (!out) return -EINVAL;

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = file_readdir(file, out);

    fput(file);

    return result;
}

static u32 dirent_type(mode_t mode) {
    return (mode & S_IFMT) >> 12;
}

int dcache_readdir(struct file* file, struct dirent* out) {
    struct dentry* dir = file->path.dentry;
    struct dentry* entry = NULL;
    cstr name = NULL;

    off_t next = file->pos + 1;

    if (file->pos == 0) {
        entry = dir;
        name = ".";
    } else if (file->pos == 1) {
        entry = dir->parent ? dir->parent : dir;
        name = "..";
    } else {
        struct dentry* child;

        // Cookies only grow, so removing files does not make a reader skip others
        list_for_each_entry(child, &dir->children, sibling) {
            if (child->cookie >= (u64)file->pos) {
                entry = child;
                name = child->name;
                next = child->cookie + 1;
                break;
            }
        }
    }

    if (!entry) return 0;

    memset(out, 0, sizeof(*out));
    out->d_ino = entry->inode->ino;
    out->d_type = dirent_type(entry->inode->mode);
    strncpy(out->d_name, name, VFS_NAME_MAX);
    file->pos = next;

    return 1;
}

static int dup_file(int old_fd, int min_fd, bool cloexec) {
    struct file* file = fget(old_fd);
    if (!file) return -EBADF;

    int result = fd_install(file, min_fd, cloexec);

    if (result < 0)
        fput(file);

    return result;
}

int vfs_dup(int fd) {
    return dup_file(fd, 0, false);
}

int vfs_dup3(int old_fd, int new_fd, bool cloexec) {
    if (new_fd < 0 || new_fd >= fd_limit()) return -EBADF;

    struct file* file = fget(old_fd);
    if (!file) return -EBADF;

    struct files_struct* files = current->files;
    u64 flags = lock_acquire_irqsave(&files->lock);
    struct file* old = files->fd[new_fd];
    files->fd[new_fd] = file;
    files->cloexec[new_fd] = cloexec;
    lock_release_irqrestore(&files->lock, flags);

    if (old)
        close_file(files, old);

    return new_fd;
}

int vfs_dup2(int old_fd, int new_fd) {
    if (old_fd != new_fd) return vfs_dup3(old_fd, new_fd, false);

    struct file* file = fget(old_fd);

    fput(file);

    return file ? new_fd : -EBADF;
}

int vfs_fcntl(int fd, int cmd, u64 arg) {
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
        if (arg >= (u64)fd_limit()) return -EINVAL;
        return dup_file(fd, arg, cmd == F_DUPFD_CLOEXEC);
    }

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    struct files_struct* files = current->files;
    int result = 0;

    switch (cmd) {
    case F_GETFD:
        result = files->cloexec[fd] ? FD_CLOEXEC : 0;
        break;
    case F_SETFD:
        files->cloexec[fd] = arg & FD_CLOEXEC;
        break;
    case F_GETFL:
        result = file->flags;

        // Reported by every 64-bit Linux kernel
        if (!(file->flags & O_PATH))
            result |= O_LARGEFILE;
        break;
    case F_SETFL:
        if ((arg & O_DIRECT) && !can_be_direct(file->inode)) {
            result = -EINVAL;
            break;
        }

        if ((file->inode->flags & S_APPEND) && !(arg & O_APPEND)) {
            result = -EPERM;
            break;
        }

        file->flags = (file->flags & ~SETFL_MASK) | (arg & SETFL_MASK);
        break;
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
        result = fcntl_lock(fd, file, cmd, (void*)arg);
        break;
    case F_GETPIPE_SZ:
    case F_SETPIPE_SZ:
        // They cannot grow, and are never smaller than asked for
        result = !is_pipe(file) ? -EBADF : cmd == F_GETPIPE_SZ || arg <= PIPE_SIZE ? PIPE_SIZE :
                 arg > 0x7FFFFFFF ? -EINVAL : -EPERM;
        break;
    case F_ADD_SEALS:
        result = memfd_add_seals(file, arg);
        break;
    case F_GET_SEALS:
        result = memfd_get_seals(file);
        break;
    default:
        result = -EINVAL;
        break;
    }

    fput(file);

    return result;
}

static void fill_stat(struct inode* inode, const struct path* path, struct kstat* st) {
    memset(st, 0, sizeof(*st));

    if (path->mnt) {
        st->mnt_id = path->mnt->id;
        st->mount_root = path->mnt->root == path->dentry;
    }

    st->flags = inode->flags;
    st->dev = inode->sb->dev;
    st->ino = inode->ino;
    st->mode = inode->mode;
    st->nlink = inode->nlink;
    st->uid = inode->uid;
    st->gid = inode->gid;
    st->rdev = inode->rdev;
    st->size = inode->size;
    st->blksize = 4096;
    st->blocks = S_ISREG(inode->mode) ? (inode->size + 4095) / 4096 * 8 : 0;

    if (inode->sb->blocksize) {
        st->blksize = inode->sb->blocksize < 4096 ? 4096 : inode->sb->blocksize;
        st->blocks = inode->blocks;
    }

    // As they will be when the file is read from the disk again
    i64 step = inode->sb->time_gran ? inode->sb->time_gran : 1;

    st->atime = inode->atime - inode->atime % step;
    st->mtime = inode->mtime - inode->mtime % step;
    st->ctime = inode->ctime - inode->ctime % step;
}

int vfs_statat(int dirfd, cstr name, int flags, struct kstat* st) {
    if (!st || !name) return -EINVAL;

    // Descriptors of pipes and sockets have no path
    if (!*name && (flags & AT_EMPTY_PATH) && dirfd != AT_FDCWD) return vfs_fstat(dirfd, st);

    struct file* dir;
    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);
    struct path path = base;

    if (*name || !(flags & AT_EMPTY_PATH))
        result = path_lookup(&base, name, !(flags & AT_SYMLINK_NOFOLLOW), &path);

    if (!result)
        fill_stat(path.dentry->inode, &path, st);

    vfs_lock_release();
    fput(dir);

    return result;
}

int vfs_stat(cstr path, struct kstat* st) {
    return vfs_statat(AT_FDCWD, path, 0, st);
}

int vfs_lstat(cstr path, struct kstat* st) {
    return vfs_statat(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, st);
}

int vfs_fstat(int fd, struct kstat* st) {
    if (!st) return -EINVAL;

    struct file* file = fget(fd);
    if (!file) return -EBADF;

    fill_stat(file->inode, &file->path, st);
    fput(file);

    return 0;
}

#define ST_RELATIME 4096

static void fill_statfs(struct inode* inode, struct mount* mnt, struct kstatfs* st) {
    struct super_block* sb = inode->sb;
    u32 flags = mnt ? mnt->flags : 0;

    memset(st, 0, sizeof(*st));
    st->type = sb->magic;
    st->namelen = VFS_NAME_MAX;
    st->flags = (flags & 0xFFF) | (flags & MS_RELATIME ? ST_RELATIME : 0) | (sb->flags & SB_RDONLY ? MS_RDONLY : 0);
    st->fsid = sb->dev;
    st->bsize = 4096;

    if (sb->s_op && sb->s_op->statfs)
        sb->s_op->statfs(sb, st);
}

int vfs_statfs(cstr name, struct kstatfs* st) {
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, name, true, &path);

    if (!result)
        fill_statfs(path.dentry->inode, path.mnt, st);

    vfs_lock_release();

    return result;
}

int vfs_fstatfs(int fd, struct kstatfs* st) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    fill_statfs(file->inode, file->path.mnt, st);
    fput(file);

    return 0;
}

int vfs_truncate(cstr name, off_t size) {
    vfs_lock_acquire();

    struct path path;
    int result = path_lookup(&current->fs->pwd, name, true, &path);

    if (!result)
        result = inode_permission(path.dentry->inode, MAY_WRITE);

    if (!result)
        result = mnt_want_write(&path);

    if (!result)
        path_get(&path);

    vfs_lock_release();

    if (!result) {
        result = truncate_inode(path.dentry->inode, size);

        if (!result)
            fsnotify_dentry(path.dentry, IN_MODIFY);

        path_put(&path);
    }

    return result;
}

int vfs_ftruncate(int fd, off_t size) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    // Linux reports a descriptor opened for reading as invalid argument here
    int result = file->flags & O_PATH ? -EBADF :
                 file->mode & FMODE_WRITE ? truncate_inode(file->inode, size) : -EINVAL;

    if (!result)
        fsnotify_file(file, IN_MODIFY);

    fput(file);

    return result;
}

int vfs_fallocate(int fd, int mode, off_t offset, off_t length) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = 0;

    if (offset < 0 || length <= 0)
        result = -EINVAL;
    else if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE) || mode == FALLOC_FL_PUNCH_HOLE)
        result = -EOPNOTSUPP;
    else if (file->flags & O_PATH || !(file->mode & FMODE_WRITE))
        result = -EBADF;
    else if (S_ISFIFO(file->inode->mode))
        result = -ESPIPE;
    else if (S_ISDIR(file->inode->mode))
        result = -EISDIR;
    else if (!S_ISREG(file->inode->mode) && !S_ISBLK(file->inode->mode))
        result = -ENODEV;
    else if (offset > INT64_MAX - length)
        result = -EFBIG;
    else if (file->inode->flags & (S_APPEND | S_IMMUTABLE))
        result = -EPERM;
    else
        result = file->f_op->fallocate ? file->f_op->fallocate(file, mode, offset, length) : -EOPNOTSUPP;

    if (!result)
        fsnotify_file(file, IN_MODIFY);

    fput(file);

    return result;
}

static int set_attributes(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    bool owner = current->cred.fsuid == inode->uid;

    if (mode != inode->mode && !inode_owner_or_capable(inode)) return -EPERM;
    if (uid != inode->uid && !capable_wrt_inode(inode, CAP_CHOWN)) return -EPERM;
    if (gid != inode->gid && !(owner && in_group(gid)) && !capable_wrt_inode(inode, CAP_CHOWN)) return -EPERM;

    if (inode->flags & (S_APPEND | S_IMMUTABLE)) return -EPERM;

    if (inode->i_op && inode->i_op->setattr) {
        int result = inode->i_op->setattr(inode, mode, uid, gid);
        if (result) return result < 0 ? result : 0;
    }

    inode->mode = mode;
    inode->uid = uid;
    inode->gid = gid;
    inode->ctime = current_time();
    mark_inode_dirty(inode);

    return 0;
}

static int change_inode(struct inode* inode, bool chmod, mode_t mode, uid_t uid, gid_t gid) {
    mutex_lock(&inode->lock);

    if (chmod) {
        mode = (inode->mode & S_IFMT) | (mode & 07777);
        uid = inode->uid;
        gid = inode->gid;
    } else {
        mode = inode->mode;

        // A new owner must not get a program that runs as the old one
        if (!S_ISDIR(mode)) {
            mode &= ~S_ISUID;

            if (mode & 010)
                mode &= ~S_ISGID;
        }

        if (uid == (uid_t)-1)
            uid = inode->uid;

        if (gid == (gid_t)-1)
            gid = inode->gid;
    }

    int result = set_attributes(inode, mode, uid, gid);

    mutex_unlock(&inode->lock);

    return result;
}

static int change_path(int dirfd, cstr name, int flags, bool chmod, mode_t mode, uid_t uid, gid_t gid) {
    struct file* dir;
    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);
    struct path path = base;

    if (*name || !(flags & AT_EMPTY_PATH))
        result = path_lookup(&base, name, !(flags & AT_SYMLINK_NOFOLLOW), &path);

    if (!result)
        result = mnt_want_write(&path);

    if (!result)
        result = change_inode(path.dentry->inode, chmod, mode, uid, gid);

    if (!result)
        fsnotify_dentry(path.dentry, IN_ATTRIB);

    vfs_lock_release();
    fput(dir);

    return result;
}

static int change_fd(int fd, bool chmod, mode_t mode, uid_t uid, gid_t gid) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = file->flags & O_PATH ? -EBADF : 0;

    if (!result && file->path.mnt)
        result = mnt_want_write(&file->path);

    if (!result)
        result = change_inode(file->inode, chmod, mode, uid, gid);

    if (!result)
        fsnotify_file(file, IN_ATTRIB);

    fput(file);

    return result;
}

int vfs_chmodat(int dirfd, cstr path, mode_t mode) {
    return change_path(dirfd, path, 0, true, mode, 0, 0);
}

int vfs_chmod(cstr path, mode_t mode) {
    return vfs_chmodat(AT_FDCWD, path, mode);
}

int vfs_fchmod(int fd, mode_t mode) {
    return change_fd(fd, true, mode, 0, 0);
}

int vfs_chownat(int dirfd, cstr path, uid_t uid, gid_t gid, int flags) {
    return change_path(dirfd, path, flags, false, 0, uid, gid);
}

int vfs_chown(cstr path, uid_t uid, gid_t gid) {
    return vfs_chownat(AT_FDCWD, path, uid, gid, 0);
}

int vfs_fchown(int fd, uid_t uid, gid_t gid) {
    return change_fd(fd, false, 0, uid, gid);
}

static int set_times(const struct path* path, i64 atime, i64 mtime, bool now) {
    struct inode* inode = path->dentry->inode;
    if (path->mnt && mnt_want_write(path)) return -EROFS;

    if (!inode_owner_or_capable(inode)) {
        if (!now) return -EPERM;
        if (inode_permission(inode, MAY_WRITE)) return -EACCES;
    }

    if (inode->flags & (S_IMMUTABLE | (now ? 0 : S_APPEND))) return -EPERM;

    if (atime != TIME_OMIT)
        inode->atime = atime;

    if (mtime != TIME_OMIT)
        inode->mtime = mtime;

    inode->ctime = current_time();
    mark_inode_dirty(inode);
    fsnotify_dentry(path->dentry, atime == TIME_OMIT ? IN_MODIFY : mtime == TIME_OMIT ? IN_ACCESS : IN_ATTRIB);

    return 0;
}

int vfs_utimesat(int dirfd, cstr name, i64 atime, i64 mtime, bool now, int flags) {
    struct file* dir;
    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    vfs_lock_acquire();

    struct path base = dir_path(dir);
    struct path path = base;

    // Without a name the times of the descriptor itself are set
    if (name && (*name || !(flags & AT_EMPTY_PATH)))
        result = path_lookup(&base, name, !(flags & AT_SYMLINK_NOFOLLOW), &path);

    if (!result)
        result = set_times(&path, atime, mtime, now);

    vfs_lock_release();
    fput(dir);

    return result;
}

int vfs_accessat(int dirfd, cstr name, int mask, int flags) {
    struct file* dir;
    int result = dir_get(dirfd, name, &dir);
    if (result < 0) return result;

    // access() asks about the real user, not the effective one
    struct cred saved = current->cred;

    if (!(flags & AT_EACCESS)) {
        struct cred* cred = &current->cred;

        cred->fsuid = saved.uid;
        cred->fsgid = saved.gid;

        if (!(cred->securebits & SECBIT_NO_SETUID_FIXUP))
            cred->cap_effective = cred->uid == make_kuid(cred->user_ns, 0) ? cred->cap_permitted : 0;
    }

    vfs_lock_acquire();

    struct path base = dir_path(dir);
    struct path path = base;

    if (*name || !(flags & AT_EMPTY_PATH))
        result = path_lookup(&base, name, !(flags & AT_SYMLINK_NOFOLLOW), &path);

    if (!result) {
        struct inode* inode = path.dentry->inode;

        result = inode_permission(inode, mask);

        if (!result && (mask & MAY_WRITE) && (S_ISREG(inode->mode) || S_ISDIR(inode->mode)))
            result = mnt_want_write(&path);

        if (!result && (mask & MAY_EXEC) && S_ISREG(inode->mode) && (path.mnt->flags & MS_NOEXEC))
            result = -EACCES;
    }

    vfs_lock_release();
    current->cred = saved;
    fput(dir);

    return result;
}

static int set_directory(struct path* slot, struct path* path) {
    if (!S_ISDIR(path->dentry->inode->mode)) return -ENOTDIR;

    int result = inode_permission(path->dentry->inode, MAY_EXEC);
    if (result < 0) return result;

    struct path old = *slot;

    path_get(path);
    *slot = *path;
    path_put(&old);

    return 0;
}

static int change_directory(cstr name, bool root) {
    struct path path;

    vfs_lock_acquire();

    int result = path_lookup(&current->fs->pwd, name, true, &path);

    if (!result && root && !ns_capable(current->cred.user_ns, CAP_SYS_CHROOT))
        result = -EPERM;

    if (!result)
        result = set_directory(root ? &current->fs->root : &current->fs->pwd, &path);

    vfs_lock_release();

    return result;
}

int vfs_fchdir(int fd) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    vfs_lock_acquire();
    int result = file->path.dentry ? set_directory(&current->fs->pwd, &file->path) : -ENOTDIR;
    vfs_lock_release();

    fput(file);

    return result;
}

int vfs_chdir(cstr path) {
    return change_directory(path, false);
}

int vfs_chroot(cstr path) {
    return change_directory(path, true);
}

// Builds the path from its end, and moves it to the start of the buffer
int d_path_from(const struct path* root, const struct path* target, char* buf, usize size, bool* reachable) {
    struct path path = *target;
    struct dentry* dentry = path.dentry;
    usize pos = size;

    if (!size || !dentry) return -EINVAL;

    // Pipes, sockets and the like only have a name
    if (path.mnt == &pseudo_mount) {
        usize length = strlen(dentry->name);

        if (length + 1 > size) return -ENAMETOOLONG;

        memcpy(buf, dentry->name, length + 1);
        return length;
    }

    bool deleted = false;

    *reachable = true;

    buf[--pos] = '\0';

    while (path.dentry != root->dentry || path.mnt != root->mnt) {
        if (path.dentry == path.mnt->root) {
            if (!path.mnt->parent) {
                *reachable = false;
                break;
            }

            path.dentry = path.mnt->mountpoint;
            path.mnt = path.mnt->parent;
            continue;
        }

        if (!path.dentry->parent) break;

        // Only names that exist are in the list of their directory
        if (list_empty(&path.dentry->sibling))
            deleted = true;

        usize length = strlen(path.dentry->name);

        if (length + 1 > pos) return -ENAMETOOLONG;

        pos -= length;
        memcpy(buf + pos, path.dentry->name, length);
        buf[--pos] = '/';
        path.dentry = path.dentry->parent;
    }

    if (pos == size - 1) {
        if (!pos) return -ENAMETOOLONG;
        buf[--pos] = '/';
    }

    usize length = size - pos - 1;

    memmove(buf, buf + pos, length + 1);

    if (deleted) {
        if (length + 11 > size) return -ENAMETOOLONG;

        strcpy(buf + length, " (deleted)");
        length += 10;
    }

    return length;
}

int d_path_locked(const struct path* path, char* buf, usize size) {
    struct fs_struct* fs = current->fs ? current->fs : &init_fs;
    bool reachable;

    return d_path_from(&fs->root, path, buf, size, &reachable);
}

int d_path(const struct path* path, char* buf, usize size) {
    vfs_lock_acquire();
    int result = d_path_locked(path, buf, size);
    vfs_lock_release();

    return result;
}

int vfs_getcwd(char* buf, usize size) {
    if (!buf || size < 2) return -EINVAL;

    char* temp = kmalloc(VFS_PATH_MAX + 16);
    if (!temp) return -ENOMEM;

    vfs_lock_acquire();
    struct dentry* dentry = current->fs->pwd.dentry;
    bool deleted = dentry->parent && list_empty(&dentry->sibling);
    int result = deleted ? -ENOENT : d_path_locked(&current->fs->pwd, temp, VFS_PATH_MAX);
    vfs_lock_release();

    if (result >= 0) {
        usize length = result + 1;

        if (length > size) {
            result = -ERANGE;
        } else {
            memcpy(buf, temp, length);
            result = 0;
        }
    }

    kfree(temp);

    return result;
}
