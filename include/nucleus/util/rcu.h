#ifndef _RCU_H
#define _RCU_H

#include <nucleus/util/list.h>

// Read-copy-update: lists that are read without a lock. A reader sees an entry either before
// or after a change, and an entry that was removed stays in memory until nobody can see it
// any more. Changes still need a lock among themselves.
//
// The kernel is not preemptible, so a reader has only one duty: it must not sleep between
// finding something and the last use of it. Once every CPU has switched to another task,
// all readers from before are done.

struct rcu_head {
    struct rcu_head* next;
    void (*func)(struct rcu_head* head);
};

#define rcu_read_lock()   __asm__ volatile("" ::: "memory")
#define rcu_read_unlock() __asm__ volatile("" ::: "memory")

#define rcu_dereference(p)       __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define rcu_assign_pointer(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

// Calls the function when all current readers are done. Can be called anywhere, and the
// function runs in a thread.
void call_rcu(struct rcu_head* head, void (*func)(struct rcu_head*));
// Waits for all current readers
void synchronize_rcu(void);

static inline void list_add_rcu(struct list_head* node, struct list_head* head) {
    node->next = head->next;
    node->prev = head;
    node->next->prev = node;
    __atomic_store_n(&head->next, node, __ATOMIC_RELEASE);
}

static inline void list_add_tail_rcu(struct list_head* node, struct list_head* head) {
    struct list_head* prev = head->prev;

    node->next = head;
    node->prev = prev;
    head->prev = node;
    __atomic_store_n(&prev->next, node, __ATOMIC_RELEASE);
}

// The entry still points into the list, for those who are looking at it
static inline void list_del_rcu(struct list_head* node) {
    node->next->prev = node->prev;
    __atomic_store_n(&node->prev->next, node->next, __ATOMIC_RELEASE);
    node->prev = NULL;
}

#define list_for_each_entry_rcu(pos, head, member)                          \
    for (pos = list_entry(rcu_dereference((head)->next), __typeof__(*pos), member); \
         &pos->member != (head);                                            \
         pos = list_entry(rcu_dereference(pos->member.next), __typeof__(*pos), member))

#endif // _RCU_H
