# System calls

`kernel/syscall/`, `arch/x86_64/syscall_entry.asm`, `<nucleus/syscall.h>`

System calls use the x86_64 Linux ABI: the same numbers, registers, structures, flags and error codes. The number goes in `rax`, arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8` and `r9`, and the result comes back in `rax`, with errors as `-4095` to `-1`. `rcx` and `r11` are overwritten. `int 0x80` takes the [calls of 32-bit programs](ia32.md).

`uname` reports `Linux`, because Steam and many installers do not go on otherwise, with a release of `6.6.0-nucleus`, as C libraries check that the version is recent enough. Without `CONFIG_UNAME_LINUX` the name is `Nucleus`. The [version of Nucleus](../CONTRIBUTING.md#versions) is in the `version` field, which `uname -v` shows.

## Implemented

| Area | Calls |
|---|---|
| Reading and writing | `read` `write` `pread64` `pwrite64` `readv` `writev` `preadv` `pwritev` `preadv2` `pwritev2` `lseek` `sendfile` `splice` `tee` `vmsplice` `copy_file_range` |
| Descriptors | `open` `openat` `creat` `close` `close_range` `dup` `dup2` `dup3` `pipe` `pipe2` `fcntl` `flock` `ioctl` |
| Waiting | `poll` `ppoll` `select` `pselect6` `epoll_create` `epoll_create1` `epoll_ctl` `epoll_wait` `epoll_pwait` `epoll_pwait2` `eventfd` `eventfd2` `signalfd` `signalfd4` `timerfd_create` `timerfd_settime` `timerfd_gettime` `inotify_init` `inotify_init1` `inotify_add_watch` `inotify_rm_watch` |
| Files and directories | `access` `faccessat` `faccessat2` `mkdir` `mkdirat` `mknod` `mknodat` `unlink` `unlinkat` `rmdir` `symlink` `symlinkat` `link` `linkat` `rename` `renameat` `renameat2` `readlink` `readlinkat` `truncate` `ftruncate` `fallocate` `getdents` `getdents64` `chdir` `fchdir` `chroot` `getcwd` `umask` `mount` `umount2` `pivot_root` `fsync` `fdatasync` `sync` `syncfs` `fadvise64` `readahead` |
| File attributes | `stat` `lstat` `fstat` `newfstatat` `statx` `statfs` `fstatfs` `chmod` `fchmod` `fchmodat` `chown` `lchown` `fchown` `fchownat` `utime` `utimes` `futimesat` `utimensat`, and the `xattr` calls, which say that there are none |
| Memory | `brk` `mmap` `munmap` `mprotect` `mremap` `madvise` `msync` `mlock` `mlock2` `munlock` `mlockall` `munlockall` `memfd_create` `membarrier` |
| Processes | `fork` `vfork` `clone` `clone3` `execve` `execveat` `exit` `exit_group` `wait4` `waitid` `getpid` `gettid` `getppid` `getpgrp` `getpgid` `setpgid` `getsid` `setsid` `set_tid_address` `arch_prctl` `prctl` `personality` `pidfd_open` `pidfd_send_signal` `pidfd_getfd` |
| Debugging | `ptrace` `process_vm_readv` `process_vm_writev` |
| Scheduling | `sched_yield` `sched_setaffinity` `sched_getaffinity` `sched_setscheduler` `sched_getscheduler` `sched_setparam` `sched_getparam` `sched_get_priority_max` `sched_get_priority_min` `sched_getattr` `sched_setattr` `sched_rr_get_interval` `setpriority` `getpriority` `getcpu` |
| Threads | `futex` `set_robust_list` `get_robust_list` |
| Signals | `kill` `tkill` `tgkill` `rt_sigaction` `rt_sigprocmask` `rt_sigpending` `rt_sigtimedwait` `rt_sigsuspend` `rt_sigqueueinfo` `rt_tgsigqueueinfo` `rt_sigreturn` `sigaltstack` `pause` `restart_syscall` |
| Users | `getuid` `geteuid` `getgid` `getegid` `setuid` `setgid` `setreuid` `setregid` `setresuid` `getresuid` `setresgid` `getresgid` `getgroups` `setgroups` `setfsuid` `setfsgid` `capget` `capset` |
| [Namespaces and filters](namespaces.md) | `unshare` `setns` `seccomp` |
| [System V IPC](namespaces.md#system-v-ipc) | `shmget` `shmat` `shmdt` `shmctl` `semget` `semop` `semtimedop` `semctl` `msgget` `msgsnd` `msgrcv` `msgctl` |
| Time | `clock_gettime` `clock_settime` `clock_getres` `clock_nanosleep` `nanosleep` `gettimeofday` `settimeofday` `time` `getitimer` `setitimer` `alarm` `timer_create` `timer_settime` `timer_gettime` `timer_getoverrun` `timer_delete` |
| Sockets | `socket` `socketpair` `bind` `connect` `listen` `accept` `accept4` `shutdown` `getsockname` `getpeername` `setsockopt` `getsockopt` `sendto` `recvfrom` `sendmsg` `recvmsg` `sendmmsg` `recvmmsg` |
| System | `uname` `sethostname` `setdomainname` `sysinfo` `getrlimit` `setrlimit` `prlimit64` `getrusage` `times` `getrandom` `reboot` `syslog` `vhangup` |

Any other number returns `-ENOSYS`, so programs can fall back. Notable gaps:

- POSIX message queues, `io_uring`, `fanotify`, `openat2`, and the calls for mounts since Linux 5.2.
- Timers of `timer_create` that count CPU time.
- No filesystem stores extended attributes.
- Sockets other than internet, [packet](networking.md), [UNIX and netlink](sockets.md).
- Unsupported options of implemented calls fail with an error rather than being ignored.
- There is no vDSO.
- `getrusage` always reports a `ru_maxrss` of 0.

## Adding a system call

Put it in the file of its area. It is registered through a linker section, so there is no table to edit:

```c
SYSCALL_DEFINE2(example, const struct thing*, user_thing, u32, flags) {
    struct thing thing;

    if (flags) return -EINVAL;
    if (copy_from_user(&thing, user_thing, sizeof(thing))) return -EFAULT;

    return do_example(&thing);
}
```

The name must have a `__NR_` number in `<nucleus/unistd.h>`.

- Use only names, numbers and structures that Linux has. Compare the behaviour, including which error wins when several apply, by running the same test on Linux.
- Pointers come from the program. Access them only through [`<nucleus/uaccess.h>`](memory.md#user-memory).
- Reject flags you do not support.
- Never return one of the internal codes above 511, except `-ERESTARTSYS` and its relatives after a signal interrupted a wait.

## Testing

```sh
tests/run.sh -enable-kvm -cpu host
```

| Source | Tests |
|---|---|
| `syscalls.c` | Files, memory, processes, signals, time. Built as static, static-PIE, dynamic PIE and dynamic non-PIE |
| `ns.c` | [Capabilities and namespaces](namespaces.md), as user 0 and as anybody else |
| `sysvipc.c` | [Shared memory, semaphores and message queues](namespaces.md#system-v-ipc) of System V |
| `seccomp.c` | [Filters for system calls](namespaces.md#filters-for-system-calls) |
| `net.c` | The [network](networking.md#testing) over `lo`. Runs in a network namespace of its own on your Linux |
| `io.c` | UNIX and netlink sockets, `epoll`, `eventfd`, `signalfd`, `timerfd` |
| `events.c` | `inotify`, POSIX timers, pidfds, `splice` |
| `ia32.c` | [32-bit](ia32.md#testing) system calls, segments and signals |
| `debug.c` | `ptrace` and access to other processes |
| `block.c` | Disks and partitions. Overwrites `/dev/sda`, but only if it starts with the marker that `run.sh` writes, so it does nothing on your Linux |
| `fs.c` | All disk filesystems except ISO 9660, on `/dev/sdb` if it has the marker of `run.sh`. The script checks the disk with `e2fsck`, `fsck.fat`, `fsck.exfat` and `ext1.c` afterwards |
| `sysfs.c` | `/sys` |
| `usb.c` | [USB](usb.md) devices as programs see them, and unbinding a keyboard on each kind of controller |
| `sound.c`, `drm.c` | [Sound](sound.md) and [graphics cards](drm.md#testing), only with those of QEMU |
| `dev.c` | Terminals, `/proc`, and on Nucleus only the screen and keyboard |

The script runs everything on the Linux you are using, and then the same files on Nucleus. To run one group, give its name to the program: `build/tests/root/tests/io epoll`. A check that fails on Linux is a wrong check. Without the options, QEMU emulates the CPU. The script needs a host C compiler with static libraries, `cpio` and QEMU, and for `fs.c` also `sfdisk`, e2fsprogs, dosfstools and exfatprogs; output is kept in `build/tests/`.

## Tracing

Enable "Trace system calls" in `make menuconfig` to log each call with its arguments and result.
