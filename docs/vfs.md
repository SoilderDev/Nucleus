# Virtual filesystem

`kernel/fs/`, `<nucleus/fs/vfs.h>`

The VFS follows the Linux design, with similar names and numeric constants.

| File | Contents |
|---|---|
| `super.c` | Filesystem registration, dentry lifetime |
| `namespace.c` | Mounts and their [namespaces](namespaces.md#mounts), `vfs_init` |
| `inode.c` | Inodes: finding them by number, writing them back |
| `generic.c` | What disk filesystems share: metadata blocks, regular files |
| `namei.c` | Path lookup, permissions, create, remove, rename |
| `pipe.c` | Pipes and FIFOs |
| `file.c` | File descriptors, open, read, write, stat, chmod |
| `ramfs.c` | `ramfs` and `devtmpfs` |
| `select.c` | `vfs_poll` |
| `eventpoll.c`, `eventfd.c`, `signalfd.c`, `timerfd.c` | `epoll` and descriptors for events and timers |
| `seq_file.c` | Files whose text is generated when they are read |
| `proc/`, `sysfs/` | [`/proc`](procfs.md) and [`/sys`](sysfs.md) |
| `ext4/`, `ext1/`, `fat/`, `exfat/`, `isofs/` | [Disk filesystems](filesystems.md) |

`vfs_init` mounts a `ramfs` as the root and a `devtmpfs` on `/dev`. `vfs_mount_root` replaces both when the system boots [from a disk](filesystems.md#the-root-filesystem).

## Using files in the kernel

```c
int fd = vfs_open("/etc/motd", O_CREAT | O_RDWR, 0644);
if (fd < 0) return fd;

ssize_t n = vfs_write(fd, "hello", 5);
vfs_lseek(fd, 0, SEEK_SET);
vfs_close(fd);
```

Functions return a negative error code on failure. In this example `/etc` must already exist. `vfs_readdir` returns 1 for each entry, 0 at the end.

Descriptors are in the `files_struct` of the current task, with up to 1024 entries, and the root, current directory and umask are in its `fs_struct`. Tasks share or copy both on `clone`. Permission checks use `current->cred`.

These functions take kernel pointers. The [system calls](syscalls.md) copy paths and structures from the user program first. The `read` and `write` file operations always get a kernel buffer, but the argument of `ioctl` is passed on exactly as the program gave it.

## Objects

| Structure | Represents |
|---|---|
| `super_block` | One filesystem instance |
| `inode` | A file, directory, link or device node |
| `dentry` | A name in a directory; dentries form the tree |
| `mount` | A filesystem attached to a directory |
| `file` | An open file with its position and flags |
| `path` | A mount and dentry pair |

Inodes, dentries, mounts and files are reference-counted. `ihold`/`iput` and `fget`/`fput` are the public pairs; so are `path_get`/`path_put`. `dget`/`dput` are private to `kernel/fs/`.

Dentries stay cached until the file is removed or the filesystem unmounted. Filesystems that can look names up again set `SB_PRUNE`; those they have not used for long are then dropped when there are many.

## Path lookup

`path_lookup` walks one component at a time, checking execute permission on each directory, crossing mounts and following up to 8 nested symlinks. `..` cannot leave the task's root. It returns a path **without taking a reference**, so call `path_get` before releasing `vfs_lock` if you keep it.

A single global `vfs_lock` serialises all path operations and `vfs_readdir`. Reads and writes do not take it. They hold the file's `pos_lock` for regular files and block devices.

User 0 bypasses permission checks. Others are checked against the owner, group or other bits. The sticky bit restricts deletion, and `execve` honours the setuid and setgid bits.

## Adding a filesystem

1. Define a `struct file_system_type` with a name and `mount` function, then pass it to `register_filesystem` from an `fs_initcall`. Set `nodev` if it needs no disk.
2. In `mount`, call `sb_alloc`, create the root with `new_inode`, set `sb->root = d_make_root(inode)`, and store the superblock in `*out`. The options are in `data`, as text.
3. Fill in `inode_operations` and `file_operations`. Leave unsupported operations `NULL`; the VFS returns a suitable error.
4. Add an option to `kernel/fs/Kconfig`.

`ramfs.c` is a complete example. Its dentries are the only record of its directories, so it has no `lookup` operation. A disk filesystem must provide:

- `lookup`, which finds a name on disk and returns a new inode, or `-ENOENT`.
- Its own `iterate`. The generic `dcache_readdir` lists only names already in the cache.
- Its own check in `rmdir`, because the VFS checks only for cached children.

All `inode_operations` and `iterate` are normally called with `vfs_lock` held, `mount` without it. `truncate` and `setattr` can also be called without it, through a file descriptor.

### On a disk

`ext1/` is the smallest example. These functions do most of the work:

| Function | Use |
|---|---|
| `mount_bdev` | Opens the device and calls your `fill_super`. If the device is mounted already, it returns the same superblock |
| `sb_set_blocksize` | Sets the size of the blocks below |
| `sb_bread`, `sb_getblk`, `mark_buffer_dirty`, `brelse` | Read, create, change and release a block of metadata |
| `sb_forget` | Must be called for blocks you free, so that old contents are not written over new ones |
| `ilookup`, `insert_inode_hash` | Find an inode in memory. There must never be two for the same file |
| `mark_inode_dirty` | Has `write_inode` called later |
| `generic_file_fops`, `generic_mapping_ops` | Regular files, through the [page cache](block.md#the-page-cache). You only translate positions in the file to blocks |

If the disk has another filesystem, return `-EINVAL`, and log that only without `SB_SILENT`: `mount` tries all types if it was not given one.

`evict_inode` is called for an inode that is no longer used. If its `nlink` is 0, free its blocks there. It can run in any thread, without `vfs_lock`.

`sync_fs` is for a filesystem with a journal: it writes what is not on the disk yet. If freed blocks can be used again only after that, `reclaim_space` does the same when the disk is full, and says whether to try once more.

## ramfs and devtmpfs

`ramfs` stores each file as a table of pages, up to 1 GiB. Mappings share these pages. Contents are lost on reboot.

`devtmpfs` is one shared `ramfs` instance, so every mount shows the same nodes. The device layer fills it through `devtmpfs_create` and `devtmpfs_delete`. Names may contain `/`, and missing parent directories are created.

## Polling

`vfs_poll(fds, count, timeout_ms)` follows the POSIX semantics: a negative timeout waits forever and 0 returns at once.

To support it, a `poll` file operation calls `poll_wait(file, &queue, table)` for each wait queue that can change its state, then returns the current event mask. `table` may be `NULL`, which `poll_wait` accepts. Call `wake_up_poll(&queue, events)` when the state changes, or `wake_up_all(&queue)` if you do not know which events occurred. `epoll` uses the same operation. Files without a `poll` operation always count as readable and writable.

## Mapping files

A file can be mapped if it has one of these operations; otherwise `mmap` fails with `ENODEV`:

- `get_page` returns a page of the contents, for files in memory or in the [page cache](block.md#the-page-cache).
- `mmap` returns the physical address behind an offset, for device memory.

An optional `mmap_check` is called before, when a program asks for the mapping. It can refuse with an error, or clear `VM_MAYWRITE` in the flags to make the mapping read-only.

A file that stands for many objects, such as the buffers of a [graphics card](drm.md), has `mmap_file`. It returns another file for the offset, often made with `anon_inode_getfile`, and that one is mapped. Its `release` is called when the last mapping is gone.

Files that are cached also need `fsync`, which `msync` uses too.

## Watching files

`kernel/fs/inotify.c`, option `INOTIFY`, has the watches of `inotify`. Each belongs to an inode and holds it in memory. Whoever changes something calls one of these:

| Function | For |
|---|---|
| `fsnotify_file(file, mask)` | An open file. Those who watch its directory learn it, too |
| `fsnotify_dentry(dentry, mask)` | A path |
| `fsnotify(dir, mask, name, cookie)` | An entry of a directory |

`file_read`, `file_write` and the functions for paths do it already, so filesystems have nothing to do. Without watches it costs one comparison. `notify_lock` also protects the names and parents of entries, which only `rename` changes.

`splice` and its relatives copy the data inside the kernel. Pages do not change their owner.
