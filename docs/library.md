# Kernel library

There is no C library. `<stdint.h>`, `<stddef.h>`, `<stdbool.h>` and `<stdarg.h>` come from the compiler; everything else is below.

## Types

`<nucleus/kernel.h>` defines:

| Type | Size |
|---|---|
| `u8`, `u16`, `u32`, `u64`, `i8`, `i16`, `i32`, `i64` | As named |
| `usize`, `uptr` | 64-bit unsigned |
| `isize`, `iptr` | **32-bit** signed, unlike their Rust namesakes |
| `ssize_t`, `off_t` | 64-bit signed |
| `cstr` | `const char*` |

`u64` is `unsigned long long` and `usize` is `unsigned long`. Print them with `%llu` and `%lu` respectively.

## Logging

`<nucleus/stdio.h>`

```c
pr_info("mydev: found %d ports\n", count);
```

The levels are `pr_emerg`, `pr_alert`, `pr_crit`, `pr_err`, `pr_warn`, `pr_notice`, `pr_info` and `pr_debug`. `pr_emerg` also [panics](#panic), so use it only when the kernel cannot go on. Messages above the current level are only kept in the log. The default prints everything; change it with `log_set_level(LOG_WARN)` or `loglevel=4` on the [kernel command line](building.md#kernel-command-line). Once the first program runs, the consoles show `pr_crit` and worse only, so use these when data or a device is lost, and `pr_err` for the rest. Timestamps stay at zero until the timer starts. A line, with its prefix, is cut at 1151 characters.

Output goes to port `0xE9` and to the [system console](terminals.md#the-system-console), and stays in memory for `dmesg`. Logging works from the first line of `arch_main` and in interrupt handlers. `debugf` prints without a prefix.

### Format support

`%c %s %d %i %u %o %x %X %p %%`, with the flags `-`, `0`, `+` and `#`, a width and precision (also as `*`), and `h`, `hh`, `l`, `ll`, `z` or `t`.

- An unknown specifier, such as `%f`, is printed as text without using its argument, so later values are wrong too.
- `%p` prints no `0x`.
- `snprintf` returns the number of characters **written**, not the number needed, so it cannot be used to detect truncation in the standard way.
- `sprintf` assumes a 4096-byte buffer. Use `snprintf`.

## Panic

`kernel_panic(fmt, ...)` in `<nucleus/smp/panic.h>` stops the other CPUs, logs the message and halts. It never returns. `pr_emerg` does the same. Log details that belong to the panic first, with `pr_alert`.

## Strings

`<nucleus/string.h>` has the usual `mem*` and `str*` functions with standard behaviour, including the pitfall that `strncpy` may not terminate the result. `strcpy` returns nothing. `append` is `strcat` without a return value. Prefer `strtok_r` to `strtok`, whose state is kept per CPU. `kstrtou32` converts text to a number.

`<nucleus/util/utf.h>` converts between UTF-8 and UTF-16, for names on disks. `<nucleus/util/crc.h>` has the checksums CRC-16 and CRC-32C.

## Lists

`<nucleus/util/list.h>` provides circular doubly linked lists embedded in structures, as in Linux:

```c
struct item {
    int value;
    struct list_head node;
};

static LIST_HEAD(items);

list_add_tail(&item->node, &items);

struct item* it;
list_for_each_entry(it, &items, node)
    pr_info("%d\n", it->value);
```

Use `list_for_each_entry_safe` if the loop removes entries. Lists have no locking of their own.

## Numbers for pointers

`<nucleus/util/idr.h>`

A `struct idr` gives out small numbers for objects, such as handles for programs: `idr_alloc` returns the lowest free one from 1 on, and `idr_find` and `idr_remove` return the pointer or `NULL`. Protect it with a lock of your own.

## Errors in pointers

`<nucleus/errno.h>`

A function that returns a pointer can return an error in it: `return ERR_PTR(-ENOMEM);`. The caller checks it with `IS_ERR(pointer)` and gets the number from `PTR_ERR(pointer)`. Say so in the header, because most functions return `NULL` instead.

## Locks

| Type | Header | Use |
|---|---|---|
| `spinlock_t` | `<nucleus/util/spinlock.h>` | Short sections; the `_irqsave` functions for data shared with interrupt handlers |
| `mutex_t` | `<nucleus/util/mutex.h>` | Anything that can sleep or take long; never in interrupt handlers |

```c
static spinlock_t lock = SPINLOCK_INIT;

u64 flags = lock_acquire_irqsave(&lock);
/* ... */
lock_release_irqrestore(&lock, flags);
```

A task that waits for a `mutex_t` sleeps, and gets the mutex in the order of arrival. See [lock ordering](architecture.md#lock-ordering).

## Lists without locks for readers

`<nucleus/util/rcu.h>`

Lists that are read often and changed rarely, such as the routes, can be read without a lock (read-copy-update). A reader walks the list with `list_for_each_entry_rcu`, and must not sleep before the last use of what it finds. To change the list, take a lock that keeps other changes away, and use `list_add_rcu` and `list_del_rcu`. Free an entry with `call_rcu`, which waits until nobody can see it any more, or after `synchronize_rcu`.

## Wait queues

`<nucleus/util/wait.h>`

```c
static DECLARE_WAIT_QUEUE_HEAD(queue);

wait_event(queue, data_ready);    /* waiting side */

data_ready = true;                /* waking side, e.g. an interrupt handler */
wake_up_all(&queue);
```

Set the condition before waking, and read it with an atomic load or through a `volatile`. The condition can be evaluated several times, also after it became true, so it must not take or count anything. `wait_event` puts the task to sleep and ignores signals. Prefer `wait_event_interruptible` for anything a user program can wait for: it returns `-ERESTARTSYS` if a signal arrives, which the caller must [pass on](processes.md#signals). `wait_event_deadline` and `wait_event_interruptible_deadline` also stop at a given tick.

Never wait in an interrupt handler or while holding a lock that the waking side needs.

## Completions

`<nucleus/util/completion.h>`

A completion waits for one event, such as the end of a transfer. It can be on the stack:

```c
struct completion done;

init_completion(&done);
start_transfer(&done);                              /* its interrupt handler calls complete(&done) */

if (!wait_for_completion_timeout(&done, 1000))      /* ms */
    stop_transfer();                                /* before `done` goes out of scope */
```

## Work for later

`<nucleus/util/workqueue.h>`

`schedule_work` runs a function in the thread `kworker`, where it may sleep. Use it when an interrupt handler finds something longer to do. Prepare the `struct work_struct` with `init_work`, and call `cancel_work_sync` before you free what it is part of. All work shares the thread, so do not wait for long.

If the work does have to wait, make a thread for it with `alloc_ordered_workqueue(name)`, and use `queue_work`. It does its work in the order it came. `flush_workqueue` waits until there is nothing left, and `destroy_workqueue` ends the thread.
