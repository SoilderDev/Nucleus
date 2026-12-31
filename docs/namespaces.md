# Users, capabilities and namespaces

`kernel/proc/cred.c`, `kernel/proc/nsproxy.c`, `kernel/fs/namespace.c`, `kernel/syscall/cred.c`, `<nucleus/proc/cred.h>`, `<nucleus/proc/nsproxy.h>`

This is what programs like Bubblewrap and Flatpak build their containers from. The calls and files are those of Linux.

## Credentials

Every task has a `struct cred`: its user and group ids, supplementary groups, capabilities and user namespace. `commit_creds()` changes that of the current task. Files are used as `fsuid` and `fsgid`, which follow the effective ids unless `setfsuid` changes them.

The rights of user 0 are split into the capabilities of Linux. Ask for one of them instead of comparing ids:

| Function | Question |
|---|---|
| `capable(cap)` | Does the task have this right over the whole system? For devices, disks, the clock and so on |
| `ns_capable(ns, cap)` | Does it have the right over what belongs to this user namespace? |
| `capable_wrt_inode(inode, cap)` | Over this file, whose owner has to exist in the namespace of the task? |
| `inode_owner_or_capable(inode)` | May it act as the owner of the file? |

Files have no capabilities of their own, so `execve` gives them only to user 0 and to programs that get ambient ones. The securebits and the bounding set work as described in `capabilities(7)`.

## Ids

The kernel works with the ids of the first user namespace everywhere. A namespace has maps, written to `/proc/PID/uid_map` and `gid_map`, that say what they are called inside.

- `make_kuid(ns, uid)` turns a number from a program into one of the kernel, or `INVALID_ID`.
- `from_kuid_munged(ns, uid)` turns it back. Users without a number in the namespace are 65534, *nobody*.

Do this once, where the number enters or leaves the kernel.

## Namespaces

`task->nsproxy` has the namespaces of a task. Tasks share one, and it never changes: `unshare` and `setns` replace it. Each namespace begins with a `struct ns_common` and belongs to a user namespace, in which its creator has all capabilities. So everybody can make a user namespace and then the others, but gets no rights over anything outside.

| Type | Flag | What is separate |
|---|---|---|
| `user` | `CLONE_NEWUSER` | User and group ids, capabilities |
| `mnt` | `CLONE_NEWNS` | What is mounted where |
| `uts` | `CLONE_NEWUTS` | Name of the host and domain |

The links in `/proc/PID/ns` lead to files that keep a namespace alive, and that `setns` takes.

### Mounts

`kernel/fs/namespace.c` has a tree of mounts for each namespace. The tree has a reference to its mounts, and so have paths. `umount -l` takes a mount out of the tree at once, and it goes away with its last path. That can happen with any lock held, so a thread does the rest.

- `mount --bind`, `--rbind` and `--move` work with directories and files. A bind mount is a mount whose root is somewhere inside of the filesystem.
- `pivot_root` works from any root directory, also from the one in memory that Linux refuses.
- In a namespace that belongs to another user namespace, only the types with `userns_mount` can be mounted: `tmpfs`, `proc`, `sysfs` and `devpts`. The mounts it began with are locked: they cannot be taken away one by one, and stay read-only, `nosuid`, `nodev` and `noexec` if they were.
- Each `devpts` in a container has its own terminals. Their numbers are counted together with those outside.
- Mounts never spread between namespaces. Making them private, slave or unbindable changes nothing, and making them shared fails with `EINVAL`.
- The calls for mounts that came after Linux 5.1, like `fsopen` and `move_mount`, do not exist. Programs use `mount` instead.
