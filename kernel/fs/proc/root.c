#include <nucleus/init.h>
#include "internal.h"

#define PROC_SUPER_MAGIC 0x9FA0
#define MAX_WRITE 4096
#define PROCESSES 1024              // position of the first one in the root

// Files that show the state of the kernel and of processes. Nothing is stored:
// entries are looked up in tables and tasks, and thrown away when a process is
// gone.

struct task_struct* proc_get_task(struct inode* inode) {
    struct proc_inode* pi = PROC_I(inode);
    struct task_struct* task = pi->pid ? find_get_task(pi->pid) : NULL;

    if (task && task->start_time != pi->start_time) {
        put_task_struct(task);
        return NULL;
    }

    return task;
}

// Files belong to the user of the process, unless others may not look into it
void proc_update_owner(struct inode* inode, struct task_struct* task) {
    bool visible = inode->mode == (S_IFDIR | 0555) || task_dumpable(task);

    // User 0 of its namespace, or of ours if there is none yet
    inode->uid = visible ? task->cred.euid : make_kuid(task->cred.user_ns, 0);
    inode->gid = visible ? task->cred.egid : make_kgid(task->cred.user_ns, 0);

    if (inode->uid == INVALID_ID)
        inode->uid = 0;

    if (inode->gid == INVALID_ID)
        inode->gid = 0;
}

// Regular files

static int show_entry(struct seq_file* m, void* data) {
    struct inode* inode = data;
    const struct proc_entry* entry = PROC_I(inode)->entry;

    if (PROC_I(inode)->pde) return pde_show(PROC_I(inode)->pde, m);

    if (entry->text) {
        seq_puts(m, entry->text);
        return 0;
    }

    if (entry->show) {
        entry->show(m);
        return 0;
    }

    if (entry->value) {
        for (int i = 0; i < entry->count || !i; i++)
            seq_printf(m, i ? "\t%d" : "%d", entry->value[i]);

        seq_puts(m, "\n");
        return 0;
    }

    struct task_struct* task = proc_get_task(inode);
    if (!task) return -ESRCH;

    int result = entry->show_task(m, task);

    put_task_struct(task);

    return result;
}

static int proc_open(struct inode* inode, struct file* file) {
    const struct proc_entry* entry = PROC_I(inode)->entry;

    if (entry->is_private) {
        struct task_struct* task = proc_get_task(inode);
        if (!task) return -ESRCH;

        bool allowed = ptrace_may_access(task, PTRACE_MODE_READ | PTRACE_MODE_FSCREDS);

        put_task_struct(task);

        if (!allowed) return -EACCES;
    }

    return single_open(file, show_entry, inode);
}

static int write_numbers(const struct proc_entry* entry, const char* text) {
    int numbers[4];
    int count = 0, wanted = entry->count ? entry->count : 1;

    if (!capable(CAP_SYS_ADMIN)) return -EPERM;

    for (;;) {
        bool negative = false;
        i64 number = 0;

        while (*text == ' ' || *text == '\t' || *text == '\n')
            text++;

        if (!*text) break;
        if (count == wanted) return -EINVAL;

        if (*text == '-') {
            negative = true;
            text++;
        }

        if (*text < '0' || *text > '9') return -EINVAL;

        for (; *text >= '0' && *text <= '9'; text++) {
            number = number * 10 + *text - '0';

            if (number > 0x7FFFFFFF) return -EINVAL;
        }

        if (negative)
            number = -number;
        if (number < entry->min || (entry->max && number > entry->max)) return -EINVAL;

        numbers[count++] = number;
    }

    if (!count) return -EINVAL;

    // A range that ends before it starts
    if (wanted == 2 && (count < 2 ? entry->value[1] : numbers[1]) < numbers[0]) return -EINVAL;

    memcpy(entry->value, numbers, count * sizeof(int));

    if (entry->changed)
        entry->changed();

    return 0;
}

static ssize_t proc_write(struct file* file, const void* buf, usize count, off_t* pos) {
    const struct proc_entry* entry = PROC_I(file->inode)->entry;

    if (!entry->write && !entry->value) return -EIO;
    if (count > MAX_WRITE) return -EINVAL;

    struct task_struct* task = proc_get_task(file->inode);

    if (!task && PROC_I(file->inode)->pid) return -ESRCH;

    char* text = kmalloc(count + 1);
    int result = -ENOMEM;

    if (text) {
        memcpy(text, buf, count);
        text[count] = '\0';
        result = entry->value ? write_numbers(entry, text) : entry->write(task, text, count);
        kfree(text);
    }

    if (task)
        put_task_struct(task);

    if (result < 0) return result;

    *pos += count;

    return count;
}

