#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/console.h>
#include <nucleus/uaccess.h>

#define MAX_CHOICES 8
#define LINE_SIZE   1024
#define WAKE_TICKS  20

static LIST_HEAD(consoles);
static struct console* preferred = NULL;
static DECLARE_WAIT_QUEUE_HEAD(log_wait);

static void write_record(struct console* con, const struct log_record* record, cstr text, usize length) {
    char line[LINE_SIZE + 32];
    u64 us = record->time / 1000;
    int size = snprintf(line, sizeof(line), "[%5llu.%06llu] %.*s\n", us / 1000000, us % 1000000, (int)length, text);

    con->write(con, line, size);
}

// No lock: consoles are never removed, and printk() has to work everywhere
static void write_consoles(const struct log_record* record, cstr text, usize length) {
    struct console* con;

    list_for_each_entry(con, &consoles, node) {
        if (con->active)
            write_record(con, record, text, length);
    }
}

void console_flush_on_panic(void) {
    struct console* con;

    list_for_each_entry(con, &consoles, node) {
        if (con->active && con->flush)
            con->flush(con);
    }
}

void register_console(struct console* con) {
    list_add_tail(&con->node, &consoles);
}

struct tty_struct* console_tty(void) {
    if (!preferred) return NULL;
    if (preferred->device) return preferred->device(preferred);

    struct tty_struct** slot = &preferred->driver->ttys[preferred->index];

    if (!*slot)
        *slot = tty_alloc(preferred->driver, preferred->index);

    return *slot;
}

int consoles_list(char* buf) {
    struct console* con;
    int length = 0;

    // The one behind /dev/console is the last
    list_for_each_entry(con, &consoles, node) {
        if (con->active && con != preferred)
            length += sysfs_emit_at(buf, length, "%s ", con->name);
    }

    return length + sysfs_emit_at(buf, length, "%s\n", preferred ? preferred->name : "");
}

void consoles_show(struct seq_file* m) {
    struct console* con;

    list_for_each_entry(con, &consoles, node) {
        char name[24];

        if (!con->active) continue;

        snprintf(name, sizeof(name), "%s", con->name);
        seq_printf(m, "%-21s -W- (E%c%c  )    %4u:%u\n", name, con == preferred ? 'C' : ' ', 'p',
                   con->driver->major, con->driver->first_minor + con->index);
    }
}

static void activate(struct console* con) {
    struct log_record record;
    static char text[LINE_SIZE];
    u64 seq = con->first_seq;

    if (con->active) return;

    while (log_read(&seq, &record, text, sizeof(text))) {
        if (record.level <= log_get_console_level())
            write_record(con, &record, text, record.length);
    }

    con->active = true;
}

static struct console* find_console(cstr name) {
    struct console* con;

    // Options such as the speed come behind a comma
    usize length = strchr(name, ',') ? (usize)(strchr(name, ',') - name) : strlen(name);

    list_for_each_entry(con, &consoles, node) {
        if (strlen(con->name) == length && !strncmp(con->name, name, length))
            return con;
    }

    return NULL;
}

// A last resort, so that programs always have an output

static usize debug_tty_write(struct tty_struct* tty, const u8* buf, usize count) {
    (void)tty;

    debug_write((char*)buf, count);

    return count;
}

static usize debug_tty_room(struct tty_struct* tty) {
    (void)tty;

    return TTY_BUFFER_SIZE;
}

static const struct tty_operations debug_ops = { .write = debug_tty_write, .write_room = debug_tty_room };

static struct tty_driver debug_driver = {
    .name = "ttyprintk",
    .driver_name = "ttyprintk",
    .major = TTYAUX_MAJOR,
    .first_minor = 3,
    .count = 1,
    .ops = &debug_ops,
};

// Messages are there already
static void debug_console_write(struct console* con, cstr text, usize length) {
    (void)con;
    (void)text;
    (void)length;
}

static struct console debug_console = {
    .name = "ttyprintk",
    .driver = &debug_driver,
    .write = debug_console_write,
    .priority = 100,
};

// Runs when all drivers have registered their consoles
static int console_init(void) {
    char name[32];
    struct console* con;

    debug_driver.init_termios = tty_std_termios;
    debug_driver.init_termios.c_oflag = 0;
    tty_register_driver(&debug_driver);
    register_console(&debug_console);

    for (int i = 0; i < MAX_CHOICES && cmdline_get_nth("console", i, name, sizeof(name)) > 0; i++) {
        con = find_console(name);

        if (con) {
            activate(con);
            preferred = con;
        } else {
            pr_warn("console: there is no %s\n", name);
        }
    }

    if (!preferred) {
        list_for_each_entry(con, &consoles, node) {
            if (!preferred || con->priority < preferred->priority)
                preferred = con;
        }

        activate(preferred);
    }

    log_console_write = write_consoles;
    pr_info("console: %s is the system console\n", preferred->name);

    return 0;
}

