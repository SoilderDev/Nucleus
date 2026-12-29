#ifndef _LIST_H
#define _LIST_H

#include <nucleus/kernel.h>

struct list_head {
    struct list_head* next;
    struct list_head* prev;
};

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

#ifndef container_of
#define container_of(ptr, type, member) ((type*)((u8*)(ptr) - __builtin_offsetof(type, member)))
#endif

#define list_entry(ptr, type, member) container_of(ptr, type, member)

#define list_for_each_entry(pos, head, member)                              \
    for (pos = list_entry((head)->next, __typeof__(*pos), member);          \
         &pos->member != (head);                                            \
         pos = list_entry(pos->member.next, __typeof__(*pos), member))

#define list_for_each_entry_reverse(pos, head, member)                      \
    for (pos = list_entry((head)->prev, __typeof__(*pos), member);          \
         &pos->member != (head);                                            \
         pos = list_entry(pos->member.prev, __typeof__(*pos), member))

#define list_for_each_entry_safe(pos, tmp, head, member)                    \
    for (pos = list_entry((head)->next, __typeof__(*pos), member),          \
         tmp = list_entry(pos->member.next, __typeof__(*pos), member);      \
         &pos->member != (head);                                            \
         pos = tmp, tmp = list_entry(tmp->member.next, __typeof__(*tmp), member))

static inline void INIT_LIST_HEAD(struct list_head* list) {
    list->next = list;
    list->prev = list;
}

static inline void list_add_between(struct list_head* node, struct list_head* prev, struct list_head* next) {
    next->prev = node;
    node->next = next;
    node->prev = prev;
    prev->next = node;
}

static inline void list_add(struct list_head* node, struct list_head* head) {
    list_add_between(node, head, head->next);
}

static inline void list_add_tail(struct list_head* node, struct list_head* head) {
    list_add_between(node, head->prev, head);
}

static inline void list_del(struct list_head* node) {
    node->next->prev = node->prev;
    node->prev->next = node->next;
    INIT_LIST_HEAD(node);
}

static inline bool list_empty(const struct list_head* head) {
    return head->next == head;
}

#endif // _LIST_H
