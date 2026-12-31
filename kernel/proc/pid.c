#include <nucleus/kernel.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

#define PID_HASH_SIZE 256
#define PAGE_ENTRIES  1024

// Every task has one number in the kernel, which is also the one in the first namespace. In the
// namespaces below it has another one for each level.

LIST_HEAD(task_list);
spinlock_t tasklist_lock = SPINLOCK_INIT;

static struct list_head pid_hash[PID_HASH_SIZE];
static pid_t last_pid = 0;

struct pid_namespace init_pid_ns = {
    .ns = { 1, CLONE_NEWPID, PROC_PID_INIT_INO },
    .user_ns = &init_user_ns,
};

// The numbers of a task in a namespace. nr[level] is that of its own one.
struct pid_numbers {
    struct pid_namespace* ns;
    pid_t nr[MAX_PID_NS_LEVEL + 1];
};

// By the number in the kernel; NULL in the first namespace. Taken last, after tasklist_lock.
static struct pid_numbers* numbers[PID_MAX];
static spinlock_t numbers_lock = SPINLOCK_INIT;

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

// Between the numbers of a namespace and those of the kernel

static pid_t* slot(struct pid_namespace* ns, pid_t nr, bool create) {
    pid_t** page = &ns->map[nr / PAGE_ENTRIES];

    if (!*page && create)
        *page = kzalloc(PAGE_ENTRIES * sizeof(pid_t));

    return *page ? &(*page)[nr % PAGE_ENTRIES] : NULL;
}

pid_t pid_nr_ns(pid_t pid, const struct pid_namespace* ns) {
    if (ns == &init_pid_ns || pid <= 0 || pid >= PID_MAX) return pid;

    u64 flags = lock_acquire_irqsave(&numbers_lock);
    struct pid_numbers* n = numbers[pid];
    struct pid_namespace* at = n ? n->ns : NULL;

    while (at && at->level > ns->level)
        at = at->parent;

    pid_t nr = at == ns ? n->nr[ns->level] : 0;

    lock_release_irqrestore(&numbers_lock, flags);

    return nr;
}

pid_t pid_from_nr(pid_t nr, struct pid_namespace* ns) {
    if (ns == &init_pid_ns) return nr;
    if (nr <= 0 || nr >= PID_MAX) return 0;

    u64 flags = lock_acquire_irqsave(&numbers_lock);
    pid_t* entry = slot(ns, nr, false);
    pid_t pid = entry ? *entry : 0;

    lock_release_irqrestore(&numbers_lock, flags);

    return pid;
}

pid_t pid_vnr(pid_t pid) {
    return pid_nr_ns(pid, current->pid_ns);
}

pid_t vpid_to_pid(pid_t nr) {
    return pid_from_nr(nr, current->pid_ns);
}

struct task_struct* find_task_by_vpid(pid_t nr) {
    return find_task_by_pid(vpid_to_pid(nr));
}

struct task_struct* find_get_task_by_vpid(pid_t nr) {
    return find_get_task(vpid_to_pid(nr));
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

static void free_numbers(struct pid_numbers* n) {
    for (struct pid_namespace* ns = n->ns; ns->level; ns = ns->parent)
        *slot(ns, n->nr[ns->level], false) = 0;
}

// Chooses one in every namespace. numbers_lock is held.
static bool choose_numbers(struct pid_numbers* n, struct pid_namespace* own, pid_t pid) {
    for (struct pid_namespace* ns = own; ns->level; ns = ns->parent) {
        pid_t* entry = NULL;

        for (int i = 0; i < PID_MAX; i++) {
            ns->last = ns->last + 1 < PID_MAX ? ns->last + 1 : 300;
            entry = slot(ns, ns->last, true);

            if (!entry || !*entry) break;
        }

        if (!entry || *entry) {
            // Those chosen so far
            for (struct pid_namespace* done = own; done != ns; done = done->parent)
                *slot(done, n->nr[done->level], false) = 0;

            return false;
        }

        *entry = pid;
        n->nr[ns->level] = ns->last;
    }

    return true;
}

// Returns the next free pid or an error. The caller holds tasklist_lock and
// attaches the task before releasing it.
pid_t alloc_pid(struct pid_namespace* ns) {
    pid_t pid = -EAGAIN;

    // Without its init process nobody would look after a new one
    if (ns->dead) return -ENOMEM;

    for (int i = 0; i < PID_MAX && pid < 0; i++) {
        last_pid = last_pid + 1 < PID_MAX ? last_pid + 1 : 300;

        if (!pid_used(last_pid))
            pid = last_pid;
    }

    if (pid < 0 || !ns->level) return pid;

    struct pid_numbers* n = kzalloc(sizeof(*n));
    if (!n) return -ENOMEM;

    lock_acquire(&numbers_lock);

    if (choose_numbers(n, ns, pid)) {
        n->ns = get_pid_ns(ns);
        numbers[pid] = n;
    } else {
        kfree(n);
        pid = -EAGAIN;
    }

    lock_release(&numbers_lock);

    return pid;
}

void release_pid(pid_t pid) {
    if (pid <= 0 || pid >= PID_MAX || !numbers[pid] || pid_used(pid)) return;

    lock_acquire(&numbers_lock);

    struct pid_numbers* n = numbers[pid];

    numbers[pid] = NULL;
    free_numbers(n);
    lock_release(&numbers_lock);
    put_pid_ns(n->ns);
    kfree(n);
}

void attach_pid(struct task_struct* task) {
    list_add(&task->pid_node, bucket(task->pid));
}

void detach_pid(struct task_struct* task) {
    list_del(&task->pid_node);
}

// Namespaces

struct pid_namespace* get_pid_ns(struct pid_namespace* ns) {
    __atomic_add_fetch(&ns->ns.count, 1, __ATOMIC_RELAXED);

