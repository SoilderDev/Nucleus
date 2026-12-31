#ifndef _VFS_H
#define _VFS_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/fs/poll.h>
#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>
#include <nucleus/proc/nsproxy.h>

typedef u32 mode_t;
typedef u32 dev_t;

#define VFS_PATH_MAX 4096
#define VFS_NAME_MAX 255
#define VFS_MAX_FDS  1024

#define MINORBITS 20
#define MINORMASK ((1U << MINORBITS) - 1)
#define MAJOR(dev) ((u32)((dev) >> MINORBITS))
#define MINOR(dev) ((u32)((dev) & MINORMASK))
#define MKDEV(major, minor) (((dev_t)(major) << MINORBITS) | (minor))

// Device numbers as programs see them: the minor number is split
static inline u32 encode_dev(dev_t dev) {
    u32 minor = MINOR(dev);

    return (minor & 0xFF) | (MAJOR(dev) << 8) | ((minor & ~0xFFU) << 12);
}

#define O_RDONLY    00
#define O_WRONLY    01
#define O_RDWR      02
#define O_ACCMODE   03
#define O_CREAT     0100
#define O_EXCL      0200
#define O_NOCTTY    0400
#define O_TRUNC     01000
#define O_APPEND    02000
#define O_NONBLOCK  04000
#define O_DSYNC     010000
#define O_DIRECT    040000
#define O_LARGEFILE 0100000
#define O_DIRECTORY 0200000
#define O_NOFOLLOW  0400000
#define O_CLOEXEC   02000000
#define O_SYNC      (04000000 | O_DSYNC)
#define O_PATH      010000000
#define O_TMPFILE   (020000000 | O_DIRECTORY)

// Not part of the ABI: opens a program, which needs execute permission only
#define FMODE_EXEC  040

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define AT_FDCWD (-100)

#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EACCESS          0x200
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_NO_AUTOMOUNT     0x800
#define AT_EMPTY_PATH       0x1000

#define RENAME_NOREPLACE 1

// Mount flags that have an effect
#define MS_RDONLY 1
#define MS_NOSUID 2
#define MS_NODEV  4
#define MS_NOEXEC 8
#define MS_SYNCHRONOUS 16
#define MS_REMOUNT     32
#define MS_NOATIME     1024
#define MS_NODIRATIME  2048
#define MS_BIND        4096
#define MS_MOVE        8192
#define MS_REC         16384
#define MS_SILENT      (1 << 15)    // no message if the type is wrong
#define MS_UNBINDABLE  (1 << 17)
#define MS_PRIVATE     (1 << 18)
#define MS_SLAVE       (1 << 19)
#define MS_SHARED      (1 << 20)
#define MS_RELATIME    (1 << 21)
#define MS_STRICTATIME (1 << 24)

// inode->flags
#define S_SYNC      1
#define S_NOATIME   2
#define S_APPEND    4               // can only grow
#define S_IMMUTABLE 8               // nothing about it can change

#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
#define F_DUPFD_CLOEXEC 1030
#define F_SETPIPE_SZ    1031
#define F_GETPIPE_SZ    1032
#define F_ADD_SEALS     1033
#define F_GET_SEALS     1034

#define F_SEAL_SEAL         0x01
#define F_SEAL_SHRINK       0x02
#define F_SEAL_GROW         0x04
#define F_SEAL_WRITE        0x08
#define F_SEAL_FUTURE_WRITE 0x10
#define F_SEAL_EXEC         0x20
#define FD_CLOEXEC      1

// Types of locks for fcntl()
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

struct flock {
    short l_type, l_whence;
    i64 l_start, l_len;             // 0: up to the end, however far that is
    pid_t l_pid;
};

// Operations for flock()
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000

#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000

#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

#define MAY_EXEC  1
#define MAY_WRITE 2
#define MAY_READ  4

#define FMODE_READ  1
#define FMODE_WRITE 2
#define FMODE_NDELAY 0100           // only for block devices: also without a medium

struct inode;
struct dentry;
struct file;
struct seq_file;
struct super_block;
struct mount;
struct block_device;
struct cached_page;
struct page_mapping;
struct pipe;

struct path {
    struct mount* mnt;
    struct dentry* dentry;
};

// Times are in nanoseconds since 1970
struct kstat {
    dev_t dev;
    u64 ino;
    mode_t mode;
    u32 nlink;
    uid_t uid;
    gid_t gid;
    dev_t rdev;
    u64 size;
    u64 blksize;
    u64 blocks;
    i64 atime, mtime, ctime;
    u32 flags;          // S_*
    u32 mnt_id;         // 0 without a path
    bool mount_root;
};

