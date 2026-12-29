#ifndef _IDR_H
#define _IDR_H

#include <nucleus/kernel.h>

// Gives small numbers to pointers, such as handles. It has no lock of its own.

struct idr {
    void** slots;
    u32 size, count;
    u32 first_free;                 // no free number is lower
};

static inline void idr_init(struct idr* idr) {
    *idr = (struct idr) { 0 };
}

// The lowest free number from 1 on, or -ENOMEM or -ENOSPC
int idr_alloc(struct idr* idr, void* pointer);
void* idr_find(const struct idr* idr, u32 id);              // or NULL
void* idr_replace(struct idr* idr, u32 id, void* pointer);  // returns the old one
void* idr_remove(struct idr* idr, u32 id);                  // returns what it was
void idr_destroy(struct idr* idr);                          // not what is in it

// The first one from `id` on, or NULL. Start with 1, and then increase `id`.
void* idr_get_next(const struct idr* idr, u32* id);

#endif // _IDR_H
