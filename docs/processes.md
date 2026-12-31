# Processes and scheduling

`kernel/proc/`, `arch/x86_64/process.c`, `<nucleus/proc/sched.h>`

The process code follows the structure and names of Linux: a `task_struct` per thread, sharing an `mm_struct`, `files_struct`, `fs_struct`, `signal_struct` and `sighand_struct` as the `CLONE_*` flags say.

| File | Contents |
|---|---|
| `sched.c` | Run queues, context switch, wakeups, affinity, CPU time |
| `fork.c` | `kernel_clone`, `kernel_thread` |
| `exit.c` | Exit, `wait4` and `waitid`, reparenting |
| `exec.c` | `execve`, scripts (`#!`), credentials |
| `binfmt_elf.c` | ELF loader |
| `signal.c` | Sending, delivering and stopping |
| `futex.c` | Futexes, robust lists |
| `pid.c` | Pids, process groups, sessions |

## Running a program

Without an init program the kernel has nothing to run and idles. Pack a directory into the image as the first filesystem:

```sh
make iso INITRAMFS=path/to/root
```

The archive (cpio, "newc" format) is unpacked into the root `ramfs`. With `root=`, [a disk](filesystems.md#the-root-filesystem) becomes the root instead. The kernel then starts pid 1, with `/dev/console` as descriptors 0 to 2, from the first of these that exists: the `init=` option of the kernel command line, `/init`, `/sbin/init`, `/etc/init`, `/bin/init`, `/bin/sh`. Pid 1 must not exit; the kernel panics if it does.

Programs built for x86_64 Linux run unchanged, within the [limits below](#limitations). A static one needs only itself:

```sh
mkdir -p root && gcc -static -o root/init init.c && make iso INITRAMFS=root
```

A dynamic one also needs its interpreter and libraries at the paths that `ldd` prints. [`/dev/console`](terminals.md#the-system-console) is normally the screen and keyboard. An init program that starts a shell should first call `setsid` and open a terminal such as `/dev/tty1`, or job control does not work.

## Executables

`load_elf_binary` accepts 64-bit x86 ELF files of both types, and [32-bit ones](ia32.md):

| Kind | ELF type | Loaded at |
|---|---|---|
| Non-PIE | `ET_EXEC` | The addresses in the file |
| PIE with an interpreter | `ET_DYN` | `0x555555554000` plus a random offset |
| Static PIE, or the interpreter run directly | `ET_DYN` | The `mmap` area |

If there is a `PT_INTERP` segment, the interpreter is mapped too and starts first. The stack holds the arguments, environment and auxiliary vector as in Linux. `norandmaps` on the kernel command line, or `personality(ADDR_NO_RANDOMIZE)`, turns address randomisation off.

Pages are read when they are first touched. `fork` shares pages copy-on-write.

## Scheduler

Each CPU has a run queue ordered by virtual run time, weighted by the nice value as in CFS. An idle CPU takes tasks from others. The timer tick and wakeups set `need_resched`, which is acted on when returning to user mode.

**The kernel is not preemptible.** Kernel code runs until it sleeps, so long loops should call `cond_resched()`.

To sleep, use a [wait queue or mutex](library.md#wait-queues). `schedule()` is the primitive below them:

```c
set_current_state(TASK_INTERRUPTIBLE);
if (!condition)
    schedule();
set_current_state(TASK_RUNNING);
```

Never sleep with a spinlock held, with interrupts disabled or in an interrupt handler.

`kernel_thread(fn, arg, name, cpu)` starts a kernel thread; `cpu` is -1 for any.

## Signals

All 64 signals exist, with queued real-time signals, stop and continue, alternate stacks and restarted system calls. A signal is delivered on the way back to user mode, in `exit_to_user_mode`. The frame on the user stack has the Linux layout.

An interruptible wait returns `-ERESTARTSYS` when a signal arrives. Pass it on unchanged: the signal code turns it into a restart or `-EINTR`.

## Tracing

`ptrace` (`kernel/proc/ptrace.c`, `arch/x86_64/ptrace.c`) supports the requests of Linux for x86-64: both ways to attach, single steps, system call stops, all events, registers, memory and signals. GDB works with breakpoints, threads and `attach`.

`tasklist_lock` protects who traces whom, `siglock` the state of a stop. A stopped tracee is in `TASK_TRACED`, and its tracer waits for it with `wait4` like for a child.

`ptrace_may_access` decides who may look into a process: the same user, unless the program is setuid or not readable, and user 0. It also guards `process_vm_readv` and the private files in `/proc`.

Debug registers are not implemented, so there are no hardware breakpoints or watchpoints. For watchpoints in GDB, use `set can-use-hw-watchpoints 0`.

## Descriptors for processes

A pidfd (`kernel/proc/pidfd.c`) stands for a process, also after its number belongs to another one. It has a reference to the `signal_struct`, whose `leader` is NULL once the process has been waited for. `poll` reports the end of the process, and `waitid(P_PIDFD)`, `pidfd_send_signal` and `CLONE_PIDFD` work.

## Timers that send signals

`kernel/proc/posix_timer.c` has the timers of `timer_create`. When a periodic one expires, it is not started again before its signal is taken: `dequeue_signal` calls `posix_timer_taken`, which counts the periods in between as the overrun. If the signal was ignored, the timer goes on by itself.

## Out of memory

When a page fault finds no free memory, `out_of_memory` (`kernel/mem/oom.c`) kills the process with the most mapped pages, except init, and tries again. Allocations inside the kernel fail with `-ENOMEM` instead.

## Limitations

- Only SSE state is saved. AVX is not enabled, and programs that use it without checking CPUID crash.
- There are no core dumps or cgroups. [Namespaces](namespaces.md) has what containers need.
- Real-time scheduling policies are refused with `-EPERM`.
- Futexes with priority inheritance (`FUTEX_LOCK_PI`) work, but the owner does not get the priority of those who wait.
- `RLIMIT_NOFILE`, `RLIMIT_NPROC` and `RLIMIT_STACK` are enforced. The other limits are only stored.
