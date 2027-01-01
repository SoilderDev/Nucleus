#ifndef _STDIO_H
#define _STDIO_H

#include <nucleus/kernel.h>
#include <nucleus/smp/panic.h>
#include <stdarg.h>

// Formating

int kvprintf(char *out, usize size, cstr fmt, va_list args);

int vsprintf(char *out, cstr fmt, va_list args);
int sprintf(char *out, cstr fmt, ...);
int snprintf(char *out, usize size, cstr fmt, ...);

void debug_write(char *buf, int len);
void debug_break_lock(void);

void vdebugf(cstr fmt, va_list args);
void debugf(cstr fmt, ...);

// Logging

enum log_level {
    LOG_EMERG = 0,
    LOG_ALERT,
    LOG_CRIT,
    LOG_ERR,
    LOG_WARN,
    LOG_NOTICE,
    LOG_INFO,
    LOG_DEBUG,
    LOG_LEVEL_COUNT
};

// Messages less important than `level` are only kept in the log
void log_set_level(enum log_level level);

// The same for the consoles alone, and not for the debug port
enum log_level log_get_console_level(void);
void log_set_console_level(enum log_level level);

// The kernel log keeps the last messages of all levels. `seq` numbers them.
struct log_record {
    u64 seq;
    u64 time;                       // ns since boot
    u32 length;
    enum log_level level;
    u32 facility;                   // 0: kernel, 1: written by a program
};

// Reads the first message from number *seq on, and moves *seq behind it. If old
// messages were lost, *seq jumps. The text has no newline at the end. Returns
// whether there was one.
bool log_read(u64* seq, struct log_record* record, char* text, usize size);
u64 log_first_seq(void);
u64 log_next_seq(void);
void log_add(enum log_level level, u32 facility, cstr text, usize length);

// Gets every message that is shown, as a full line. Called in any context and
// with any lock held.
extern void (*log_console_write)(const struct log_record* record, cstr text, usize length);

// Set once the kernel has panicked. Locks may be held by nobody then.
extern bool panic_in_progress;

void printk(enum log_level level, cstr fmt, ...);

// The system cannot go on: this panics and does not return. Log details that
// belong to it before, with pr_alert().
#define pr_emerg(...)  kernel_panic(__VA_ARGS__)
#define pr_alert(...)  printk(LOG_ALERT,  __VA_ARGS__)
#define pr_crit(...)   printk(LOG_CRIT,   __VA_ARGS__)
#define pr_err(...)    printk(LOG_ERR,    __VA_ARGS__)
#define pr_warn(...)   printk(LOG_WARN,   __VA_ARGS__)
#define pr_notice(...) printk(LOG_NOTICE, __VA_ARGS__)
#define pr_info(...)   printk(LOG_INFO,   __VA_ARGS__)
#define pr_debug(...)  printk(LOG_DEBUG,  __VA_ARGS__)

#endif // _STDIO_H