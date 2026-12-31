#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/console.h>
#include <nucleus/tty/tty.h>

// The common part of all terminals: devices, open files and hangups

#define DEV_TTY     MKDEV(TTYAUX_MAJOR, 0)
#define DEV_CONSOLE MKDEV(TTYAUX_MAJOR, 1)
#define DEV_PTMX    MKDEV(TTYAUX_MAJOR, 2)
#define DEV_TTY0    MKDEV(TTY_MAJOR, 0)

#define CTRL(c) ((c) & 0x1F)

mutex_t tty_mutex = MUTEX_INIT;
static LIST_HEAD(drivers);
static struct device_class tty_class = { .name = "tty", .mode = 0620 };

const struct termios2 tty_std_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD | HUPCL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = {
        [VINTR] = CTRL('C'), [VQUIT] = CTRL('\\'), [VERASE] = 127, [VKILL] = CTRL('U'), [VEOF] = CTRL('D'),
        [VMIN] = 1, [VSTART] = CTRL('Q'), [VSTOP] = CTRL('S'), [VSUSP] = CTRL('Z'), [VREPRINT] = CTRL('R'),
        [VDISCARD] = CTRL('O'), [VWERASE] = CTRL('W'), [VLNEXT] = CTRL('V'),
    },
    .c_ispeed = 38400,
    .c_ospeed = 38400,
};

struct tty_struct* tty_alloc(struct tty_driver* driver, u32 index) {
    struct tty_struct* tty = kzalloc(sizeof(*tty));
    u8* buf = kmalloc(TTY_BUFFER_SIZE);

    if (!tty || !buf) {
        kfree(tty);
        kfree(buf);
        return NULL;
    }

    tty->driver = driver;
    tty->index = index;
    tty->refs = 1;
    tty->read_buf = buf;
    tty->termios = driver->init_termios;
    tty->devt = MKDEV(driver->major, driver->first_minor + index);
    lock_init(&tty->lock);
    init_waitqueue_head(&tty->read_wait);
    init_waitqueue_head(&tty->write_wait);
    snprintf(tty->name, sizeof(tty->name), "%s%u", driver->name, driver->name_base + index);

    return tty;
}

struct tty_struct* tty_get(struct tty_struct* tty) {
    struct tty_struct* counted = tty->pair ? tty->pair : tty;

    __atomic_add_fetch(&counted->refs, 1, __ATOMIC_RELAXED);

    return tty;
}

void tty_put(struct tty_struct* tty) {
    if (!tty) return;

    if (tty->pair)
        tty = tty->pair;

    if (__atomic_sub_fetch(&tty->refs, 1, __ATOMIC_ACQ_REL)) return;

    if (tty->driver->ops->destroy)
        tty->driver->ops->destroy(tty);

    kfree(tty->read_buf);
    kfree(tty);
}

dev_t tty_devnum(struct tty_struct* tty) {
    return tty ? tty->devt : 0;
}

usize tty_receive(struct tty_struct* tty, const u8* buf, usize count) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    usize done = n_tty_receive(tty, buf, count);

    lock_release_irqrestore(&tty->lock, flags);

    return done;
}

void tty_reply(struct tty_struct* tty, const char* text, usize count) {
    if (count > TTY_REPLY_MAX - tty->reply_length) return;

    memcpy(tty->reply + tty->reply_length, text, count);
    tty->reply_length += count;
}

void tty_wakeup(struct tty_struct* tty) {
    wake_up_poll(&tty->write_wait, POLLOUT | POLLWRNORM);
}

struct tty_file* tty_from_file(struct file* file) {
    return file->f_op == &tty_fops ? file->private_data : NULL;
}

bool tty_file_hung_up(struct file* file) {
    struct tty_file* tf = file->private_data;

    return !tf->console && tf->hangups != __atomic_load_n(&tf->tty->hangups, __ATOMIC_ACQUIRE);
}

void tty_hangup(struct tty_struct* tty) {
    // First, so that whoever gets the signal finds a dead terminal
    __atomic_add_fetch(&tty->hangups, 1, __ATOMIC_ACQ_REL);

    if (tty->driver->ops->hangup)
        tty->driver->ops->hangup(tty);

    tty_signal_session(tty);

    n_tty_flush_input(tty);
    wake_up_poll(&tty->read_wait, POLLIN | POLLHUP | POLLERR);
    wake_up_poll(&tty->write_wait, POLLOUT | POLLHUP | POLLERR);
}

void tty_set_winsize(struct tty_struct* tty, const struct winsize* size) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    bool changed = memcmp(&tty->winsize, size, sizeof(*size));

    tty->winsize = *size;
    lock_release_irqrestore(&tty->lock, flags);

    if (changed)
        signal_pgrp(__atomic_load_n(&tty->pgrp, __ATOMIC_ACQUIRE), SIGWINCH);
}

// Files

