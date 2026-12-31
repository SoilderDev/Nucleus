#ifndef _PROC_FS_INTERNAL_H
#define _PROC_FS_INTERNAL_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include "../internal.h"

// A name in /proc. Tables of them end with an empty entry.
struct proc_entry {
    cstr name;
    mode_t mode;                    // with the type

    // One of these, by type
    const struct proc_entry* children;
    void (*show)(struct seq_file* m);
    int (*show_task)(struct seq_file* m, struct task_struct* task);
    cstr text;                      // constant contents
    const struct file_operations* fops;
    const struct inode_operations* iops;
    ssize_t (*readlink)(struct inode* inode, char* buf, usize size);
    int (*get_link)(struct task_struct* task, int fd, struct path* out);

    // For files that can be written. The text ends with a zero.
    int (*write)(struct task_struct* task, char* text, usize size);
    // Or numbers, which are shown and changed without a function. Then changed() is called.
    int* value;
    int count, min, max;            // 0 numbers are one, and without a maximum there is no limit
    void (*changed)(void);
    bool is_private;                // needs the right to debug the process
};

// inode->private_data
struct proc_inode {
    const struct proc_entry* entry;
    pid_t pid;                      // 0 outside of /proc/PID
    u64 start_time;                 // so that a reused pid is noticed
    int fd;
    struct proc_dir_entry* pde;     // for entries made with the functions in proc_fs.h
};

#define FD_NONE (-1)

static inline struct proc_inode* PROC_I(struct inode* inode) {
    return inode->private_data;
}

// The numbers of processes in this /proc are those of the namespace it was mounted in
static inline struct pid_namespace* proc_pid_ns(struct inode* inode) {
    return inode->sb->private_data;
}

struct inode* proc_new_inode(struct super_block* sb, const struct proc_entry* entry, struct task_struct* task, int fd);
struct task_struct* proc_get_task(struct inode* inode); // NULL if it is gone
void proc_update_owner(struct inode* inode, struct task_struct* task);

// Directories made of a table
int proc_table_lookup(struct inode* dir, cstr name, struct inode** out);
int proc_table_iterate(struct file* file, struct dirent* out);
bool proc_task_revalidate(struct inode* dir, cstr name, struct inode* inode);
bool proc_dirent(struct file* file, struct dirent* out, cstr name, mode_t mode, off_t next);
bool proc_dot_entries(struct file* file, struct dirent* out);

// generic.c. A directory without `pde` is the root.
void pde_put(struct proc_dir_entry* pde);
bool pde_removed(struct proc_dir_entry* pde);
int pde_show(struct proc_dir_entry* pde, struct seq_file* m);
int pde_lookup(struct inode* dir, cstr name, struct inode** out);
int pde_dirent(struct file* file, struct dirent* out, u32 index);

// base.c
extern const struct proc_entry proc_pid_entry;
pid_t proc_next_pid(struct pid_namespace* ns, pid_t from);
struct inode* proc_pid_lookup(struct super_block* sb, cstr name);
int proc_parse_number(cstr name);   // or -1

// fd.c
extern const struct inode_operations proc_fd_iops, proc_fdinfo_iops;
extern const struct file_operations proc_fd_fops, proc_fdinfo_fops;

// misc.c and sysctl.c
extern const struct proc_entry proc_root_table[];
extern const struct proc_entry proc_sys_table[];

#define PROC_FILE(n, f) { .name = n, .mode = S_IFREG | 0444, .show = f }
#define PROC_TEXT(n, t) { .name = n, .mode = S_IFREG | 0444, .text = t }
#define PROC_INT(n, v, low, high) \
    { .name = n, .mode = S_IFREG | 0644, .value = v, .min = low, .max = high }
#define PROC_DIR(n, t)  { .name = n, .mode = S_IFDIR | 0555, .children = t }

#endif // _PROC_FS_INTERNAL_H