struct kstatfs {
    u64 type;
    u64 namelen;
    u64 flags;
    u64 fsid;
    u64 bsize;
    u64 blocks, bfree, bavail;
    u64 files, ffree;
};

struct dirent {
    u64 d_ino;
    u32 d_type;
    char d_name[VFS_NAME_MAX + 1];
};

#define FALLOC_FL_KEEP_SIZE  0x01
#define FALLOC_FL_PUNCH_HOLE 0x02

struct file_operations {
    int     (*open)(struct inode* inode, struct file* file);
    void    (*release)(struct inode* inode, struct file* file);
    ssize_t (*read)(struct file* file, void* buf, usize count, off_t* pos);
    ssize_t (*write)(struct file* file, const void* buf, usize count, off_t* pos);
    off_t   (*llseek)(struct file* file, off_t offset, int whence);
    int     (*ioctl)(struct file* file, u64 cmd, void* arg);
    int     (*iterate)(struct file* file, struct dirent* out);
    short   (*poll)(struct file* file, poll_table_t* table);
    // Physical address behind an offset, for device memory. The mapping holds
    // no reference to it. Cache flags such as PAGE_WRITECOMBINE can be added.
    int     (*mmap)(struct file* file, off_t offset, u64* phys);
    // Page number `index` of the contents, with a reference added by
    // pmm_get_page(). All mappings then share it. -EIO beyond the end.
    int     (*get_page)(struct file* file, u64 index, u64* phys);
    // Whether so many bytes can be mapped there. Optional: without it, or for what it does
    // not notice, only the access to a missing page fails. Without VM_MAYWRITE in `flags`,
    // the mapping is read-only.
    int     (*mmap_check)(struct file* file, off_t offset, u64 length, u64* flags);
    // For files that give access to many objects, such as buffers of a graphics card: returns
    // the file of the one at this offset, with a reference, and the offset in it. That file
    // is mapped instead, so the object lives as long as the mapping. Without a file, this one
    // is mapped after all. Or an error. Optional.
    int     (*mmap_file)(struct file* file, off_t* offset, u64 length, u64 flags, struct file** out);
    int     (*flush)(struct file* file);
    // Writes back what is cached. Files that are only in memory do not need it.
    int     (*fsync)(struct file* file);
    // Reserves room, or makes a hole: FALLOC_FL_*. Without it, the C library writes zeros.
    int     (*fallocate)(struct file* file, int mode, off_t offset, off_t length);
    // Lines for /proc/PID/fdinfo
    void    (*show_fdinfo)(struct seq_file* m, struct file* file);
};

struct inode_operations {
    int     (*lookup)(struct inode* dir, cstr name, struct inode** out);
    int     (*create)(struct inode* dir, cstr name, mode_t mode, struct inode** out);
    int     (*mkdir)(struct inode* dir, cstr name, mode_t mode, struct inode** out);
    int     (*mknod)(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out);
    int     (*symlink)(struct inode* dir, cstr name, cstr target, struct inode** out);
    int     (*link)(struct inode* dir, cstr name, struct inode* target);
    int     (*unlink)(struct inode* dir, cstr name, struct inode* inode);
    int     (*rmdir)(struct inode* dir, cstr name, struct inode* inode);
    int     (*rename)(struct inode* old_dir, cstr old_name, struct inode* new_dir,
                      cstr new_name, struct inode* inode, struct inode* replaced);
    ssize_t (*readlink)(struct inode* inode, char* buf, usize size);
    // For links that lead to an object instead of a name. Returns a path with a
    // reference.
    int     (*get_link)(struct inode* inode, struct path* out);
    // Whether what lookup() found earlier in this directory is still right.
    // Without it, entries stay until they are deleted.
    bool    (*revalidate)(struct inode* dir, cstr name, struct inode* inode);
    int     (*truncate)(struct inode* inode, off_t size);
    // Whether the attributes can be changed to these: 0, an error, or 1 to ignore
    // the change
    int     (*setattr)(struct inode* inode, mode_t mode, uid_t uid, gid_t gid);
    int     (*permission)(struct inode* inode, int mask);
};

// A piece of a file on the disk, in blocks of the file system
struct block_map {
    u64 phys;           // 0: a hole
    u32 count;
    bool created;
    u64 end;            // to create(): the file is going to have at least this many bytes
};

