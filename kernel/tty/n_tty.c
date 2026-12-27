#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/tty.h>

// The line discipline: what happens to bytes between a terminal and a program.
// Input is edited, echoed and turned into signals; output is translated.

#define TAB_SIZE     8
#define MAX_EXPANSION TAB_SIZE      // of one byte of output
#define DISABLED     0              // value of a control character that is off
#define OUTPUT_CHUNK 256

#define I(flag) (tty->termios.c_iflag & (flag))
#define O(flag) (tty->termios.c_oflag & (flag))
#define L(flag) (tty->termios.c_lflag & (flag))

static u8 byte_at(struct tty_struct* tty, u32 pos) {
    return tty->read_buf[pos % TTY_BUFFER_SIZE];
}

static bool line_end_at(struct tty_struct* tty, u32 pos) {
    pos %= TTY_BUFFER_SIZE;
    return tty->line_ends[pos / 64] >> (pos % 64) & 1;
}

static void mark_line_end(struct tty_struct* tty, u32 pos, bool end) {
    u64 bit = 1ULL << (pos % 64);
    u64* word = &tty->line_ends[pos % TTY_BUFFER_SIZE / 64];

    *word = end ? *word | bit : *word & ~bit;
}

static bool is_control(u8 c) {
    return c < 32 || c == 127;
}

static bool is_word(u8 c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c >= 0xC0;
}

// Later bytes of a UTF-8 character
static bool is_continuation(struct tty_struct* tty, u8 c) {
    return I(IUTF8) && (c & 0xC0) == 0x80;
}

static bool is_char(struct tty_struct* tty, int index, u8 c) {
    return c != DISABLED && tty->termios.c_cc[index] == c;
}

// Output

// Translates one byte. Returns the length of the result, at most MAX_EXPANSION.
static usize process_output(struct tty_struct* tty, u8 c, u8* out) {
    switch (c) {
    case '\n':
        if (O(ONLRET))
            tty->column = 0;

        if (O(ONLCR)) {
            tty->column = tty->line_column = 0;
            out[0] = '\r';
            out[1] = '\n';
            return 2;
        }

        tty->line_column = tty->column;
        break;
    case '\r':
        if (O(ONOCR) && !tty->column) return 0;

        if (O(OCRNL)) {
            c = '\n';

            if (O(ONLRET))
                tty->column = tty->line_column = 0;
            break;
        }

        tty->column = tty->line_column = 0;
        break;
    case '\t': {
        usize spaces = TAB_SIZE - tty->column % TAB_SIZE;

        tty->column += spaces;

        if (O(TABDLY) == XTABS) {
            memset(out, ' ', spaces);
            return spaces;
        }
        break;
    }
    case '\b':
        if (tty->column)
            tty->column--;
        break;
    default:
        if (!is_control(c)) {
            if (O(OLCUC) && c >= 'a' && c <= 'z')
                c -= 'a' - 'A';

            if (!is_continuation(tty, c))
                tty->column++;
        }
        break;
    }

    out[0] = c;

    return 1;
}

// Echo is lost if the terminal does not take it, as nobody can wait here
static void echo_raw(struct tty_struct* tty, u8 c) {
    u8 out[MAX_EXPANSION];
    usize count = 1;

    out[0] = c;

    if (O(OPOST))
        count = process_output(tty, c, out);

    if (count)
        tty->driver->ops->write(tty, out, count);
}

static void echo_char(struct tty_struct* tty, u8 c) {
    if (L(ECHOCTL) && is_control(c) && c != '\t') {
        echo_raw(tty, '^');
        echo_raw(tty, c ^ 0x40);
    } else {
        echo_raw(tty, c);
    }
}

static void finish_erasing(struct tty_struct* tty) {
    if (!tty->erasing) return;

    tty->erasing = false;
    echo_raw(tty, '/');
}

void tty_stop(struct tty_struct* tty) {
    if (tty->stopped) return;

    tty->stopped = true;

    if (tty->link && tty->link->packet) {
        tty->packet_status = (tty->packet_status & ~TIOCPKT_START) | TIOCPKT_STOP;
        wake_up_poll(&tty->link->read_wait, POLLIN | POLLPRI);
    }
}

void tty_start(struct tty_struct* tty) {
    if (!tty->stopped) return;

    tty->stopped = false;

    if (tty->link && tty->link->packet) {
        tty->packet_status = (tty->packet_status & ~TIOCPKT_STOP) | TIOCPKT_START;
        wake_up_poll(&tty->link->read_wait, POLLIN | POLLPRI);
    }

    if (tty->driver->ops->start)
        tty->driver->ops->start(tty);

    wake_up_poll(&tty->write_wait, POLLOUT | POLLWRNORM);
}

