#ifndef _WAIT_H
#define _WAIT_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/util/list.h>
#include <nucleus/util/spinlock.h>

struct task_struct;

u64 timer_ticks(void);

typedef struct {
    spinlock_t lock;
    struct list_head entries;
} wait_queue_head_t;

typedef struct wait_entry {
    struct list_head node;
    void (*func)(struct wait_entry* entry);
    void* private_data;
    bool woken;
    u32 key;                    // what happened: POLL* bits, or 0 for unknown
    struct task_struct* task;   // NULL if only func is to be called
} wait_entry_t;

#define DECLARE_WAIT_QUEUE_HEAD(name) \
    wait_queue_head_t name = { SPINLOCK_INIT, LIST_HEAD_INIT(name.entries) }

void init_waitqueue_head(wait_queue_head_t* wq);
void init_wait_entry(wait_entry_t* entry);
void add_wait_queue(wait_queue_head_t* wq, wait_entry_t* entry);
void remove_wait_queue(wait_queue_head_t* wq, wait_entry_t* entry);
void wake_up(wait_queue_head_t* wq);
void wake_up_all(wait_queue_head_t* wq);

// Wakes everybody and says which POLL* events are the reason
void wake_up_poll(wait_queue_head_t* wq, u32 key);

// Sleep until `woken` is set or the tick `deadline` passes (0: no limit). The
// interruptible version returns -ERESTARTSYS if a signal arrives first.
void wait_sleep(bool* woken, u64 deadline);
int wait_sleep_interruptible(bool* woken, u64 deadline);

// Sleep until the condition is true. It can be evaluated more often than one would think, so
// it must only look, and not take or count anything.
#define wait_event(wq, condition)                   \
    do {                                            \
        while (!(condition)) {                      \
            wait_entry_t wait_;                     \
            init_wait_entry(&wait_);                \
            add_wait_queue(&(wq), &wait_);          \
            if (!(condition))                       \
                wait_sleep(&wait_.woken, 0);        \
            remove_wait_queue(&(wq), &wait_);       \
        }                                           \
    } while (0)

// The same with a tick to give up at. Evaluates to whether the condition is true.
#define wait_event_deadline(wq, condition, deadline) \
    ({                                              \
        bool result_;                               \
        u64 deadline_ = (deadline);                 \
        while (!(result_ = (condition)) && (i64)(deadline_ - timer_ticks()) > 0) { \
            wait_entry_t wait_;                     \
            init_wait_entry(&wait_);                \
            add_wait_queue(&(wq), &wait_);          \
            if (!(condition))                       \
                wait_sleep(&wait_.woken, deadline_); \
            remove_wait_queue(&(wq), &wait_);       \
        }                                           \
        result_;                                    \
    })

// Evaluates to 0, or -ERESTARTSYS if a signal arrived. Return that value from
// the file operation: the system call is then restarted or fails with -EINTR.
#define wait_event_interruptible(wq, condition)     \
    ({                                              \
        int result_ = 0;                            \
        while (!result_ && !(condition)) {          \
            wait_entry_t wait_;                     \
            init_wait_entry(&wait_);                \
            add_wait_queue(&(wq), &wait_);          \
            if (!(condition))                       \
                result_ = wait_sleep_interruptible(&wait_.woken, 0); \
            remove_wait_queue(&(wq), &wait_);       \
        }                                           \
        result_;                                    \
    })

// The same with a tick to give up at (0: never), and then the result is -ETIME
#define wait_event_interruptible_deadline(wq, condition, deadline) \
    ({                                              \
        int result_ = 0;                            \
        u64 deadline_ = (deadline);                 \
        while (!result_ && !(condition)) {          \
            wait_entry_t wait_;                     \
            init_wait_entry(&wait_);                \
            add_wait_queue(&(wq), &wait_);          \
            if (!(condition))                       \
                result_ = wait_sleep_interruptible(&wait_.woken, deadline_); \
            if (!result_ && !wait_.woken && !(condition)) \
                result_ = -ETIME;                   \
            remove_wait_queue(&(wq), &wait_);       \
        }                                           \
        result_;                                    \
    })

#endif // _WAIT_H