struct super_operations {
    // The last reference is gone. If inode->nlink is 0, the file is deleted.
    void (*evict_inode)(struct inode* inode);
    void (*put_super)(struct super_block* sb);

    // For file systems on a disk
    void (*write_inode)(struct inode* inode);
    // Finds up to `max` blocks in a row. With `create`, missing ones are added.
    int  (*map_blocks)(struct inode* inode, u64 block, u32 max, bool create, struct block_map* map);
    // Whether it was able to make more room, after there was none
    bool (*reclaim_space)(struct super_block* sb);
    // Removes the blocks behind the end of the file
    void (*trim)(struct inode* inode);
    void (*sync_fs)(struct super_block* sb);    // updates the metadata in the cache
    int  (*remount)(struct super_block* sb, u32 flags, cstr options);

    void (*statfs)(struct super_block* sb, struct kstatfs* st);
    void (*show_options)(struct seq_file* m, struct super_block* sb);
    // Whether two names mean the same file. Without it, they must be equal.
    bool (*same_name)(struct super_block* sb, cstr a, cstr b);
};

struct file_system_type {
    cstr name;
    // `data` are the options as text, or NULL. Called without vfs_lock.
    int (*mount)(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out);
    bool nodev;                     // needs no block device
    struct list_head node;
    bool userns_mount;  // safe for user 0 of any namespace
};

struct super_block {
    struct file_system_type* type;
    const struct super_operations* s_op;
    struct dentry* root;
    void* private_data;
    u32 count;
    u64 next_ino;
    dev_t dev;
    u64 magic;
    u32 flags;                      // SB_*
    struct user_namespace* user_ns; // whose user 0 may change its options
    u32 writers;                    // files that are open for writing

    // On a disk
    struct block_device* bdev;
    u32 blocksize;                  // at most a page
    u32 blkbits;
    u64 max_bytes;                  // of a file
    i64 time_gran;                  // ns between times that can be stored, if not 1
    u32 hashed;                     // inodes in the table of ilookup()
    struct list_head node;
};

#define SB_RDONLY      1
#define SB_PRUNE       2            // names can be looked up again, so they need not stay in memory
#define SB_FIXED_OWNER 4            // new files do not belong to who makes them
#define SB_DIR_GROUP   8            // they get the group of the directory
#define SB_NO_HOLES    16
#define SB_SILENT      32           // `mount` is only trying which type it is

// inode->state
#define I_HASHED  1
#define I_DIRTY   2                 // write_inode() has to be called
#define I_FREEING 4

struct inode {
    u64 ino;
    mode_t mode;
    uid_t uid;
    gid_t gid;
    u32 nlink;
    u64 size;
    dev_t rdev;
    i64 atime, mtime, ctime;
    u64 blocks;         // of 512 bytes, if sb->blocksize is set
    u32 generation;
    u32 flags;          // S_*
    u32 count;
    u32 mappings;       // memory areas that show this file
    u32 writable;       // those of them through which it could be changed
    struct page_mapping* mapping;   // cached contents
    u32 state;          // I_*, protected by inode_lock like the next lines
    u32 writers;        // how many of `count` only write it back
    u64 key;
    struct list_head hash_node;
    u64 dirtied;        // tick
    struct list_head dirty_node;
    mutex_t lock;
    struct super_block* sb;
    const struct inode_operations* i_op;
    const struct file_operations* i_fop;
    struct pipe* pipe;  // of a FIFO that has been opened
    struct file_lock* locks;        // see locks.c
    struct inotify_watch* watches;  // see inotify.c
    void* private_data;
    void* shm;                  // the segment of shared memory (System V) that it is
};

struct dentry {
    char* name;
    struct dentry* parent;
    struct inode* inode;
    struct list_head children;
    struct list_head sibling;
    struct list_head dropped;   // see d_drop_tree()
    struct list_head lru;       // with SB_PRUNE
    u32 count;
    u32 mounts;
    u64 cookie;         // position in its directory, for readdir
    u64 next_cookie;    // for the next child
};

struct mount {
    struct super_block* sb;
    struct dentry* root;
    struct dentry* mountpoint;
    struct mount* parent;
    u32 flags;          // MS_*
    u32 locked_flags;   // those that have to stay
    bool locked;        // cannot be taken away on its own
    u32 count;
    u32 id;
    char* source;
    struct mnt_namespace* ns;   // NULL once it is out of the tree
    struct list_head node;

