#ifndef _EVENTFD_H
#define _EVENTFD_H

#include <nucleus/kernel.h>

struct file;

int do_eventfd(u32 count, int flags);

// For the kernel, to tell a program about something. Also works in interrupts.
bool is_eventfd(const struct file* file);
void eventfd_signal(struct file* file, u64 value);

struct itimer_ns {
    u64 interval;
    u64 value;
};

int do_timerfd_create(int clock, int flags);
int do_timerfd_settime(int fd, int flags, const struct itimer_ns* new_time, struct itimer_ns* old);
int do_timerfd_gettime(int fd, struct itimer_ns* out);

// Called after the real time clock was set
void timerfd_clock_was_set(void);

#endif // _EVENTFD_H
