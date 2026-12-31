#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/tty.h>
#include <nucleus/uaccess.h>

// Pseudo terminals. Opening /dev/ptmx makes a pair: programs use the slave,
// /dev/pts/N, like any terminal, and whoever has the master plays the device.
//
// Both sides count as one object and are freed together. The output of one side
// goes straight into the input buffer of the other.

#define PTY_MAX      1024
#define DEVPTS_MAGIC 0x1CD1

static u64 used[PTY_MAX / 64];                  // changed with atomic operations
static struct super_block* devpts = NULL;

// Options of a devpts, sb->private_data
struct pts_options {
    u32 uid, gid;
    u32 mode;
    bool set_uid, set_gid;
};

static struct tty_driver slave_driver;

static bool is_master(struct tty_struct* tty) {
    return tty->driver != &slave_driver;
}

static int alloc_index(void) {
    for (int i = 0; i < PTY_MAX; i++) {
        u64 bit = 1ULL << (i % 64);

        if (!(__atomic_fetch_or(&used[i / 64], bit, __ATOMIC_ACQ_REL) & bit)) return i;
    }

    return -ENOSPC;
}

static void free_index(u32 index) {
    __atomic_and_fetch(&used[index / 64], ~(1ULL << (index % 64)), __ATOMIC_ACQ_REL);
}

// From the slave to the master. The lock of the slave is held.
static usize slave_write(struct tty_struct* tty, const u8* buf, usize count) {
    return tty->other_closed ? count : tty_receive(tty->link, buf, count);
}

static usize slave_write_room(struct tty_struct* tty) {
    struct tty_struct* master = tty->link;

    return TTY_BUFFER_SIZE - 1 - (__atomic_load_n(&master->head, __ATOMIC_ACQUIRE) -
                                  __atomic_load_n(&master->tail, __ATOMIC_ACQUIRE));
}

static usize master_echo(struct tty_struct* tty, const u8* buf, usize count) {
    (void)tty;
    (void)buf;

    return count;
}

static usize master_write(struct tty_struct* tty, const u8* buf, usize count) {
    return tty_receive(tty->link, buf, count);
}

static usize master_write_room(struct tty_struct* tty) {
    struct tty_struct* slave = tty->link;
    usize room = slave_write_room(tty);
    bool canonical = slave->termios.c_lflag & ICANON;

    // A long line does not block, or it could never be erased
    return !room && canonical && slave->line_head == slave->tail ? TTY_BUFFER_SIZE : room >= 8 ? room : 0;
}

static usize pty_chars_in_buffer(struct tty_struct* tty) {
    (void)tty;

    return 0; // it is input of the other side now
}

static void pty_unthrottle(struct tty_struct* tty) {
    tty_wakeup(tty->link);
}

static int pty_open(struct tty_struct* tty) {
    // The master is gone, or grantpt() and unlockpt() are missing
    if (tty->other_closed || !tty->driver_data) return -EIO;

    __atomic_store_n(&tty->link->other_closed, false, __ATOMIC_RELEASE);

    return 0;
}

static void close_other(struct tty_struct* tty) {
    __atomic_store_n(&tty->link->other_closed, true, __ATOMIC_RELEASE);
    wake_up_poll(&tty->link->read_wait, POLLIN | POLLHUP);
    wake_up_poll(&tty->link->write_wait, POLLOUT | POLLHUP);
}

static void pty_close(struct tty_struct* tty) {
    close_other(tty);

    if (!is_master(tty)) return;

    char name[16];

    slave_driver.ttys[tty->index] = NULL;
    snprintf(name, sizeof(name), "%u", tty->index);
    ramfs_remove_node(tty->driver_data, name);
    tty_hangup(tty->link);
}

static void slave_hangup(struct tty_struct* tty) {
    close_other(tty);
}

static void pty_destroy(struct tty_struct* tty) {
    struct tty_struct* slave = tty->link;

    free_index(tty->index);
    kfree(slave->read_buf);
    kfree(slave);
}