    // For the functions in namespace.c, while they work
    bool marked;
    struct mount* clone;
    struct mount* origin;
};

struct file {
    struct path path;
    struct inode* inode;
    const struct file_operations* f_op;
    u32 flags;
    u32 mode;
    off_t pos;
    u32 count;
    mutex_t pos_lock;
    void* private_data;
    struct list_head epitems;   // epoll instances that watch this file
    u64 next_page;              // where reading in order would go on
    u32 write_errors;           // those of the page cache that fsync() has reported
    bool writer;                // counted in sb->writers
};

// Descriptor table, shared by tasks with CLONE_FILES
struct files_struct {
    u32 count;
    spinlock_t lock;
    struct file* fd[VFS_MAX_FDS];
    bool cloexec[VFS_MAX_FDS];
};

// Directories, shared by tasks with CLONE_FS. vfs_lock protects the paths.
struct fs_struct {
    u32 count;
    struct path root;
    struct path pwd;
    mode_t umask;
};

struct mnt_namespace {
    struct ns_common ns;
    struct user_namespace* user_ns;
    struct mount* root;
    u32 mounts;
    struct list_head dead;
};

extern struct mnt_namespace init_mnt_ns;

// A copy for the owner of `fs`, whose directories move to it. NULL without memory.
struct mnt_namespace* copy_mnt_ns(struct mnt_namespace* old, struct user_namespace* user_ns, struct fs_struct* fs);
void put_mnt_ns(struct mnt_namespace* ns);
void enter_mnt_ns(struct mnt_namespace* ns);

int vfs_init(void);
int register_filesystem(struct file_system_type* type);
int unregister_filesystem(struct file_system_type* type);

void mount_option(cstr options, cstr name, int base, u32* value);
bool parse_u32(cstr text, int base, u32* out);     // false if it is not just a number
struct super_block* sb_alloc(struct file_system_type* type, const struct super_operations* ops);
struct inode* new_inode(struct super_block* sb, mode_t mode);
void inode_init_owner(struct inode* inode, struct inode* dir);
struct inode* ihold(struct inode* inode);
void iput(struct inode* inode);
struct dentry* d_make_root(struct inode* inode);
int inode_permission(struct inode* inode, int mask);

// File systems on a disk ------------------------------------------------------

typedef int (*fill_super_t)(struct super_block* sb, cstr options);

// Opens the device `source` for a new superblock, which fill_super() sets up. A
// device that is mounted already gives the same superblock again.
int mount_bdev(struct file_system_type* type, u32 flags, cstr source, void* data,
               fill_super_t fill_super, struct super_block** out);
int sb_set_blocksize(struct super_block* sb, u32 size);

// Inodes in memory, found by a number that their file system chooses. ilookup()
// returns a reference or NULL. New ones can only appear with vfs_lock held.
struct inode* ilookup(struct super_block* sb, u64 key);
// For threads that write inodes back. Whoever deletes a file waits for them.
struct inode* ilookup_writer(struct super_block* sb, u64 key);
void iput_writer(struct inode* inode);
void insert_inode_hash(struct inode* inode, u64 key);
void rehash_inode(struct inode* inode, u64 key);

// The attributes of the inode have to be written, at some time later
void mark_inode_dirty(struct inode* inode);
void write_inode_now(struct inode* inode);
void writeback_inodes(u64 before);      // what is dirty since before a tick
void sync_filesystems(void);

// Sets the time of the last access, if that is of interest
void file_accessed(struct file* file);

// A block of metadata, in the page cache of the device. Change the data, then
// mark it as dirty.
struct buffer {
    struct cached_page* page;
    u8* data;
    u64 block;
};

int sb_bread(struct super_block* sb, u64 block, struct buffer* b);
int sb_getblk(struct super_block* sb, u64 block, struct buffer* b);     // with zeros, for a new block
void mark_buffer_dirty(struct super_block* sb, struct buffer* b);
void brelse(struct buffer* b);
// The blocks are free: what was written to them must not reach the disk any more
void sb_forget(struct super_block* sb, u64 block, u32 count);

// Regular files. The inode has a mapping with these operations.
extern const struct page_mapping_operations generic_mapping_ops;
extern const struct file_operations generic_file_fops;
ssize_t generic_file_read(struct file* file, void* buf, usize count, off_t* pos);
ssize_t generic_file_write(struct file* file, const void* buf, usize count, off_t* pos);
int generic_file_get_page(struct file* file, u64 index, u64* phys);
int generic_file_fsync(struct file* file);
int generic_truncate(struct inode* inode, off_t size);