late_initcall(console_init);

// The kernel log for programs

static u64 syslog_seq = 0;          // read by SYSLOG_ACTION_READ so far
static u64 clear_seq = 0;

#define ACTION_READ          2
#define ACTION_READ_ALL      3
#define ACTION_READ_CLEAR    4
#define ACTION_CLEAR         5
#define ACTION_CONSOLE_OFF   6
#define ACTION_CONSOLE_ON    7
#define ACTION_CONSOLE_LEVEL 8
#define ACTION_SIZE_UNREAD   9
#define ACTION_SIZE_BUFFER   10

#define LOG_BUFFER_SIZE (1 << 17)

// Messages can come from code that must not wake anybody, so a timer looks for
// new ones
static struct timer_list wake_timer;

static void wake_readers(struct timer_list* timer) {
    static u64 last = 0;
    u64 next = log_next_seq();

    if (next != last) {
        last = next;
        wake_up_poll(&log_wait, POLLIN | POLLRDNORM);
    }

    mod_timer(timer, timer_ticks() + WAKE_TICKS);
}

static usize format_record(const struct log_record* record, cstr text, char* out, usize size) {
    u64 us = record->time / 1000;

    return snprintf(out, size, "<%u>[%5llu.%06llu] %.*s\n", record->facility * 8 + record->level, us / 1000000,
                    us % 1000000, (int)record->length, text);
}

// Copies messages from *seq on. Returns the number of bytes.
static i64 copy_log(u64* seq, u64 end, char* user, usize size, char* text, char* line) {
    struct log_record record;
    usize done = 0;
    u64 at = *seq;

    while (at < end && log_read(&at, &record, text, LINE_SIZE)) {
        usize length = format_record(&record, text, line, LINE_SIZE + 64);

        if (length > size - done) break;
        if (user && copy_to_user(user + done, line, length)) return -EFAULT;

        done += length;
        *seq = at;
    }

    return done;
}

static i64 read_log(int action, char* user, int size) {
    char* text = kmalloc(2 * LINE_SIZE + 64);
    char* line = text + LINE_SIZE;
    u64 end = log_next_seq();
    i64 result = 0;

    if (!text) return -ENOMEM;

    if (action == ACTION_READ) {
        result = wait_event_interruptible(log_wait, syslog_seq < log_next_seq());

        if (!result)
            result = copy_log(&syslog_seq, ~0ULL, user, size, text, line);
    } else {
        // The last messages that fit
        u64 start = clear_seq;
        i64 total;

        for (;;) {
            u64 seq = start;

            total = copy_log(&seq, end, NULL, 1 << 30, text, line);
            if (total <= size || start >= end) break;

            // Skip about as many bytes as there are too many
            struct log_record record;

            while (total > size && log_read(&start, &record, text, LINE_SIZE))
                total -= format_record(&record, text, line, LINE_SIZE + 64);
        }

        result = copy_log(&start, end, user, size, text, line);

        if (action == ACTION_READ_CLEAR)
            clear_seq = end;
    }

    kfree(text);

    return result;
}

SYSCALL_DEFINE3(syslog, int, action, char*, buf, int, length) {
    static int saved = -1;              // while the console is off

    if (action != ACTION_READ_ALL && action != ACTION_SIZE_BUFFER && !capable(CAP_SYSLOG)) return -EPERM;

    switch (action) {
    case 0:
    case 1:
        return 0;
    case ACTION_READ:
    case ACTION_READ_ALL:
    case ACTION_READ_CLEAR:
        if (!buf || length < 0) return -EINVAL;

        return length ? read_log(action, buf, length) : 0;
    case ACTION_CLEAR:
        clear_seq = log_next_seq();
        return 0;
    case ACTION_CONSOLE_OFF:
        if (saved < 0)
            saved = log_get_console_level();

        log_set_console_level(LOG_EMERG);
        return 0;
    case ACTION_CONSOLE_ON:
        if (saved >= 0)
            log_set_console_level(saved);

        saved = -1;
        return 0;
    case ACTION_CONSOLE_LEVEL:
        if (length < 1 || length > 8) return -EINVAL;

        // Linux gives the first level that is not shown
        saved = -1;
        log_set_console_level(length - 1);
        return 0;
    case ACTION_SIZE_UNREAD: {
        char* text = kmalloc(2 * LINE_SIZE + 64);
        u64 seq = syslog_seq;

        if (!text) return -ENOMEM;

        i64 result = copy_log(&seq, ~0ULL, NULL, 1 << 30, text, text + LINE_SIZE);

        kfree(text);
        return result;
    }
    case ACTION_SIZE_BUFFER:
        return LOG_BUFFER_SIZE;
    default:
        return -EINVAL;
    }
}

