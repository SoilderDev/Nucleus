#ifndef _WORKQUEUE_H
#define _WORKQUEUE_H

#include <nucleus/kernel.h>
#include <nucleus/util/list.h>

// Runs functions later in a kernel thread, where they can sleep. For interrupt
// handlers that find something to do that takes longer. All work from schedule_work()
// shares one thread, so it should not wait for long. What does gets a queue of its own.
struct work_struct {
    struct list_head node;
    void (*func)(struct work_struct* work);
    struct workqueue_struct* wq;    // where it was put last
    bool pending;
};

// A thread that does its work in the order it came
struct workqueue_struct;

struct workqueue_struct* alloc_ordered_workqueue(cstr name);
void destroy_workqueue(struct workqueue_struct* wq);    // finishes what is waiting
bool queue_work(struct workqueue_struct* wq, struct work_struct* work);
void flush_workqueue(struct workqueue_struct* wq);      // waits until it has nothing to do

void init_work(struct work_struct* work, void (*func)(struct work_struct*));
// Returns false if it is already waiting for its turn. Can be called anywhere.
bool schedule_work(struct work_struct* work);
// Takes it back, and waits if it is running. Not from the function itself.
void cancel_work_sync(struct work_struct* work);

#endif // _WORKQUEUE_H