    return ns;
}

void put_pid_ns(struct pid_namespace* ns) {
    while (ns && ns != &init_pid_ns && !__atomic_sub_fetch(&ns->ns.count, 1, __ATOMIC_ACQ_REL)) {
        struct pid_namespace* parent = ns->parent;

        for (usize i = 0; i < sizeof(ns->map) / sizeof(ns->map[0]); i++)
            kfree(ns->map[i]);

        put_user_ns(ns->user_ns);
        kfree(ns);
        ns = parent;
    }
}

struct pid_namespace* create_pid_ns(struct pid_namespace* parent, struct user_namespace* user_ns) {
    if (parent->level >= MAX_PID_NS_LEVEL) return ERR_PTR(-ENOSPC);

    struct pid_namespace* ns = kzalloc(sizeof(*ns));
    if (!ns) return ERR_PTR(-ENOMEM);

    ns->ns = (struct ns_common) { 1, CLONE_NEWPID, alloc_ns_id() };
    ns->parent = get_pid_ns(parent);
    ns->level = parent->level + 1;
    ns->user_ns = get_user_ns(user_ns);

    return ns;
}

// Who gets the children of a dead process: the next one above that asked for them, or the init
// process of the namespace. With tasklist_lock held.
struct task_struct* find_reaper(struct task_struct* task) {
    struct pid_namespace* ns = task->pid_ns;
    struct task_struct* p;

    for (p = task->real_parent; p && p->pid && p->pid_ns == ns; p = p->real_parent) {
        if (p->signal->child_subreaper && __atomic_load_n(&p->signal->live, __ATOMIC_ACQUIRE))
            return p->group_leader;

        if (p->group_leader == ns->reaper || p == p->real_parent) break;
    }

    while (ns->level && (!ns->reaper || ns->reaper == task->group_leader))
        ns = ns->parent;

    return ns->level ? ns->reaper : find_process(1);
}

// The first process of a namespace takes all others with it
void zap_pid_ns(struct task_struct* init) {
    struct pid_namespace* ns = init->pid_ns;
    struct task_struct* p;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    ns->dead = true;

    for (;;) {
        bool found = false;

        set_current_state(TASK_UNINTERRUPTIBLE);

        for_each_process(p) {
            struct pid_namespace* at = p->pid_ns;

            while (at && at != ns)
                at = at->parent;

            if (!at || p == init || (p->exit_state && p->signal->nr_threads == 1)) continue;

            found = true;

            if (!(p->signal->flags & SIGNAL_GROUP_EXIT))
                send_sig_info(SIGKILL, NULL, p, true);
        }

        if (!found) break;

        ns->zapping = current;
        lock_release_irqrestore(&tasklist_lock, flags);
        schedule();
        flags = lock_acquire_irqsave(&tasklist_lock);
    }

    ns->zapping = NULL;
    set_current_state(TASK_RUNNING);
    lock_release_irqrestore(&tasklist_lock, flags);
}
