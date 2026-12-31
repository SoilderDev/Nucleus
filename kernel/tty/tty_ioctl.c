#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/tty.h>
#include <nucleus/uaccess.h>

#define TERMIO_OLD_SPEEDS 16

static const u32 speeds[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400,
    // With BOTHER: extended speeds, from 1
    57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000, 1152000, 1500000, 2000000, 2500000, 3000000,
    3500000, 4000000,
};

// The speed that the bits in c_cflag stand for
static u32 decode_speed(u32 cflag, u32 other) {
    u32 code = cflag & CBAUD;

    if (code == BOTHER) return other;
    if (code & BOTHER) return speeds[TERMIO_OLD_SPEEDS - 1 + (code & ~BOTHER)];

    return speeds[code];
}

static bool same_termios(const struct termios2* a, const struct termios2* b) {
    return !memcmp(a, b, sizeof(*a));
}

int tty_wait_until_sent(struct tty_struct* tty) {
    if (!tty->driver->ops->chars_in_buffer) return 0;

    return wait_event_interruptible(tty->write_wait, !tty->driver->ops->chars_in_buffer(tty));
}

void tty_flush_output(struct tty_struct* tty) {
    u64 flags = lock_acquire_irqsave(&tty->lock);

    if (tty->driver->ops->flush_buffer)
        tty->driver->ops->flush_buffer(tty);

    if (tty->link && tty->link->packet) {
        tty->packet_status |= TIOCPKT_FLUSHWRITE;
        wake_up_poll(&tty->link->read_wait, POLLIN | POLLPRI);
    }

    lock_release_irqrestore(&tty->lock, flags);
    tty_wakeup(tty);
}

static void set_termios(struct tty_struct* tty, struct termios2* new) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    struct termios2 old = tty->termios;

    new->c_ospeed = decode_speed(new->c_cflag, new->c_ospeed);

    // The input speed is only different if the bits above say so
    u32 input = new->c_cflag >> 16 & CBAUD;
    new->c_ispeed = input == BOTHER ? new->c_ispeed : input ? decode_speed(input, 0) : new->c_ospeed;

    tty->termios = *new;

    if (!same_termios(&old, new))
        n_tty_set_termios(tty, &old);

    // The master of a pseudo terminal may care about ^S and ^Q
    if (tty->link && tty->link->packet) {
        bool had = (old.c_iflag & IXON) && old.c_cc[VSTOP] == 19 && old.c_cc[VSTART] == 17;
        bool has = (new->c_iflag & IXON) && new->c_cc[VSTOP] == 19 && new->c_cc[VSTART] == 17;

        if (had != has) {
            tty->packet_status &= ~(TIOCPKT_DOSTOP | TIOCPKT_NOSTOP);
            tty->packet_status |= has ? TIOCPKT_DOSTOP : TIOCPKT_NOSTOP;
            wake_up_poll(&tty->link->read_wait, POLLIN | POLLPRI);
        }
    }

    // Without flow control, nobody could start it again
    if ((old.c_iflag & IXON) && !(new->c_iflag & IXON))
        tty_start(tty);

    lock_release_irqrestore(&tty->lock, flags);

    if (tty->driver->ops->set_termios)
        tty->driver->ops->set_termios(tty, &old);
}

static int get_termios_user(struct tty_struct* tty, void* arg, usize size) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    struct termios2 termios = tty->termios;

    lock_release_irqrestore(&tty->lock, flags);

    return copy_to_user(arg, &termios, size) ? -EFAULT : 0;
}

static int set_termios_user(struct tty_struct* tty, void* arg, usize size, bool drain, bool flush) {
    int result = tty_check_change(tty, SIGTTOU);
    if (result) return result;

    struct termios2 new = tty->termios;

    if (copy_from_user(&new, arg, size)) return -EFAULT;

    if (flush)
        n_tty_flush_input(tty);

    if (drain) {
        result = tty_wait_until_sent(tty);
        if (result) return result;
    }

    set_termios(tty, &new);

    return 0;
}

static int flow_control(struct tty_struct* tty, u64 action) {
    int result = tty_check_change(tty, SIGTTOU);
    if (result) return result;
    if (action > TCION) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&tty->lock);
    u8 c = 0;

    switch (action) {
    case TCOOFF:
        tty_stop(tty);
        break;
    case TCOON:
        tty_start(tty);
        break;
    default:
        c = tty->termios.c_cc[action == TCIOFF ? VSTOP : VSTART];

        if (c)
            tty->driver->ops->write(tty, &c, 1);
        break;
    }

    lock_release_irqrestore(&tty->lock, flags);

    return 0;
}

static int flush(struct tty_struct* tty, u64 what) {
    int result = tty_check_change(tty, SIGTTOU);
    if (result) return result;
    if (what > TCIOFLUSH) return -EINVAL;

    if (what != TCOFLUSH)
        n_tty_flush_input(tty);
    if (what != TCIFLUSH)
        tty_flush_output(tty);

    return 0;
}

