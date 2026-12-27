#ifndef _MUTEX_H
#define _MUTEX_H

#include <nucleus/util/spinlock.h>

struct task_struct;
struct mutex_waiter;

// A sleeping lock: a task that has to wait gives up the CPU. Never take one in
// an interrupt handler, with interrupts disabled or while holding a spinlock.
typedef struct {
    spinlock_t lock;
    struct task_struct* owner;
    struct mutex_waiter* first;
    struct mutex_waiter* last;
} mutex_t;

#define MUTEX_INIT { SPINLOCK_INIT, NULL, NULL, NULL }

static inline void mutex_init(mutex_t* m) {
    *m = (mutex_t)MUTEX_INIT;
}

void mutex_lock(mutex_t* m);
void mutex_unlock(mutex_t* m);

#endif // _MUTEX_H
