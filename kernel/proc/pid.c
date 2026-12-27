#include <nucleus/kernel.h>
#include <nucleus/proc/sched.h>

#define PID_HASH_SIZE 256

LIST_HEAD(task_list);
spinlock_t tasklist_lock = SPINLOCK_INIT;

static struct list_head pid_hash[PID_HASH_SIZE];
static pid_t last_pid = 0;

static struct list_head* bucket(pid_t pid) {
    struct list_head* head = &pid_hash[pid % PID_HASH_SIZE];

    if (!head->next)
        INIT_LIST_HEAD(head);

    return head;
}

struct task_struct* find_task_by_pid(pid_t pid) {
    struct task_struct* task;

    if (pid <= 0) return NULL;

    list_for_each_entry(task, bucket(pid), pid_node) {
        if (task->pid == pid)
            return task;
    }

    return NULL;
}

struct task_struct* find_process(pid_t tgid) {
    struct task_struct* task = find_task_by_pid(tgid);

    return task && thread_group_leader(task) ? task : NULL;
}

struct task_struct* find_get_task(pid_t pid) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = find_task_by_pid(pid);

    if (task)
        get_task_struct(task);

    lock_release_irqrestore(&tasklist_lock, flags);

    return task;
}

// A number stays taken while it names a process group or session, even if the
// process that started it is gone
static bool pid_used(pid_t pid) {
    struct task_struct* p;

    if (find_task_by_pid(pid)) return true;

    for_each_process(p) {
        if (p->signal->pgrp == pid || p->signal->session == pid)
            return true;
    }

    return false;
}

// Returns the next free pid or -EAGAIN. The caller holds tasklist_lock and
// attaches the task before releasing it.
pid_t alloc_pid(void) {
    for (int i = 0; i < PID_MAX; i++) {
        last_pid = last_pid + 1 < PID_MAX ? last_pid + 1 : 300;

        if (!pid_used(last_pid)) return last_pid;
    }

    return -EAGAIN;
}

void attach_pid(struct task_struct* task) {
    list_add(&task->pid_node, bucket(task->pid));
}

void detach_pid(struct task_struct* task) {
    list_del(&task->pid_node);
}