// /dev/kmsg: one message for each read(), and every write() is a new message

struct kmsg_reader {
    u64 seq;
    char text[LINE_SIZE];
};

static int kmsg_open(struct inode* inode, struct file* file) {
    (void)inode;

    struct kmsg_reader* reader = kzalloc(sizeof(*reader));
    if (!reader) return -ENOMEM;

    reader->seq = log_first_seq();
    file->private_data = reader;

    return 0;
}

static void kmsg_release(struct inode* inode, struct file* file) {
    (void)inode;

    kfree(file->private_data);
}

static ssize_t kmsg_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct kmsg_reader* reader = file->private_data;
    struct log_record record;

    if (reader->seq >= log_next_seq()) {
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(log_wait, reader->seq < log_next_seq());
        if (error) return error;
    }

    if (reader->seq < log_first_seq()) {
        reader->seq = log_first_seq();
        return -EPIPE;
    }

    u64 seq = reader->seq;

    if (!log_read(&seq, &record, reader->text, sizeof(reader->text))) return -EAGAIN;

    usize needed = snprintf(buf, count, "%u,%llu,%llu,-;%.*s\n", record.facility * 8 + record.level, record.seq,
                            record.time / 1000, (int)record.length, reader->text);

    // snprintf() returns what it wrote, so check that the end is there
    if (!needed || needed >= count || ((char*)buf)[needed - 1] != '\n') return -EINVAL;

    reader->seq = seq;

    return needed;
}

static ssize_t kmsg_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)file;
    (void)pos;

    cstr text = buf;
    usize length = count;
    u32 priority = 0;
    enum log_level level = LOG_WARN;
    u32 facility = 1;

    if (count > LINE_SIZE) return -EINVAL;

    // <N> in front is the level, and the facility times 8
    if (length > 2 && text[0] == '<') {
        usize at = 1;

        while (at < length && at < 6 && text[at] >= '0' && text[at] <= '9')
            priority = priority * 10 + (text[at++] - '0');

        if (at > 1 && at < length && text[at] == '>') {
            level = priority & 7;
            facility = priority / 8 ? priority / 8 : 1;
            text += at + 1;
            length -= at + 1;
        }
    }

    log_add(level, facility, text, length);

    return count;
}

static off_t kmsg_llseek(struct file* file, off_t offset, int whence) {
    struct kmsg_reader* reader = file->private_data;

    if (offset) return -ESPIPE;

    switch (whence) {
    case SEEK_SET:
        reader->seq = log_first_seq();
        return 0;
    case 3:                         // SEEK_DATA: behind the last clear
        reader->seq = clear_seq;
        return 0;
    case SEEK_END:
        reader->seq = log_next_seq();
        return 0;
    default:
        return -EINVAL;
    }
}

static short kmsg_poll(struct file* file, poll_table_t* table) {
    struct kmsg_reader* reader = file->private_data;

    poll_wait(file, &log_wait, table);

    if (reader->seq < log_first_seq()) return POLLIN | POLLRDNORM | POLLERR | POLLPRI;

    return reader->seq < log_next_seq() ? POLLIN | POLLRDNORM : 0;
}

static const struct file_operations kmsg_fops = {
    .open = kmsg_open,
    .release = kmsg_release,
    .read = kmsg_read,
    .write = kmsg_write,
    .llseek = kmsg_llseek,
    .poll = kmsg_poll,
};

static int kmsg_init(void) {
    static struct cdev cdev = { .name = "mem", .devt = MKDEV(MEM_MAJOR, 11), .count = 1, .fops = &kmsg_fops };

    timer_setup(&wake_timer, wake_readers);
    mod_timer(&wake_timer, timer_ticks() + WAKE_TICKS);

    int result = cdev_add(&cdev);
    if (result < 0) return result;

    if (!device_create(&mem_class, NULL, cdev.devt, NULL, "kmsg")) return -ENOMEM;

    return vfs_chmod("/dev/kmsg", 0644);
}

subsys_initcall(kmsg_init);