int tty_open_file(struct tty_struct* tty, struct file* file, bool console, bool noctty) {
    struct tty_file* tf = kmalloc(sizeof(*tf));
    if (!tf) return -ENOMEM;

    int result = tty->exclusive && !capable(CAP_SYS_ADMIN) ? -EBUSY : 0;

    if (!result && tty->driver->ops->open)
        result = tty->driver->ops->open(tty);

    if (result < 0) {
        kfree(tf);
        return result;
    }

    tty->open_count++;
    *tf = (struct tty_file) { tty_get(tty), tty->hangups, console };
    file->private_data = tf;
    file->f_op = &tty_fops;

    if (!noctty)
        tty_open_proc_set_tty(file, tty);

    return 0;
}

// Finds a terminal by its device number, or makes it. Returns a reference.
static int find_tty(dev_t devt, struct tty_struct** out) {
    struct tty_driver* driver;

    list_for_each_entry(driver, &drivers, node) {
        u32 index = MINOR(devt) - driver->first_minor;

        if (driver->major != MAJOR(devt) || MINOR(devt) < driver->first_minor || index >= driver->count) continue;

        // The master makes these
        if (!driver->ttys[index] && driver->is_pty) return -EIO;

        if (!driver->ttys[index])
            driver->ttys[index] = tty_alloc(driver, index);
        if (!driver->ttys[index]) return -ENOMEM;

        *out = tty_get(driver->ttys[index]);
        return 0;
    }

    return -ENODEV;
}

static int tty_open(struct inode* inode, struct file* file) {
    struct tty_struct* tty = NULL;
    dev_t devt = inode->rdev;
    bool noctty = (file->flags & O_NOCTTY) || devt == DEV_TTY || devt == DEV_CONSOLE || devt == DEV_TTY0;
    int result = 0;

    if (devt == DEV_PTMX) {
#ifdef CONFIG_UNIX98_PTYS
        return ptmx_open(inode, file);
#else
        return -ENODEV;
#endif
    }

    if (devt == DEV_TTY) {
        tty = get_current_tty();
        if (!tty) return -ENXIO;
    }

    mutex_lock(&tty_mutex);

    if (devt == DEV_CONSOLE || devt == DEV_TTY0) {
#ifdef CONFIG_VT
        tty = devt == DEV_TTY0 ? vt_foreground_tty() : console_tty();
#else
        tty = devt == DEV_TTY0 ? NULL : console_tty();
#endif

        if (tty)
            tty_get(tty);
        else
            result = -ENODEV;
    } else if (!tty) {
        result = find_tty(devt, &tty);
    }

    if (!result)
        result = tty_open_file(tty, file, devt == DEV_CONSOLE, noctty);

    mutex_unlock(&tty_mutex);
    tty_put(tty);

    return result;
}

static void tty_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct tty_file* tf = file->private_data;
    struct tty_struct* tty = tf->tty;

    mutex_lock(&tty_mutex);

    if (!--tty->open_count) {
        // Nobody is left who could have it as controlling terminal
        u64 flags = lock_acquire_irqsave(&tasklist_lock);

        session_clear_tty(tty->session);
        tty->session = tty->pgrp = 0;
        lock_release_irqrestore(&tasklist_lock, flags);

        if (tty->driver->ops->close)
            tty->driver->ops->close(tty);

        n_tty_flush_input(tty);
        flags = lock_acquire_irqsave(&tty->lock);
        tty->exclusive = false;

        if (tty->driver->reset_termios)
            tty->termios = tty->driver->init_termios;

        tty_start(tty);
        lock_release_irqrestore(&tty->lock, flags);
    }

    mutex_unlock(&tty_mutex);
    tty_put(tty);
    kfree(tf);
}

static ssize_t tty_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct tty_file* tf = file->private_data;

    return tty_file_hung_up(file) ? 0 : n_tty_read(tf->tty, file, buf, count);
}

static ssize_t tty_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)pos;

    struct tty_file* tf = file->private_data;

    return tty_file_hung_up(file) ? -EIO : n_tty_write(tf->tty, file, buf, count);
}

static short tty_poll(struct file* file, poll_table_t* table) {
    struct tty_file* tf = file->private_data;
    struct tty_struct* tty = tf->tty;
    short mask = 0;

    poll_wait(file, &tty->read_wait, table);
    poll_wait(file, &tty->write_wait, table);

    if (tty_file_hung_up(file)) return POLLIN | POLLOUT | POLLERR | POLLHUP | POLLRDNORM | POLLWRNORM;

    if (n_tty_input_available(tty, true))
        mask |= POLLIN | POLLRDNORM;

    if (tty->packet && tty->link->packet_status)
        mask |= POLLPRI | POLLIN | POLLRDNORM;

    if (tty->other_closed)
        mask |= POLLHUP;

    if (!tty->stopped && tty->driver->ops->write_room(tty) >= 8)
        mask |= POLLOUT | POLLWRNORM;

    return mask;
}

static off_t tty_llseek(struct file* file, off_t offset, int whence) {
    (void)file;
    (void)offset;
    (void)whence;

    return -ESPIPE;
}

