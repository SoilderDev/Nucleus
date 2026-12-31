#ifndef _FS_INTERNAL_H
#define _FS_INTERNAL_H

#include <nucleus/fs/vfs.h>

extern mutex_t vfs_lock;

// Protects names, mounts and the tree of directories. Releasing it also drops
// the references that magic links took during lookups.
void vfs_lock_acquire(void);
void vfs_lock_release(void);
void vfs_hold_path(const struct path* path);

struct dentry* d_alloc(struct dentry* parent, cstr name, struct inode* inode);
struct dentry* d_find(struct dentry* parent, cstr name);
struct dentry* dget(struct dentry* dentry);
void dput(struct dentry* dentry);
void d_drop(struct dentry* dentry);
void sb_put(struct super_block* sb);    // without vfs_lock
bool same_name(struct super_block* sb, cstr a, cstr b);
void sb_shutdown(struct super_block* sb);   // nobody has its inodes any more
bool has_deleted_inodes(struct super_block* sb);
void d_touch(struct dentry* dentry);    // it was used

void follow_mounts(struct path* path);
bool sb_type_mounted(struct file_system_type* type);

// super.c
extern struct list_head filesystems;
struct file_system_type* find_filesystem(cstr name);

// Like d_path_locked(), seen from another root directory
int d_path_from(const struct path* root, const struct path* target, char* buf, usize size, bool* reachable);

// Removes a directory entry with everything below it, but keeps them in memory
// until vfs_lock is released
void d_drop_tree(struct dentry* dentry);

// The mount that files without a path belong to
extern struct mount pseudo_mount;

struct seq_file;
struct task_struct;
void mounts_show(struct seq_file* m, struct task_struct* task, bool mountinfo);
void filesystems_show(struct seq_file* m);

// Directory that a path relative to `dirfd` starts from. dir_get() returns a
// reference in *dir, or NULL for the current directory. Call it before taking
// vfs_lock, and fput(dir) after releasing it.
int dir_get(int dirfd, cstr name, struct file** dir);
struct path dir_path(struct file* dir);

// Changing something on a read-only mount: -EROFS
int mnt_want_write(const struct path* path);

i64 current_time(void);

// Locks on files. Closing a descriptor drops those of the process, and the last
// reference to an open file those of the file.
int fcntl_lock(int fd, struct file* file, int cmd, void* arg);
void locks_remove_posix(struct file* file, struct files_struct* files);
void locks_remove_file(struct file* file);

int path_lookup(const struct path* base, cstr name, bool follow, struct path* out);
int path_parent(const struct path* base, cstr name, struct path* parent, char* last);
int path_create(const struct path* base, cstr name, mode_t mode, dev_t rdev, cstr target, struct path* out);

#endif // _FS_INTERNAL_H
