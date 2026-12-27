#ifndef _WORKQUEUE_H
#define _WORKQUEUE_H

#include <nucleus/kernel.h>
#include <nucleus/util/list.h>

// Runs functions later in a kernel thread, where they can sleep. For interrupt
// handlers that find something to do that takes longer. All work shares one thread,
// so it should not wait for long.
struct work_struct {
    struct list_head node;
    void (*func)(struct work_struct* work);
    bool pending;
};

void init_work(struct work_struct* work, void (*func)(struct work_struct*));
// Returns false if it is already waiting for its turn. Can be called anywhere.
bool schedule_work(struct work_struct* work);
// Takes it back, and waits if it is running. Not from the function itself.
void cancel_work_sync(struct work_struct* work);

#endif // _WORKQUEUE_H