// Input

static void put_byte(struct tty_struct* tty, u8 c) {
    mark_line_end(tty, tty->head, false);
    tty->read_buf[tty->head++ % TTY_BUFFER_SIZE] = c;
}

static usize input_room(struct tty_struct* tty) {
    return TTY_BUFFER_SIZE - 1 - (tty->head - tty->tail);
}

static void wake_reader(struct tty_struct* tty) {
    wake_up_poll(&tty->read_wait, POLLIN | POLLRDNORM);
}

// The caller holds the lock
static void flush_input(struct tty_struct* tty) {
    tty->head = tty->line_head = tty->tail = 0;
    tty->erasing = tty->literal_next = false;
    memset(tty->line_ends, 0, sizeof(tty->line_ends));

    if (tty->link && tty->link->packet) {
        tty->packet_status |= TIOCPKT_FLUSHREAD;
        wake_up_poll(&tty->link->read_wait, POLLIN | POLLPRI);
    }
}

void n_tty_flush_input(struct tty_struct* tty) {
    u64 flags = lock_acquire_irqsave(&tty->lock);

    flush_input(tty);
    lock_release_irqrestore(&tty->lock, flags);

    if (tty->driver->ops->unthrottle)
        tty->driver->ops->unthrottle(tty);
}

static void input_signal(struct tty_struct* tty, int sig, u8 c) {
    signal_pgrp(__atomic_load_n(&tty->pgrp, __ATOMIC_ACQUIRE), sig);

    if (!L(NOFLSH)) {
        flush_input(tty);

        if (tty->driver->ops->flush_buffer)
            tty->driver->ops->flush_buffer(tty);
    }

    if (I(IXON))
        tty_start(tty);

    if (L(ECHO))
        echo_char(tty, c);
}

// Column behind the current input line up to a position, to find out how wide a
// tab was
static u32 column_at(struct tty_struct* tty, u32 end) {
    u32 column = tty->line_column;

    for (u32 pos = tty->line_head; pos != end; pos++) {
        u8 c = byte_at(tty, pos);

        if (c == '\t')
            column += TAB_SIZE - column % TAB_SIZE;
        else if (is_control(c))
            column += L(ECHOCTL) ? 2 : 0;
        else if (!is_continuation(tty, c))
            column++;
    }

    return column;
}

static void echo_erase(struct tty_struct* tty) {
    u8 c = byte_at(tty, tty->head);
    u32 width = 1;

    if (c == '\t') {
        u32 column = column_at(tty, tty->head);

        for (u32 end = column + TAB_SIZE - column % TAB_SIZE; end > column; end--)
            echo_raw(tty, '\b');
        return;
    }

    if (is_control(c))
        width = L(ECHOCTL) ? 2 : 0;

    while (width--) {
        echo_raw(tty, '\b');
        echo_raw(tty, ' ');
        echo_raw(tty, '\b');
    }
}

// Handles the characters that erase one character, a word or the whole line
static void erase_input(struct tty_struct* tty, u8 key) {
    enum { CHARACTER, WORD, LINE } what = is_char(tty, VERASE, key) ? CHARACTER : is_char(tty, VKILL, key) ? LINE : WORD;
    bool in_word = false;

    if (tty->head == tty->line_head) return;

    if (what == LINE && (!L(ECHO) || !L(ECHOK) || !L(ECHOKE) || !L(ECHOE))) {
        tty->head = tty->line_head;

        if (L(ECHO)) {
            finish_erasing(tty);
            echo_char(tty, tty->termios.c_cc[VKILL]);

            if (L(ECHOK))
                echo_raw(tty, '\n');
        }
        return;
    }

    while (tty->head != tty->line_head) {
        u32 old_head = tty->head;
        u32 start = old_head;

        // All bytes of a character
        do {
            start--;
        } while (is_continuation(tty, byte_at(tty, start)) && start != tty->line_head);

        u8 c = byte_at(tty, start);

        if (is_continuation(tty, c)) break;

        if (what == WORD) {
            if (is_word(c))
                in_word = true;
            else if (in_word)
                break;
        }

        tty->head = start;

        if (L(ECHO)) {
            if (L(ECHOPRT)) {
                if (!tty->erasing) {
                    echo_raw(tty, '\\');
                    tty->erasing = true;
                }

                echo_char(tty, c);

                for (u32 pos = start + 1; pos != old_head; pos++)
                    echo_raw(tty, byte_at(tty, pos));
            } else if (what == CHARACTER && !L(ECHOE)) {
                echo_char(tty, key);
            } else {
                echo_erase(tty);
            }
        }

        if (what == CHARACTER) break;
    }

    if (tty->head == tty->line_head && L(ECHO))
        finish_erasing(tty);
}

