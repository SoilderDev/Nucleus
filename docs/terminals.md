# Terminals and the console

`kernel/tty/`, `drivers/tty/`, `<nucleus/tty/tty.h>`, `<nucleus/tty/console.h>`

| File | Contents |
|---|---|
| `tty.c` | Devices, open files, hangups, driver registration |
| `n_tty.c` | Line editing, echo, special characters, reading and writing |
| `tty_ioctl.c`, `tty_jobctl.c` | `termios` and other ioctls; sessions, foreground groups, controlling terminals |
| `pty.c` | `/dev/ptmx` and `devpts` |
| `vt.c`, `vt_ioctl.c`, `keyboard.c` | Virtual terminals: the screen, escape codes, the key map |
| `console.c` | The system console, `/dev/console`, `/dev/kmsg` |
| `drivers/tty/serial8250.c` | `/dev/ttyS0` to `/dev/ttyS3` |

| Device | Terminal |
|---|---|
| `/dev/tty1` – `/dev/tty63` | Virtual terminals; Alt+F1 to Alt+F12 switch |
| `/dev/tty0` | The virtual terminal on the screen |
| `/dev/tty` | The controlling terminal of the process |
| `/dev/console` | The system console |
| `/dev/ptmx`, `/dev/pts/N` | Pseudo terminals; mount `devpts` on `/dev/pts` |

The virtual terminals understand the escape codes of `TERM=linux`, including 256 and 24-bit colours, and UTF-8. Ctrl+Alt+Del restarts the machine, or sends `SIGINT` to process 1 after `reboot(RB_DISABLE_CAD)`.

The cursor blinks, and stays on while something is written. `ESC [ ? 12 l` stops the blinking, `ESC [ ? 12 h` starts it again.

## The system console

Kernel messages go to the registered consoles. `console=` on the [command line](building.md#kernel-command-line) selects them, and the last one given becomes `/dev/console`. Without it, the first that exists is used: `tty0`, `ttyS0`, or port `0xE9`.

```text
console=ttyS0 console=tty0     messages on both, /dev/console is the screen
```

Once the first program runs, the consoles only show critical errors (`pr_crit` and worse), so that messages do not get between what people type. `dmesg` still has all of them, and `dmesg -n 8` shows them on the console again.

Port `0xE9` gets every message up to `loglevel=`, also later. Before the consoles exist, so does the first serial port.

The log is kept in memory. `dmesg` and the `syslog` system call read it, and `/dev/kmsg` reads and writes it.

A console is a `struct console` passed to `register_console`. Its `write` can be called in any context, so it must not sleep.

## Writing a terminal driver

Fill in a `tty_driver` with `tty_operations`, call `tty_register_driver`, then `tty_register_device` for each port. `write` and `write_room` are required.

- Input: call `tty_receive` from any context. It handles echo, editing and signals.
- Output: `write` takes as much as fits and returns the amount. Call `tty_wakeup` when there is room again.

`write`, `write_room` and most other operations run with `tty->lock` held and interrupts off. The locks nest as slave → master → driver → `tasklist_lock`, and all of them inside `tty_mutex`.

## Limitations

- No combining, double-width or right-to-left characters on virtual terminals, and no scrollback.
- The key map is US English. Programs can change it with `KDSKBENT`, but strings (`KDSKBSENT`) and dead keys are missing.
- `N_TTY` is the only line discipline.
