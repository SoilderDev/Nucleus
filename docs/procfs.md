# /proc

`kernel/fs/proc/`, option `PROC_FS`

Mount it with `mount -t proc proc /proc`. The text formats are those of Linux, so `ps`, `top`, `free`, `lsof`, `ss` and `gdb` work.

| File | Contents |
|---|---|
| `root.c` | Mounting, lookup, listing |
| `base.c` | `/proc/PID` and `/proc/PID/task/TID` |
| `fd.c` | `fd/` and `fdinfo/` |
| `misc.c` | Files about the whole system |
| `sysctl.c` | `/proc/sys` |

Processes have `auxv`, `cmdline`, `comm`, `cwd`, `environ`, `exe`, `fd`, `fdinfo`, `limits`, `maps`, `mem`, `mountinfo`, `mounts`, `net`, `oom_score`, `oom_score_adj`, `personality`, `root`, `stat`, `statm`, `status`, `syscall`, `task` and `wchan`.

The system has `cmdline`, `consoles`, `cpuinfo`, `devices`, `diskstats`, `fb`, `filesystems`, `interrupts`, `loadavg`, `meminfo`, `misc`, `partitions`, `stat`, `swaps`, `uptime`, `version`, `vmstat`, `bus/input/devices` and `tty/drivers`. `net` has the files of the [network](networking.md) that tools such as `netstat` read.

## Adding a file

Files are entries in a table. For one about the system, write a function that prints everything, and add it to the table in `misc.c`:

```c
static void show_answer(struct seq_file* m) {
    seq_printf(m, "%d\n", 42);
}

PROC_FILE("answer", show_answer),
```

The function may be called again with a larger buffer, so it must not change anything. For files about a process, use `show_task` in `base.c`, and set `is_private` if only those who may trace the process should read it.

A number in `/proc/sys` that can be changed needs only an entry `PROC_INT("name", &variable, lowest, highest)` in `sysctl.c`.

## Limitations

- `smaps`, `pagemap`, `io`, `sched`, `cgroup`, `ns` and `attr` are missing, and so are `VmPeak` and `VmHWM` in `status`.
- `wchan` is always 0.
- Only the host name, domain name, `dev/tty/legacy_tiocsti`, the settings in `sys/net` and a process's own `comm` and `oom_score_adj` can be written.
