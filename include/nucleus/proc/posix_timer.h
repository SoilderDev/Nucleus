#ifndef _POSIX_TIMER_H
#define _POSIX_TIMER_H

#include <nucleus/proc/signal.h>

struct signal_struct;

struct sigevent {
    sigval_t sigev_value;
    int sigev_signo;
    int sigev_notify;
    int sigev_tid;
    int pad_[11];
};

_Static_assert(sizeof(struct sigevent) == 64, "bad sigevent layout");

// Times are in nanoseconds. A value of 0 stops the timer.
i64 posix_timer_create(int clock, const struct sigevent* event, int* user_id);
i64 posix_timer_settime(int id, bool absolute, u64 value, u64 interval, u64* old_value, u64* old_interval);
i64 posix_timer_gettime(int id, u64* value, u64* interval);
i64 posix_timer_getoverrun(int id);
i64 posix_timer_delete(int id);

// A signal with SI_TIMER was taken from the queue. With siglock held.
void posix_timer_taken(siginfo_t* info);
// The process ends, or runs another program
void exit_posix_timers(struct signal_struct* signal);

#endif // _POSIX_TIMER_H
