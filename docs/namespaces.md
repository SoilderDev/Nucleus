# Users, capabilities and namespaces

`kernel/proc/cred.c`, `kernel/proc/nsproxy.c`, `kernel/proc/pid.c`, `kernel/proc/seccomp.c`, `kernel/fs/namespace.c`, `kernel/net/net_namespace.c`, `kernel/ipc/`, `kernel/syscall/cred.c`, `<nucleus/proc/cred.h>`, `<nucleus/proc/nsproxy.h>`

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
| `pid` | `CLONE_NEWPID` | Numbers of processes |
| `net` | `CLONE_NEWNET` | Interfaces, addresses, routes, ports |
| `ipc` | `CLONE_NEWIPC` | [System V IPC](#system-v-ipc) |

There are no namespaces for control groups and clocks, because Nucleus has no control groups.

The links in `/proc/PID/ns` lead to files that keep a namespace alive, and that `setns` takes. They can be mounted on another file, which keeps the namespace without a process, as `ip netns` does. `/proc/sys/user/max_user_namespaces` limits how many user namespaces each user may have, and with 0, there are no new ones.

### Mounts

`kernel/fs/namespace.c` has a tree of mounts for each namespace. The tree has a reference to its mounts, and so have paths. `umount -l` takes a mount out of the tree at once, and it goes away with its last path. That can happen with any lock held, so a thread does the rest.

- `mount --bind`, `--rbind` and `--move` work with directories and files. A bind mount is a mount whose root is somewhere inside of the filesystem.
- `pivot_root` works from any root directory, also from the one in memory that Linux refuses.
- In a namespace that belongs to another user namespace, only the types with `userns_mount` can be mounted: `tmpfs`, `proc`, `sysfs` and `devpts`. The mounts it began with are locked: they cannot be taken away one by one, and stay read-only, `nosuid`, `nodev` and `noexec` if they were.
- Each `devpts` in a container has its own terminals. Their numbers are counted together with those outside.
- Mounts never spread between namespaces. Making them private, slave or unbindable changes nothing, and making them shared fails with `EINVAL`.
- The calls for mounts that came after Linux 5.1, like `fsopen` and `move_mount`, do not exist. Programs use `mount` instead.

### Processes

The kernel has one number for each task, that of the first namespace, and uses it everywhere: `task->pid`, process groups, sessions, credentials of sockets. In a namespace below, a task has another one for each level.

- `pid_vnr(pid)` turns a number of the kernel into what the current task calls it, or 0 if that is outside of its namespace. `pid_nr_ns(pid, ns)` does so for any namespace.
- `vpid_to_pid(nr)`, `find_task_by_vpid(nr)` and `find_get_task_by_vpid(nr)` go the other way.

As with ids, do this once where the number enters or leaves the kernel. A task never leaves its namespace: `unshare` and `setns` are about the children it will have.

The first process of a namespace has the number 1. It gets the orphans, cannot be killed from inside, and takes all others with it when it ends. `prctl(PR_SET_CHILD_SUBREAPER)` lets any other process collect the orphans below it.

A `/proc` shows the processes of the namespace in which it was mounted.

### Network

A new namespace has nothing but its own `lo`, which is down. `struct net` in `<nucleus/net/net_namespace.h>` stands for it: sockets, interfaces, routes and packets lead to theirs. `current_net()` is that of the current task, `init_net` the first one.

- Interfaces cannot move to another namespace and there are no `veth` pairs, so a namespace has no way to the outside. Sandboxes use it to cut a program off.
- Names and ports of sockets are separate, also those of abstract UNIX sockets and of netlink.
- `lo` is interface 1 everywhere. The numbers of all others are unique over all namespaces.
- `/sys/class/net` shows the first namespace, `/proc/net` that of the reader.
- Ask `net_capable(net, cap)` before a change to the network, not `capable`.

A namespace ends when no socket and no task uses it any more. Its own work queue then takes down the interfaces.

## System V IPC

`kernel/ipc/`, option `SYSVIPC`, has shared memory, semaphores and message queues. Objects are found by their key and stay until somebody removes them, so `ipcs` and `ipcrm` are worth a look after a crash. A segment of shared memory is a file in memory, of which `shmat` makes an ordinary mapping. `/proc/sysvipc` lists everything, and the limits are in `/proc/sys/kernel`.

## Filters for system calls

A program can give up system calls with `seccomp`. Its filters are classic BPF programs (`<nucleus/bpf.h>`, the same that sockets use) that see the number and the arguments, not what pointers lead to. All filters of a task run before each call, and the most severe answer counts. They go to children, stay over `execve`, and cannot be taken away.

Every answer of Linux works, except `SECCOMP_RET_USER_NOTIF`, for which `SECCOMP_GET_ACTION_AVAIL` says so. An answer that nobody knows ends the process. Only tasks with filters pay for them: `SYSCALL_WORK_SECCOMP` in `task->syscall_work` sends them the slow way.