static const struct file_operations proc_file_fops = {
    .open = proc_open,
    .release = single_release,
    .read = seq_read,
    .write = proc_write,
    .llseek = seq_lseek,
};

// Links

static ssize_t proc_readlink(struct inode* inode, char* buf, usize size) {
    const struct proc_entry* entry = PROC_I(inode)->entry;

    if (entry->text) {
        usize length = strlen(entry->text);

        if (length > size)
            length = size;

        memcpy(buf, entry->text, length);

        return length;
    }

    return entry->readlink(inode, buf, size);
}

// Goes to the object itself, which may not have a name any more
static int proc_get_link(struct inode* inode, struct path* out) {
    struct task_struct* task = proc_get_task(inode);
    if (!task) return -ENOENT;

    int result = -EACCES;

    if (ptrace_may_access(task, PTRACE_MODE_READ | PTRACE_MODE_FSCREDS))
        result = PROC_I(inode)->entry->get_link(task, PROC_I(inode)->fd, out);

    put_task_struct(task);

    return result;
}

// Called with vfs_lock held, like all functions for links
static ssize_t proc_magic_readlink(struct inode* inode, char* buf, usize size) {
    struct path path;
    int result = proc_get_link(inode, &path);
    if (result < 0) return result;

    char* name = kmalloc(VFS_PATH_MAX);

    result = name ? d_path_locked(&path, name, VFS_PATH_MAX) : -ENOMEM;

    if (result >= 0) {
        if ((usize)result > size)
            result = size;

        memcpy(buf, name, result);
    }

    kfree(name);
    vfs_hold_path(&path);

    return result;
}

static int proc_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    (void)inode;
    (void)mode;
    (void)uid;
    (void)gid;

    return -EPERM;
}

static int proc_truncate(struct inode* inode, off_t size) {
    (void)inode;
    (void)size;

    return 0; // for programs that open files with O_TRUNC
}

static const struct inode_operations proc_file_iops = { .setattr = proc_setattr, .truncate = proc_truncate };
static const struct inode_operations proc_link_iops = { .setattr = proc_setattr, .readlink = proc_readlink };
static const struct inode_operations proc_magic_iops = {
    .setattr = proc_setattr,
    .readlink = proc_magic_readlink,
    .get_link = proc_get_link,
};

// Directories

static const struct inode_operations proc_dir_iops = {
    .setattr = proc_setattr,
    .lookup = proc_table_lookup,
    .revalidate = proc_task_revalidate,
};

static const struct file_operations proc_dir_fops = { .iterate = proc_table_iterate };

struct inode* proc_new_inode(struct super_block* sb, const struct proc_entry* entry, struct task_struct* task, int fd) {
    struct proc_inode* pi = kzalloc(sizeof(*pi));
    struct inode* inode = pi ? new_inode(sb, entry->mode) : NULL;

    if (!inode) {
        kfree(pi);
        return NULL;
    }

    pi->entry = entry;
    pi->fd = fd;
    inode->private_data = pi;

    if (task) {
        pi->pid = task->pid;
        pi->start_time = task->start_time;
        proc_update_owner(inode, task);
    }

    if (S_ISDIR(entry->mode)) {
        inode->i_op = entry->iops ? entry->iops : &proc_dir_iops;
        inode->i_fop = entry->fops ? entry->fops : &proc_dir_fops;
    } else if (S_ISLNK(entry->mode)) {
        inode->i_op = entry->get_link ? &proc_magic_iops : &proc_link_iops;
    } else {
        inode->i_op = &proc_file_iops;
        inode->i_fop = entry->fops ? entry->fops : &proc_file_fops;
    }

    return inode;
}

static const struct proc_entry* find_entry(const struct proc_entry* table, cstr name) {
    for (; table->name; table++) {
        if (!strcmp(table->name, name)) return table;
    }

    return NULL;
}

int proc_table_lookup(struct inode* dir, cstr name, struct inode** out) {
    const struct proc_entry* entry = find_entry(PROC_I(dir)->entry->children, name);
    struct task_struct* task = NULL;

    if (!entry) return -ENOENT;

    if (PROC_I(dir)->pid) {
        task = proc_get_task(dir);
        if (!task) return -ENOENT;
    }

    *out = proc_new_inode(dir->sb, entry, task, FD_NONE);

    if (task)
        put_task_struct(task);

    return *out ? 0 : -ENOMEM;
}