static void end_line(struct tty_struct* tty, u8 c) {
    put_byte(tty, c);
    mark_line_end(tty, tty->head - 1, true);
    tty->line_head = tty->head;
    wake_reader(tty);
}

// Returns whether the byte was handled as part of line editing
static bool edit_line(struct tty_struct* tty, u8 c) {
    if (is_char(tty, VERASE, c) || is_char(tty, VKILL, c) || (is_char(tty, VWERASE, c) && L(IEXTEN))) {
        erase_input(tty, c);
        return true;
    }

    if (is_char(tty, VLNEXT, c) && L(IEXTEN)) {
        tty->literal_next = true;

        if (L(ECHO)) {
            finish_erasing(tty);

            if (L(ECHOCTL)) {
                echo_raw(tty, '^');
                echo_raw(tty, '\b');
            }
        }
        return true;
    }

    if (is_char(tty, VREPRINT, c) && L(ECHO) && L(IEXTEN)) {
        finish_erasing(tty);
        echo_char(tty, c);
        echo_raw(tty, '\n');

        for (u32 pos = tty->line_head; pos != tty->head; pos++)
            echo_char(tty, byte_at(tty, pos));
        return true;
    }

    if (c == '\n') {
        if (L(ECHO) || L(ECHONL))
            echo_raw(tty, '\n');

        end_line(tty, c);
        return true;
    }

    if (is_char(tty, VEOF, c)) {
        end_line(tty, DISABLED);
        return true;
    }

    if (is_char(tty, VEOL, c) || (is_char(tty, VEOL2, c) && L(IEXTEN))) {
        if (L(ECHO)) {
            if (tty->head == tty->line_head)
                tty->line_column = tty->column;

            echo_char(tty, c);
        }

        end_line(tty, c);
        return true;
    }

    return false;
}

static void add_input(struct tty_struct* tty, u8 c) {
    if (L(ECHO)) {
        finish_erasing(tty);

        if (c == '\n') {
            echo_raw(tty, '\n');
        } else {
            if (tty->head == tty->line_head)
                tty->line_column = tty->column;

            echo_char(tty, c);
        }
    }

    // Marks 0xFF as a normal byte
    if (c == 0xFF && I(PARMRK) && input_room(tty) > 1)
        put_byte(tty, c);

    put_byte(tty, c);
}

static void receive_byte(struct tty_struct* tty, u8 c) {
    if (I(ISTRIP))
        c &= 0x7F;

    if (I(IUCLC) && L(IEXTEN) && c >= 'A' && c <= 'Z')
        c += 'a' - 'A';

    if (tty->literal_next) {
        tty->literal_next = false;
        add_input(tty, c);
        return;
    }

    if (L(EXTPROC)) {
        put_byte(tty, c);
        return;
    }

    if (I(IXON)) {
        if (is_char(tty, VSTART, c)) {
            tty_start(tty);
            return;
        }

        if (is_char(tty, VSTOP, c)) {
            tty_stop(tty);
            return;
        }

        if (tty->stopped && I(IXANY))
            tty_start(tty);
    }

    if (L(ISIG)) {
        int sig = is_char(tty, VINTR, c) ? SIGINT : is_char(tty, VQUIT, c) ? SIGQUIT :
                  is_char(tty, VSUSP, c) ? SIGTSTP : 0;

        if (sig) {
            input_signal(tty, sig, c);
            return;
        }
    }

    if (c == '\r') {
        if (I(IGNCR)) return;

        if (I(ICRNL))
            c = '\n';
    } else if (c == '\n' && I(INLCR)) {
        c = '\r';
    }

    if (!L(ICANON) || !edit_line(tty, c))
        add_input(tty, c);
}

usize n_tty_receive(struct tty_struct* tty, const u8* buf, usize count) {
    usize done = 0;

    while (done < count) {
        if (!input_room(tty)) {
            // A line that is too long loses its end, so that a newline or an
            // erase character still gets through
            if (!L(ICANON) || tty->line_head != tty->tail) break;

            tty->head--;
        }

        receive_byte(tty, buf[done++]);
    }

    if (!L(ICANON) && tty->head != tty->tail)
        wake_reader(tty);

    return done;
}

