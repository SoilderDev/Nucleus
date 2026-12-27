#ifndef _TTY_H
#define _TTY_H

#include <nucleus/dev/device.h>
#include <nucleus/tty/termios.h>

// Terminals. A driver moves bytes to and from a device. The common code between
// it and programs does line editing, echo, signals and job control.
//
// Lock order: slave->lock, master->lock (for pseudo terminals), then locks of
// drivers, or tasklist_lock.

#define TTY_MAJOR      4
#define PTY_MASTER_MAJOR 128
#define PTY_SLAVE_MAJOR  136

#define TTY_BUFFER_SIZE 4096
#define TTY_REPLY_MAX   64

struct tty_struct;
struct seq_file;

struct tty_operations {
    // For every user (open_count is the number of the others), and after the
    // last one
    int  (*open)(struct tty_struct* tty);
    void (*close)(struct tty_struct* tty);

    // Takes as many bytes as there is room for. Called with tty->lock held,
    // possibly in an interrupt.
    usize (*write)(struct tty_struct* tty, const u8* buf, usize count);
    // The same without tty->lock and without translating anything, if a driver
    // cannot be called with it. write() then only has to exist.
    usize (*write_unlocked)(struct tty_struct* tty, const u8* buf, usize count);
    usize (*write_room)(struct tty_struct* tty);

    // The rest is optional
    usize (*chars_in_buffer)(struct tty_struct* tty);
    void (*flush_buffer)(struct tty_struct* tty);
    void (*start)(struct tty_struct* tty);          // output goes on after ^S
    void (*unthrottle)(struct tty_struct* tty);     // there is room for input again
    void (*set_termios)(struct tty_struct* tty, const struct termios2* old);
    int  (*tiocmget)(struct tty_struct* tty);
    int  (*tiocmset)(struct tty_struct* tty, u32 set, u32 clear);
    void (*hangup)(struct tty_struct* tty);
    void (*send_break)(struct tty_struct* tty, bool on);
    int  (*ioctl)(struct tty_struct* tty, struct file* file, u32 cmd, void* arg); // -ENOTTY: not mine
    void (*destroy)(struct tty_struct* tty);        // no references are left
};

struct tty_driver {
    cstr name;                      // of its devices, such as "ttyS"
    cstr driver_name;
    u32 major;
    u32 first_minor;
    u32 count;
    u32 name_base;                  // number in the name of the first device
    bool is_pty;
    bool reset_termios;             // settings do not outlast the last user
    struct termios2 init_termios;
    const struct tty_operations* ops;

    struct tty_struct** ttys;
    struct cdev cdev;
    struct list_head node;
};

struct tty_struct {
    struct tty_driver* driver;
    u32 index;
    char name[16];
    u32 refs;
    struct tty_struct* pair;        // whose references count for both sides
    u32 open_count;                 // protected by tty_mutex
    void* driver_data;
    struct tty_struct* link;        // the other side of a pseudo terminal
    dev_t devt;

    wait_queue_head_t read_wait;
    wait_queue_head_t write_wait;
    bool reading;                   // one read() and one write() at a time
    bool writing;

    // Everything below is protected by the lock
    spinlock_t lock;
    struct termios2 termios;
    struct winsize winsize;
    u32 hangups;                    // files from before the last one are dead
    bool other_closed;              // the other side of a pseudo terminal
    bool exclusive;
    bool stopped;                   // by ^S or tcflow()
    bool packet;                    // this is a master in packet mode
    u8 packet_status;

    // Input. Positions only grow; the index is their rest.
    u8* read_buf;
    u64 line_ends[TTY_BUFFER_SIZE / 64]; // bit per byte that ends a line
    u32 head;                       // where the next byte goes
    u32 line_head;                  // end of the last complete line
    u32 tail;                       // where programs read
    u32 column;                     // of the cursor
    u32 line_column;                // where the current input line starts
    bool literal_next;              // after ^V
    bool erasing;                   // inside \.../ for ECHOPRT
    u8 reply[TTY_REPLY_MAX];        // answers of the terminal to escape codes
    u32 reply_length;