// Whether the current task is in a group
bool in_group(gid_t gid);
int dcache_readdir(struct file* file, struct dirent* out);

extern struct files_struct init_files;
extern struct fs_struct init_fs;

struct files_struct* dup_files(struct files_struct* old);
void put_files(struct files_struct* files);
struct fs_struct* dup_fs(struct fs_struct* old);
void put_fs(struct fs_struct* fs);
void files_close_on_exec(struct files_struct* files);

struct file* alloc_file(struct inode* inode, const struct file_operations* fops, u32 flags);
struct file* get_file(struct file* file);

// A file without a place in the file system. It is shown as "name:[inode]", or
// as the name itself if that has a colon or slash.
// The path of such a file, for links in /proc. Takes over the reference to the inode.
int pseudo_path(struct inode* inode, cstr name, struct path* out);
struct file* alloc_file_pseudo(struct inode* inode, const struct file_operations* fops, u32 flags, cstr name);

// A file for a kernel object: "anon_inode:[name]", or the name itself if it has a slash
struct file* anon_inode_getfile(cstr name, const struct file_operations* fops, void* private_data, u32 flags);
// The same with a descriptor. If it fails, the object still belongs to the caller.
int anon_inode_getfd(cstr name, const struct file_operations* fops, void* private_data, u32 flags);

void path_get(struct path* path);
void path_put(struct path* path);

struct file* fget(int fd);
void fput(struct file* file);
int fd_install(struct file* file, int min_fd, bool cloexec);

// Opens a path without giving it a descriptor
int filp_open(int dirfd, cstr path, u32 flags, mode_t mode, struct file** out);

// Reads or writes kernel memory at *pos. Does not lock the file position.
ssize_t file_read(struct file* file, void* buf, usize count, off_t* pos);
ssize_t file_write(struct file* file, const void* buf, usize count, off_t* pos);

// Whether the file has a position: false for pipes, sockets and terminals
bool file_seekable(struct file* file);

// A file without a name, for shared anonymous memory
struct file* anon_shared_file(u64 size, cstr name);

// A file that only exists in memory, for memfd_create(). Seals forbid changes to it, for good.
struct file* memfd_file(cstr name, mode_t mode, u32 seals);
int memfd_get_seals(struct file* file);
int memfd_add_seals(struct file* file, u32 seals);
bool memfd_can_map(struct file* file, bool write, bool* later);    // shared; and with mprotect() later

int vfs_mount(cstr source, cstr target, cstr fstype, u32 flags, void* data);
// Replaces the root file system that the kernel starts with. Without a type, it tries all.
int vfs_mount_root(cstr source, cstr fstype, u32 flags, void* data);
int vfs_remount(cstr target, u32 flags, void* data);
int vfs_umount(cstr target, bool follow, bool lazy);
int vfs_bind_mount(cstr source, cstr target, bool recursive, bool move);
int vfs_change_propagation(cstr target);
int vfs_pivot_root(cstr new_root, cstr put_old);
int vfs_pipe(int fds[2], u32 flags);

#define PIPE_SIZE 65536
bool is_pipe(const struct file* file);
ssize_t pipe_peek(struct file* file, void* buf, usize count, bool nonblock);
void pipe_consume(struct file* file, usize count);
ssize_t pipe_room(struct file* file, bool nonblock);
extern const struct file_operations fifo_fops;
void pipe_free(struct inode* inode);

int vfs_open(cstr path, u32 flags, mode_t mode);
int vfs_openat(int dirfd, cstr path, u32 flags, mode_t mode);
int vfs_close(int fd);
ssize_t vfs_read(int fd, void* buf, usize count);
ssize_t vfs_write(int fd, const void* buf, usize count);
off_t vfs_lseek(int fd, off_t offset, int whence);
int vfs_ioctl(int fd, u64 cmd, void* arg);
int vfs_readdir(int fd, struct dirent* out);

// Reads the next entry: 1, 0 at the end, or an error
int file_readdir(struct file* file, struct dirent* out);
int vfs_mmap_page(int fd, off_t offset, u64* phys);
int vfs_dup(int fd);
int vfs_dup2(int old_fd, int new_fd);
int vfs_dup3(int old_fd, int new_fd, bool cloexec);
int vfs_fcntl(int fd, int cmd, u64 arg);
int vfs_flock(struct file* file, int operation);     // LOCK_*

