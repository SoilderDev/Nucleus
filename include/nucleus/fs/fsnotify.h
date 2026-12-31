#ifndef _FSNOTIFY_H
#define _FSNOTIFY_H

#include <nucleus/kernel.h>

// Tells programs what happens to files and directories they watch, see inotify(7)

#define IN_ACCESS        0x001
#define IN_MODIFY        0x002
#define IN_ATTRIB        0x004
#define IN_CLOSE_WRITE   0x008
#define IN_CLOSE_NOWRITE 0x010
#define IN_OPEN          0x020
#define IN_MOVED_FROM    0x040
#define IN_MOVED_TO      0x080
#define IN_CREATE        0x100
#define IN_DELETE        0x200
#define IN_DELETE_SELF   0x400
#define IN_MOVE_SELF     0x800
#define IN_UNMOUNT       0x2000
#define IN_Q_OVERFLOW    0x4000
#define IN_IGNORED       0x8000
#define IN_ISDIR         0x40000000

// Limits, as in /proc/sys/fs/inotify
#define INOTIFY_MAX_WATCHES 1048576
#define INOTIFY_MAX_EVENTS  16384

struct dentry;
struct file;
struct inode;
struct super_block;

#ifdef CONFIG_INOTIFY

// Something happened to the inode itself, or to `name` in this directory
void fsnotify(struct inode* inode, u32 mask, cstr name, u32 cookie);
// To an open file or a directory entry. Those who watch its directory learn it, too.
void fsnotify_file(struct file* file, u32 mask);
void fsnotify_dentry(struct dentry* dentry, u32 mask);
// It has no name any more
void fsnotify_deleted(struct inode* inode);
void fsnotify_unmount(struct super_block* sb);
u32 fsnotify_cookie(void);

// Names and parents of entries change only between these
u64 fsnotify_rename_begin(void);
void fsnotify_rename_end(u64 flags);

#else

static inline void fsnotify(struct inode* inode, u32 mask, cstr name, u32 cookie) {
    (void)inode; (void)mask; (void)name; (void)cookie;
}
static inline void fsnotify_file(struct file* file, u32 mask) { (void)file; (void)mask; }
static inline void fsnotify_dentry(struct dentry* dentry, u32 mask) { (void)dentry; (void)mask; }
static inline void fsnotify_deleted(struct inode* inode) { (void)inode; }
static inline void fsnotify_unmount(struct super_block* sb) { (void)sb; }
static inline u32 fsnotify_cookie(void) { return 0; }
static inline u64 fsnotify_rename_begin(void) { return 0; }
static inline void fsnotify_rename_end(u64 flags) { (void)flags; }

#endif

#endif // _FSNOTIFY_H