    // Job control, protected by tasklist_lock
    pid_t session;
    pid_t pgrp;
};

// What an open file refers to
struct tty_file {
    struct tty_struct* tty;
    u32 hangups;
    bool console;                   // opened as /dev/console: vhangup() spares it
};

extern const struct termios2 tty_std_termios;
extern const struct file_operations tty_fops;
extern mutex_t tty_mutex;           // the lists of drivers and terminals, open and close

int tty_register_driver(struct tty_driver* driver);
int tty_register_device(struct tty_driver* driver, u32 index);
void tty_drivers_show(struct seq_file* m);

// Whether everybody may use TIOCSTI, see /proc/sys/dev/tty/legacy_tiocsti
extern bool tty_legacy_tiocsti;

// A new terminal with one reference
struct tty_struct* tty_alloc(struct tty_driver* driver, u32 index);
struct tty_struct* tty_get(struct tty_struct* tty);
void tty_put(struct tty_struct* tty);

// Opens a terminal for a file that has been looked up. tty_mutex is held.
int tty_open_file(struct tty_struct* tty, struct file* file, bool console, bool noctty);

// Input from the device, in any context. Returns how many bytes were accepted.
usize tty_receive(struct tty_struct* tty, const u8* buf, usize count);

// Queues an answer of the terminal itself. Called by write().
void tty_reply(struct tty_struct* tty, const char* text, usize count);

void tty_wakeup(struct tty_struct* tty);            // there is room for output
void tty_hangup(struct tty_struct* tty);
void tty_set_winsize(struct tty_struct* tty, const struct winsize* size);
struct tty_file* tty_from_file(struct file* file);  // NULL if it is something else

// Line discipline: n_tty.c
usize n_tty_receive(struct tty_struct* tty, const u8* buf, usize count); // lock held
ssize_t n_tty_read(struct tty_struct* tty, struct file* file, u8* buf, usize count);
ssize_t n_tty_write(struct tty_struct* tty, struct file* file, const u8* buf, usize count);
bool n_tty_input_available(struct tty_struct* tty, bool poll);
usize n_tty_chars(struct tty_struct* tty);
void n_tty_flush_input(struct tty_struct* tty);
void n_tty_set_termios(struct tty_struct* tty, const struct termios2* old);
void tty_stop(struct tty_struct* tty);              // lock held
void tty_start(struct tty_struct* tty);             // lock held

bool tty_file_hung_up(struct file* file);

// tty_ioctl.c
int tty_ioctl(struct file* file, u64 cmd, void* arg);
int tty_mode_ioctl(struct tty_struct* tty, struct file* file, u32 cmd, void* arg);
void tty_flush_output(struct tty_struct* tty);
int tty_wait_until_sent(struct tty_struct* tty);

// Job control: tty_jobctl.c
struct tty_struct* get_current_tty(void);           // with a reference, or NULL
int tty_check_change(struct tty_struct* tty, int sig);
void tty_open_proc_set_tty(struct file* file, struct tty_struct* tty);
int tty_jobctl_ioctl(struct tty_struct* tty, struct tty_struct* real, struct file* file, u32 cmd, void* arg);
void tty_signal_session(struct tty_struct* tty);
void session_clear_tty(pid_t session);              // tasklist_lock held
void disassociate_ctty(bool exiting);
dev_t tty_devnum(struct tty_struct* tty);

// The terminal behind /dev/console, or NULL. No reference: consoles stay.
struct tty_struct* console_tty(void);

// Terminals that a driver creates on demand, for example /dev/tty0 and ptmx
int ptmx_open(struct inode* inode, struct file* file);
struct tty_struct* vt_foreground_tty(void);
void tty_foreground_changed(void);      // tty.c: wakes those who watch /sys/class/tty/tty0/active

#endif // _TTY_H