bool n_tty_input_available(struct tty_struct* tty, bool poll) {
    if (L(ICANON) && !L(EXTPROC)) return tty->line_head != tty->tail;

    u32 minimum = tty->termios.c_cc[VMIN];

    return tty->head - tty->tail >= (poll && !tty->termios.c_cc[VTIME] && minimum ? minimum : 1);
}

usize n_tty_chars(struct tty_struct* tty) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    usize count = 0;

    if (!L(ICANON)) {
        count = tty->head - tty->tail;
    } else {
        for (u32 pos = tty->tail; pos != tty->line_head; pos++)
            count += !(line_end_at(tty, pos) && byte_at(tty, pos) == DISABLED);
    }

    lock_release_irqrestore(&tty->lock, flags);

    return count;
}

void n_tty_set_termios(struct tty_struct* tty, const struct termios2* old) {
    if (!((tty->termios.c_lflag ^ old->c_lflag) & (ICANON | EXTPROC))) return;

    // What has been typed so far counts as a line, or stops being one
    memset(tty->line_ends, 0, sizeof(tty->line_ends));

    if (L(ICANON) && tty->head != tty->tail) {
        mark_line_end(tty, tty->head - 1, true);
        tty->line_head = tty->head;
    } else {
        tty->line_head = tty->tail;
    }

    if (tty->head != tty->tail)
        wake_reader(tty);
}

// Takes input out of the buffer. Returns the number of bytes; *end is set at the
// end of a line.
static usize take_input(struct tty_struct* tty, u8* buf, usize count, bool* end) {
    u64 flags = lock_acquire_irqsave(&tty->lock);
    bool canonical = L(ICANON) && !L(EXTPROC);
    u32 limit = canonical ? tty->line_head : tty->head;
    usize done = 0;

    while (done < count && tty->tail != limit && !*end) {
        u32 pos = tty->tail;
        u8 c = byte_at(tty, pos);

        *end = canonical && line_end_at(tty, pos);
        tty->tail++;

        if (!*end || c != DISABLED)
            buf[done++] = c;
    }

    // An end-of-file character right behind a full buffer belongs to it, or the
    // next read() would report the end of the file
    if (canonical && !*end && done && done == count && tty->tail != limit && line_end_at(tty, tty->tail) &&
        byte_at(tty, tty->tail) == DISABLED) {
        tty->tail++;
        *end = true;
    }

    if ((i32)(tty->line_head - tty->tail) < 0)
        tty->line_head = tty->tail;

    lock_release_irqrestore(&tty->lock, flags);

    if (tty->driver->ops->unthrottle)
        tty->driver->ops->unthrottle(tty);

    return done;
}

static int take_packet_status(struct tty_struct* tty) {
    struct tty_struct* slave = tty->link;
    u64 flags = lock_acquire_irqsave(&slave->lock);
    u8 status = slave->packet_status;

    slave->packet_status = 0;
    lock_release_irqrestore(&slave->lock, flags);

    return status;
}

static bool read_ready(struct tty_struct* tty, struct file* file) {
    return n_tty_input_available(tty, false) || tty_file_hung_up(file) || tty->other_closed ||
           (tty->packet && tty->link->packet_status);
}

static ssize_t read_locked(struct tty_struct* tty, struct file* file, u8* buf, usize count) {
    u64 ticks_per_unit = TIMER_HZ / 10;
    usize done = 0;
    usize minimum = 1;
    u64 between = 0;                // ticks to wait after each byte, 0: no limit
    u64 deadline = 0;
    bool poll_only = false;
    ssize_t result = 0;

    if (!L(ICANON)) {
        u64 time = tty->termios.c_cc[VTIME] * ticks_per_unit;

        minimum = tty->termios.c_cc[VMIN];

        if (minimum) {
            between = time;
        } else {
            minimum = 1;
            poll_only = !time;
            deadline = time ? timer_ticks() + time : 0;
        }
    }

    if (tty->packet) {
        if (tty->link->packet_status && count) {
            buf[0] = take_packet_status(tty);
            return 1;
        }
    }

    usize header = tty->packet ? 1 : 0;

    while (done < count - header) {
        bool end = false;

        if (tty_file_hung_up(file)) break;

        if (!n_tty_input_available(tty, false)) {
            if (tty->other_closed) {
                result = -EIO;
                break;
            }

            if (tty->packet && tty->link->packet_status && !done) {
                buf[0] = take_packet_status(tty);
                return 1;
            }

            if (poll_only) break;

            if (file->flags & O_NONBLOCK) {
                result = -EAGAIN;
                break;
            }

            result = wait_event_interruptible_deadline(tty->read_wait, read_ready(tty, file), deadline);

            if (result == -ETIME) {
                result = 0;
                break;
            }

            if (result) break;

            continue;
        }

        bool canonical = L(ICANON) && !L(EXTPROC);
        usize taken = take_input(tty, buf + header + done, count - header - done, &end);

        done += taken;

        if (canonical ? end || done : done >= minimum) break;

        if (between)
            deadline = timer_ticks() + between;
    }

    if (!done) return result;

    if (header)
        buf[0] = TIOCPKT_DATA;

    return done + header;
}