bool proc_task_revalidate(struct inode* dir, cstr name, struct inode* inode) {
    (void)dir;
    (void)name;

    if (PROC_I(inode)->pde) return !pde_removed(PROC_I(inode)->pde);
    if (!PROC_I(inode)->pid) return true;

    struct task_struct* task = proc_get_task(inode);
    if (!task) return false;

    proc_update_owner(inode, task);
    put_task_struct(task);

    return true;
}

bool proc_dirent(struct file* file, struct dirent* out, cstr name, mode_t mode, off_t next) {
    memset(out, 0, sizeof(*out));
    out->d_ino = file->inode->ino;
    out->d_type = (mode & S_IFMT) >> 12;
    strncpy(out->d_name, name, VFS_NAME_MAX);
    file->pos = next;

    return true;
}

bool proc_dot_entries(struct file* file, struct dirent* out) {
    if (file->pos > 1) return false;

    return proc_dirent(file, out, file->pos ? ".." : ".", S_IFDIR, file->pos + 1);
}

int proc_table_iterate(struct file* file, struct dirent* out) {
    const struct proc_entry* entry = PROC_I(file->inode)->entry->children;

    if (proc_dot_entries(file, out)) return 1;

    for (off_t i = 2; i < file->pos && entry->name; i++)
        entry++;

    if (!entry->name) return 0;

    return proc_dirent(file, out, entry->name, entry->mode, file->pos + 1);
}

// The root: a table, what was added later, and then all processes

static void forget_dead(struct dentry* root) {
    struct dentry* child;
    struct dentry* next;

    list_for_each_entry_safe(child, next, &root->children, sibling) {
        if (!child->mounts && !proc_task_revalidate(root->inode, child->name, child->inode))
            d_drop_tree(child);
    }
}

static int root_lookup(struct inode* dir, cstr name, struct inode** out) {
    if (proc_parse_number(name) > 0) {
        // Without this, there would be entries for every process there ever was
        forget_dead(dir->sb->root);
        *out = proc_pid_lookup(dir->sb, name);
        return *out ? 0 : -ENOENT;
    }

    int result = proc_table_lookup(dir, name, out);

    return result == -ENOENT ? pde_lookup(dir, name, out) : result;
}

static int root_iterate(struct file* file, struct dirent* out) {
    off_t count = 2;

    while (proc_root_table[count - 2].name)
        count++;

    if (file->pos < count) return proc_table_iterate(file, out);
    if (file->pos < PROCESSES && pde_dirent(file, out, file->pos - count)) return 1;

    // Entries can come and go meanwhile, so processes always start at the same position
    count = PROCESSES;

    if (file->pos < count)
        file->pos = count;

    pid_t pid = proc_next_pid(proc_pid_ns(file->inode), file->pos - count);
    char name[16];

    if (!pid) return 0;

    snprintf(name, sizeof(name), "%d", pid);

    return proc_dirent(file, out, name, S_IFDIR, count + pid + 1);
}

static const struct inode_operations root_iops = {
    .setattr = proc_setattr,
    .lookup = root_lookup,
    .revalidate = proc_task_revalidate,
};

static const struct file_operations root_fops = { .iterate = root_iterate };

static const struct proc_entry root_entry = {
    .name = "/", .mode = S_IFDIR | 0555, .children = proc_root_table, .iops = &root_iops, .fops = &root_fops,
};

static void proc_evict(struct inode* inode) {
    if (PROC_I(inode))
        pde_put(PROC_I(inode)->pde);

    kfree(inode->private_data);
}

static void proc_put_super(struct super_block* sb) {
    put_pid_ns(sb->private_data);
}

static const struct super_operations proc_super_ops = { .evict_inode = proc_evict, .put_super = proc_put_super };

// Shows the processes of the namespace of the caller. Each mount has its own entries.
static int proc_mount(struct file_system_type* type, u32 flags, cstr source, void* data,
                       struct super_block** out) {
    (void)flags;
    (void)source;
    (void)data;

    struct super_block* sb = sb_alloc(type, &proc_super_ops);
    struct inode* inode = sb ? proc_new_inode(sb, &root_entry, NULL, FD_NONE) : NULL;

    if (inode)
        sb->root = d_make_root(inode);

    if (!inode || !sb->root) {
        iput(inode);
        kfree(sb);
        return -ENOMEM;
    }

    sb->magic = PROC_SUPER_MAGIC;
    sb->private_data = get_pid_ns(current->pid_ns);
    *out = sb;

    return 0;
}

static struct file_system_type proc_type = { .name = "proc", .mount = proc_mount, .nodev = true, .userns_mount = true };

static int proc_init(void) {
    return register_filesystem(&proc_type);
}

fs_initcall(proc_init);