static int send_break(struct tty_struct* tty, u64 ms) {
    if (!tty->driver->ops->send_break) return 0;

    tty->driver->ops->send_break(tty, true);
    set_current_state(TASK_INTERRUPTIBLE);
    schedule_timeout(ms);
    tty->driver->ops->send_break(tty, false);

    return signal_pending(current) ? -EINTR : 0;
}

static int modem_control(struct tty_struct* tty, u32 cmd, u32* arg) {
    const struct tty_operations* ops = tty->driver->ops;
    u32 all = TIOCM_DTR | TIOCM_RTS;
    u32 value;

    if (cmd == TIOCMGET) return ops->tiocmget ? put_user((u32)ops->tiocmget(tty), arg) : -ENOTTY;
    if (!ops->tiocmset) return -ENOTTY;
    if (get_user(value, arg)) return -EFAULT;

    return ops->tiocmset(tty, cmd == TIOCMBIC ? 0 : value & all,
                         cmd == TIOCMBIC ? value & all : cmd == TIOCMSET ? ~value & all : 0);
}

bool tty_legacy_tiocsti = false;

static int simulate_input(struct tty_struct* tty, u8* arg) {
    u8 c;

    // Otherwise a program started with su could type commands into the terminal of the
    // user who started it
    if (!tty_legacy_tiocsti && !capable(CAP_SYS_ADMIN)) return -EIO;
    if (current->signal->tty != tty && !capable(CAP_SYS_ADMIN)) return -EPERM;
    if (get_user(c, arg)) return -EFAULT;

    tty_receive(tty, &c, 1);

    return 0;
}

// Settings of the line. With a master, these are the settings of its slave.
int tty_mode_ioctl(struct tty_struct* tty, struct file* file, u32 cmd, void* arg) {
    (void)file;

    switch (cmd) {
    case TCGETS:
        return get_termios_user(tty, arg, TERMIOS_SIZE);
    case TCGETS2:
        return get_termios_user(tty, arg, sizeof(struct termios2));
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
        return set_termios_user(tty, arg, TERMIOS_SIZE, cmd != TCSETS, cmd == TCSETSF);
    case TCSETS2:
    case TCSETSW2:
    case TCSETSF2:
        return set_termios_user(tty, arg, sizeof(struct termios2), cmd != TCSETS2, cmd == TCSETSF2);
    default:
        return -ENOIOCTLCMD;
    }
}

int tty_ioctl(struct file* file, u64 cmd, void* arg) {
    struct tty_file* tf = file->private_data;
    struct tty_struct* tty = tf->tty;
    struct tty_struct* real = tty->driver->is_pty && tty->driver->major == PTY_MASTER_MAJOR ? tty->link : tty;
    struct winsize size;
    int result, value;

    if (tty_file_hung_up(file)) return cmd == TIOCSPGRP ? -ENOTTY : -EIO;

    result = tty_mode_ioctl(real, file, cmd, arg);
    if (result != -ENOIOCTLCMD) return result;

    result = tty_jobctl_ioctl(tty, real, file, cmd, arg);
    if (result != -ENOIOCTLCMD) return result;

    switch (cmd) {
    case TIOCGWINSZ:
        return copy_to_user(arg, &tty->winsize, sizeof(size)) ? -EFAULT : 0;
    case TIOCSWINSZ:
        if (copy_from_user(&size, arg, sizeof(size))) return -EFAULT;

        tty_set_winsize(tty, &size);

        if (tty->link)
            tty_set_winsize(tty->link, &size);
        return 0;
    case TCXONC:
        return flow_control(tty, (u64)arg);
    case TCFLSH:
        return flush(tty, (u64)arg);
    case TCSBRK:
    case TCSBRKP:
        result = tty_check_change(tty, SIGTTOU);

        if (!result)
            result = tty_wait_until_sent(tty);
        if (result || (cmd == TCSBRK && arg)) return result;

        return send_break(tty, cmd == TCSBRKP && arg ? (u64)arg * 100 : 250);
    case TIOCEXCL:
    case TIOCNXCL:
        tty->exclusive = cmd == TIOCEXCL;
        return 0;
    case TIOCGEXCL:
        return put_user((int)tty->exclusive, (int*)arg);
    case TIOCINQ:
        return put_user((int)n_tty_chars(tty), (int*)arg);
    case TIOCOUTQ:
        value = tty->driver->ops->chars_in_buffer ? tty->driver->ops->chars_in_buffer(tty) : 0;
        return put_user(value, (int*)arg);
    case TIOCSTI:
        return simulate_input(tty, arg);
    case TIOCGETD:
        return put_user(0, (int*)arg);
    case TIOCSETD:
        if (get_user(value, (int*)arg)) return -EFAULT;

        return value ? -EINVAL : 0;
    case TIOCGDEV:
        return put_user(encode_dev(real->devt), (u32*)arg);
    case TIOCVHANGUP:
        if (!capable(CAP_SYS_ADMIN)) return -EPERM;

        tty_hangup(tty);
        return 0;
    case TIOCMGET:
    case TIOCMSET:
    case TIOCMBIS:
    case TIOCMBIC:
        return modem_control(tty, cmd, arg);
    }

    return tty->driver->ops->ioctl ? tty->driver->ops->ioctl(tty, file, cmd, arg) : -ENOTTY;
}
