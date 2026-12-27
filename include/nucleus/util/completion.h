#ifndef _COMPLETION_H
#define _COMPLETION_H

#include <nucleus/util/wait.h>

// Waits for something that happens once, such as the end of a transfer. Unlike a
// wait queue, it can be on the stack of the task that waits: complete() does not
// touch it any more when wait_for_completion() returns.
struct completion {
    spinlock_t lock;
    u32 done;
    wait_queue_head_t wait;
};

void init_completion(struct completion* x);
void complete(struct completion* x);            // also in an interrupt
void wait_for_completion(struct completion* x);
// Returns whether it happened within so many milliseconds
bool wait_for_completion_timeout(struct completion* x, u32 ms);

#endif // _COMPLETION_H