int vfs_stat(cstr path, struct kstat* st);
int vfs_lstat(cstr path, struct kstat* st);
int vfs_fstat(int fd, struct kstat* st);
int vfs_statat(int dirfd, cstr path, int flags, struct kstat* st);
int vfs_statfs(cstr path, struct kstatfs* st);
int vfs_fstatfs(int fd, struct kstatfs* st);

// These work relative to a directory descriptor or AT_FDCWD, like the system
// calls with the same names. The versions below use the current directory.
int vfs_accessat(int dirfd, cstr path, int mask, int flags);
int vfs_mkdirat(int dirfd, cstr path, mode_t mode);
int vfs_mknodat(int dirfd, cstr path, mode_t mode, dev_t dev);
int vfs_symlinkat(cstr target, int dirfd, cstr path);
int vfs_linkat(int old_dirfd, cstr old_path, int new_dirfd, cstr new_path, int flags);
int vfs_unlinkat(int dirfd, cstr path, int flags);
int vfs_renameat(int old_dirfd, cstr old_path, int new_dirfd, cstr new_path, u32 flags);
ssize_t vfs_readlinkat(int dirfd, cstr path, char* buf, usize size);
int vfs_chmodat(int dirfd, cstr path, mode_t mode);
int vfs_chownat(int dirfd, cstr path, uid_t uid, gid_t gid, int flags);

// Times in ns; TIME_OMIT leaves one unchanged. `now` skips the owner check for
// anyone who may write the file.
#define TIME_OMIT INT64_MIN
int vfs_utimesat(int dirfd, cstr path, i64 atime, i64 mtime, bool now, int flags);

int vfs_mkdir(cstr path, mode_t mode);
int vfs_mknod(cstr path, mode_t mode, dev_t dev);
int vfs_symlink(cstr target, cstr path);
int vfs_link(cstr old_path, cstr new_path);
int vfs_unlink(cstr path);
int vfs_rmdir(cstr path);
int vfs_rename(cstr old_path, cstr new_path);
ssize_t vfs_readlink(cstr path, char* buf, usize size);

int vfs_truncate(cstr path, off_t size);
int vfs_ftruncate(int fd, off_t size);
int vfs_fallocate(int fd, int mode, off_t offset, off_t length);
int file_fsync(struct file* file);
int vfs_chmod(cstr path, mode_t mode);
int vfs_fchmod(int fd, mode_t mode);
int vfs_chown(cstr path, uid_t uid, gid_t gid);
int vfs_fchown(int fd, uid_t uid, gid_t gid);

int vfs_chdir(cstr path);
int vfs_fchdir(int fd);
int vfs_chroot(cstr path);
int vfs_getcwd(char* buf, usize size);

// Writes the path as seen from the current root, and returns its length without
// the terminator. The _locked version needs vfs_lock.
int d_path(const struct path* path, char* buf, usize size);
int d_path_locked(const struct path* path, char* buf, usize size);

// Creates the file of a UNIX socket, or finds one. Both return a reference.
int vfs_create_socket(cstr name, struct path* out);
int vfs_lookup_socket(cstr name, struct path* out);

// Replaces the tables of the current task, which others can look at
void task_set_files(struct files_struct* files);
void task_set_fs(struct fs_struct* fs);

// Descriptor tables of other tasks: NULL if they have exited
struct task_struct;
struct files_struct* get_task_files(struct task_struct* task);
struct fs_struct* get_task_fs(struct task_struct* task);
struct file* files_get(struct files_struct* files, int fd);

void eventpoll_release(struct file* file);

int ramfs_init(void);
extern u64 ramfs_page_count;        // memory that holds files
int devtmpfs_create(cstr name, mode_t mode, dev_t dev);
int devtmpfs_delete(cstr name);

// Nodes in a file system made of memory, for devtmpfs and devpts
struct dentry* ramfs_make_root(struct super_block* sb);
int ramfs_add_node(struct super_block* sb, cstr name, mode_t mode, dev_t dev, uid_t uid, gid_t gid);
int ramfs_remove_node(struct super_block* sb, cstr name);
struct super_block* ramfs_alloc_super(struct file_system_type* type, u64 magic);
struct inode* ramfs_find_node(struct super_block* sb, cstr name);
struct inode* ramfs_get_node(struct super_block* sb, cstr name);

#endif // _VFS_H