// Reading and writing can take for ever, so waiting for the other thread that
// does it must be interruptible
static int begin(bool* busy, wait_queue_head_t* wq, struct file* file) {
    while (__atomic_test_and_set(busy, __ATOMIC_ACQUIRE)) {
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(*wq, !__atomic_load_n(busy, __ATOMIC_ACQUIRE));
        if (error) return error;
    }

    return 0;
}

static void finish(bool* busy, wait_queue_head_t* wq) {
    __atomic_clear(busy, __ATOMIC_SEQ_CST);
    wake_up_all(wq);
}

ssize_t n_tty_read(struct tty_struct* tty, struct file* file, u8* buf, usize count) {
    int error = tty_check_change(tty, SIGTTIN);

    if (error) return error;
    if (!count) return 0;

    error = begin(&tty->reading, &tty->read_wait, file);
    if (error) return error;

    ssize_t result = read_locked(tty, file, buf, count);
    finish(&tty->reading, &tty->read_wait);

    return result;
}

// Hands as much as possible to the driver. Returns how much of `buf` was used.
static usize write_some(struct tty_struct* tty, const u8* buf, usize count) {
    const struct tty_operations* ops = tty->driver->ops;
    u8 out[OUTPUT_CHUNK];
    usize used = 0;

    if (ops->write_unlocked) return tty->stopped ? 0 : ops->write_unlocked(tty, buf, count);

    u64 flags = lock_acquire_irqsave(&tty->lock);
    usize room = tty->stopped ? 0 : ops->write_room(tty);

    if (!O(OPOST)) {
        used = room ? ops->write(tty, buf, count < OUTPUT_CHUNK ? count : OUTPUT_CHUNK) : 0;
    } else {
        usize length = 0;

        if (room > sizeof(out))
            room = sizeof(out);

        while (used < count && length + MAX_EXPANSION <= room)
            length += process_output(tty, buf[used++], out + length);

        if (length)
            ops->write(tty, out, length);
    }

    lock_release_irqrestore(&tty->lock, flags);

    return used;
}

static bool can_write(struct tty_struct* tty, struct file* file) {
    return tty_file_hung_up(file) || tty->other_closed ||
           (!tty->stopped && tty->driver->ops->write_room(tty) >= MAX_EXPANSION);
}

// What the terminal has to say about the output, such as its cursor position
static void send_replies(struct tty_struct* tty) {
    u8 reply[TTY_REPLY_MAX];
    u64 flags = lock_acquire_irqsave(&tty->lock);
    u32 length = tty->reply_length;

    memcpy(reply, tty->reply, length);
    tty->reply_length = 0;

    if (length)
        n_tty_receive(tty, reply, length);

    lock_release_irqrestore(&tty->lock, flags);
}

ssize_t n_tty_write(struct tty_struct* tty, struct file* file, const u8* buf, usize count) {
    usize done = 0;
    int error = L(TOSTOP) ? tty_check_change(tty, SIGTTOU) : 0;

    if (error) return error;

    error = begin(&tty->writing, &tty->write_wait, file);
    if (error) return error;

    while (done < count) {
        if (tty_file_hung_up(file) || tty->other_closed) {
            error = -EIO;
            break;
        }

        usize used = write_some(tty, buf + done, count - done);

        done += used;

        if (tty->reply_length)
            send_replies(tty);

        if (used) {
            cond_resched();
            continue;
        }

        if (file->flags & O_NONBLOCK) {
            error = -EAGAIN;
            break;
        }

        error = wait_event_interruptible(tty->write_wait, can_write(tty, file));
        if (error) break;
    }

    finish(&tty->writing, &tty->write_wait);

    return done ? (ssize_t)done : error;
}