static int open_peer(struct tty_struct* slave, int flags) {
    char name[32];

    if (flags & ~(O_ACCMODE | O_NOCTTY | O_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    snprintf(name, sizeof(name), "%u", slave->index);

    struct inode* inode = ramfs_get_node(slave->link->driver_data, name);
    if (!inode) return -EIO;

    snprintf(name, sizeof(name), "/dev/pts/%u", slave->index);

    struct file* file = alloc_file_pseudo(inode, NULL, flags & (O_ACCMODE | O_NONBLOCK | O_NOCTTY), name);

    iput(inode);

    if (!file) return -ENOMEM;

    mutex_lock(&tty_mutex);
    int result = tty_open_file(slave, file, false, flags & O_NOCTTY);
    mutex_unlock(&tty_mutex);

    if (!result)
        result = fd_install(file, 0, flags & O_CLOEXEC);

    if (result < 0)
        fput(file);

    return result;
}

static int master_ioctl(struct tty_struct* tty, struct file* file, u32 cmd, void* arg) {
    (void)file;

    int value;

    switch (cmd) {
    case TIOCGPTN:
        return put_user(tty->index, (u32*)arg);
    case TIOCSPTLCK:
        if (get_user(value, (int*)arg)) return -EFAULT;

        tty->link->driver_data = value ? NULL : tty;
        return 0;
    case TIOCGPTLCK:
        return put_user((int)!tty->link->driver_data, (int*)arg);
    case TIOCPKT:
        if (get_user(value, (int*)arg)) return -EFAULT;

        if (value && !tty->packet)
            tty->link->packet_status = 0;

        tty->packet = value;
        return 0;
    case TIOCGPKT:
        return put_user((int)tty->packet, (int*)arg);
    case TIOCGPTPEER:
        return open_peer(tty->link, (int)(u64)arg);
    default:
        return -ENOTTY;
    }
}

static const struct tty_operations master_ops = {
    .close = pty_close,
    .write = master_echo,
    .write_unlocked = master_write,
    .write_room = master_write_room,
    .chars_in_buffer = pty_chars_in_buffer,
    .unthrottle = pty_unthrottle,
    .ioctl = master_ioctl,
    .destroy = pty_destroy,
};

static const struct tty_operations slave_ops = {
    .open = pty_open,
    .close = pty_close,
    .write = slave_write,
    .write_room = slave_write_room,
    .chars_in_buffer = pty_chars_in_buffer,
    .unthrottle = pty_unthrottle,
    .hangup = slave_hangup,
};

static struct tty_driver master_driver = {
    .name = "ptm",
    .driver_name = "pty_master",
    .major = PTY_MASTER_MAJOR,
    .count = PTY_MAX,
    .is_pty = true,
    .ops = &master_ops,
};

static struct tty_driver slave_driver = {
    .name = "pts",
    .driver_name = "pty_slave",
    .major = PTY_SLAVE_MAJOR,
    .count = PTY_MAX,
    .is_pty = true,
    .ops = &slave_ops,
};

static int make_pair(struct tty_struct** out) {
    int index = alloc_index();
    if (index < 0) return index;

    struct tty_struct* master = tty_alloc(&master_driver, index);
    struct tty_struct* slave = master ? tty_alloc(&slave_driver, index) : NULL;

    if (!slave) {
        if (master)
            kfree(master->read_buf);

        kfree(master);
        free_index(index);
        return -ENOMEM;
    }

    master->link = slave;
    slave->link = slave->pair = master;
    *out = master;

    return 0;
}

int ptmx_open(struct inode* inode, struct file* file) {
    // The one inside of a devpts makes terminals there
    struct super_block* sb = inode->sb->magic == DEVPTS_MAGIC ? inode->sb : devpts;
    const struct pts_options* options = sb->private_data;
    struct tty_struct* master;
    char name[16];

    mutex_lock(&tty_mutex);

    int result = make_pair(&master);

    if (!result) {
        snprintf(name, sizeof(name), "%u", master->index);
        result = ramfs_add_node(sb, name, S_IFCHR | options->mode, master->link->devt,
                                options->set_uid ? options->uid : current->cred.euid,
                                options->set_gid ? options->gid : current->cred.egid);

        master->driver_data = sb;

        if (!result) {
            result = tty_open_file(master, file, false, true);

            if (result < 0)
                ramfs_remove_node(sb, name);
            else
                slave_driver.ttys[master->index] = master->link;
        }

        tty_put(master);
    }

    mutex_unlock(&tty_mutex);

    return result;
}

static struct file_system_type devpts_type;

static struct super_block* alloc_devpts(void) {
    struct super_block* sb = ramfs_alloc_super(&devpts_type, DEVPTS_MAGIC);
    struct pts_options* options = kzalloc(sizeof(*options));

    if (sb && options) {
        options->mode = 0600;
        sb->private_data = options;

        if (!ramfs_add_node(sb, "ptmx", S_IFCHR, MKDEV(TTYAUX_MAJOR, 2), current->cred.fsuid, current->cred.fsgid)) {
            sb->count = 0;
            return sb;
        }
    }

    // Only without memory, so the little that was there can stay
    kfree(options);

    return NULL;
}

// All mounts of the system show the same terminals. Containers see only those they made, but the
// numbers are counted together.
static int devpts_mount(struct file_system_type* type, u32 flags, cstr source, void* data,
                       struct super_block** out) {
    (void)flags;
    (void)type;
    (void)source;

    struct user_namespace* ns = current->cred.user_ns;
    struct super_block* sb = ns == &init_user_ns ? devpts : alloc_devpts();
    if (!sb) return -ENOMEM;

    struct pts_options* options = sb->private_data;
    u32 none = ~0U, uid = none, gid = none, ptmx_mode = none;

    mount_option(data, "uid", 10, &uid);
    mount_option(data, "gid", 10, &gid);
    mount_option(data, "mode", 8, &options->mode);
    mount_option(data, "ptmxmode", 8, &ptmx_mode);
    options->mode &= 0777;

    if (uid != none && make_kuid(ns, uid) != INVALID_ID) {
        options->uid = make_kuid(ns, uid);
        options->set_uid = true;
    }

    if (gid != none && make_kgid(ns, gid) != INVALID_ID) {
        options->gid = make_kgid(ns, gid);
        options->set_gid = true;
    }

    if (ptmx_mode != none)
        ramfs_find_node(sb, "ptmx")->mode = S_IFCHR | (ptmx_mode & 0777);

    *out = sb;

    return 0;
}

static struct file_system_type devpts_type = { .name = "devpts", .mount = devpts_mount, .nodev = true, .userns_mount = true };

static int pty_init(void) {
    master_driver.init_termios = slave_driver.init_termios = tty_std_termios;
    master_driver.init_termios.c_iflag = master_driver.init_termios.c_oflag = 0;
    master_driver.init_termios.c_lflag = 0;
    master_driver.init_termios.c_cflag = slave_driver.init_termios.c_cflag = B38400 | CS8 | CREAD;

    devpts = alloc_devpts();
    if (!devpts) return -ENOMEM;

    devpts->count = 1;  // stays when nobody has it mounted

    int result = tty_register_driver(&slave_driver);

    return result ? result : register_filesystem(&devpts_type);
}

fs_initcall(pty_init);