const struct file_operations tty_fops = {
    .open = tty_open,
    .release = tty_release,
    .read = tty_read,
    .write = tty_write,
    .poll = tty_poll,
    .ioctl = tty_ioctl,
    .llseek = tty_llseek,
};

// Drivers

int tty_register_driver(struct tty_driver* driver) {
    driver->ttys = kzalloc(driver->count * sizeof(*driver->ttys));
    if (!driver->ttys) return -ENOMEM;

    driver->cdev.name = driver->name;
    driver->cdev.devt = MKDEV(driver->major, driver->first_minor);
    driver->cdev.count = driver->count;
    driver->cdev.fops = &tty_fops;

    int result = cdev_add(&driver->cdev);

    if (result < 0) {
        kfree(driver->ttys);
        return result;
    }

    mutex_lock(&tty_mutex);
    list_add_tail(&driver->node, &drivers);
    mutex_unlock(&tty_mutex);

    return 0;
}

int tty_register_device(struct tty_driver* driver, u32 index) {
    return device_create(&tty_class, NULL, MKDEV(driver->major, driver->first_minor + index), NULL, "%s%u",
                         driver->name, driver->name_base + index) ? 0 : -ENOMEM;
}

void tty_drivers_show(struct seq_file* m) {
    struct tty_driver* driver;

    seq_puts(m, "/dev/tty             /dev/tty        5       0 system:/dev/tty\n");
    seq_puts(m, "/dev/console         /dev/console    5       1 system:console\n");
#ifdef CONFIG_UNIX98_PTYS
    seq_puts(m, "/dev/ptmx            /dev/ptmx       5       2 system\n");
#endif
#ifdef CONFIG_VT
    seq_puts(m, "/dev/vc/0            /dev/vc/0       4       0 system:vtmaster\n");
#endif

    mutex_lock(&tty_mutex);

    list_for_each_entry(driver, &drivers, node) {
        char range[24];

        if (driver->count > 1)
            snprintf(range, sizeof(range), "%u-%u", driver->first_minor, driver->first_minor + driver->count - 1);
        else
            snprintf(range, sizeof(range), "%u", driver->first_minor);

        seq_printf(m, "%-20s /dev/%-8s %3u %7s %s\n", driver->driver_name, driver->name, driver->major, range,
                   driver->is_pty ? driver->major == PTY_SLAVE_MAJOR ? "pty:slave" : "pty:master" :
                   driver->major == TTY_MAJOR && !driver->reset_termios ? "serial" : "console");
    }

    mutex_unlock(&tty_mutex);
}

SYSCALL_DEFINE0(vhangup) {
    if (!capable(CAP_SYS_TTY_CONFIG)) return -EPERM;

    struct tty_struct* tty = get_current_tty();

    if (tty) {
        tty_hangup(tty);
        tty_put(tty);
    }

    return 0;
}

static struct cdev special_cdevs[4];

static ssize_t show_consoles(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)dev;
    (void)attr;

    return consoles_list(buf);
}

static const struct device_attribute consoles_attr = __ATTR(active, 0444, show_consoles, NULL);

#ifdef CONFIG_VT
static struct device* foreground_dev;       // /dev/tty0

static ssize_t show_foreground(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct tty_struct* tty = vt_foreground_tty();

    (void)dev;
    (void)attr;

    return tty ? sysfs_emit(buf, "%s%u\n", tty->driver->name, tty->driver->name_base + tty->index) : 0;
}

static const struct device_attribute foreground_attr = __ATTR(active, 0444, show_foreground, NULL);

void tty_foreground_changed(void) {
    if (foreground_dev)
        sysfs_notify(&foreground_dev->kobj, NULL, "active");
}
#endif

static int tty_init(void) {
    static const struct {
        cstr path;
        cstr name;                  // in /proc/devices
        dev_t devt;
        mode_t mode;
    } special[] = {
        { "/dev/tty", "/dev/tty", DEV_TTY, 0666 },
        { "/dev/console", "/dev/console", DEV_CONSOLE, 0600 },
#ifdef CONFIG_UNIX98_PTYS
        { "/dev/ptmx", "/dev/ptmx", DEV_PTMX, 0666 },
#endif
#ifdef CONFIG_VT
        { "/dev/tty0", "/dev/vc/0", DEV_TTY0, 0620 },
#endif
    };

    for (usize i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
        special_cdevs[i] = (struct cdev) { .name = special[i].name, .devt = special[i].devt, .count = 1, .fops = &tty_fops };

        int result = cdev_add(&special_cdevs[i]);
        if (result < 0) return result;

        struct device* dev = device_create(&tty_class, NULL, special[i].devt, NULL, "%s",
                                           special[i].path + strlen("/dev/"));

        if (dev && special[i].devt == DEV_CONSOLE)
            device_create_file(dev, &consoles_attr);

#ifdef CONFIG_VT
        if (dev && special[i].devt == DEV_TTY0) {
            device_create_file(dev, &foreground_attr);
            foreground_dev = dev;
        }
#endif

        vfs_chmod(special[i].path, special[i].mode);
    }

    return 0;
}

subsys_initcall(tty_init);
