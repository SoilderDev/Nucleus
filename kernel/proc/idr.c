#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/util/idr.h>

#define IDR_START 32
#define IDR_LIMIT (1U << 20)

static int grow(struct idr* idr) {
    u32 size = idr->size ? idr->size * 2 : IDR_START;

    if (size > IDR_LIMIT) return -ENOSPC;

    void** slots = kvzalloc(size * sizeof(*slots));

    if (!slots) return -ENOMEM;

    if (idr->slots)
        memcpy(slots, idr->slots, idr->size * sizeof(*slots));

    kvfree(idr->slots);
    idr->slots = slots;
    idr->size = size;

    return 0;
}

int idr_alloc(struct idr* idr, void* pointer) {
    u32 id = idr->first_free ? idr->first_free : 1;

    while (id < idr->size && idr->slots[id])
        id++;

    if (id >= idr->size) {
        int error = grow(idr);
        if (error) return error;
    }

    idr->slots[id] = pointer;
    idr->first_free = id + 1;
    idr->count++;

    return id;
}

void* idr_find(const struct idr* idr, u32 id) {
    return id && id < idr->size ? idr->slots[id] : NULL;
}

void* idr_replace(struct idr* idr, u32 id, void* pointer) {
    void* old = idr_find(idr, id);

    if (old)
        idr->slots[id] = pointer;

    return old;
}

void* idr_remove(struct idr* idr, u32 id) {
    void* old = idr_find(idr, id);

    if (old) {
        idr->slots[id] = NULL;
        idr->count--;

        if (id < idr->first_free)
            idr->first_free = id;
    }

    return old;
}

void idr_destroy(struct idr* idr) {
    kvfree(idr->slots);
    idr_init(idr);
}

void* idr_get_next(const struct idr* idr, u32* id) {
    for (u32 i = *id; i < idr->size; i++) {
        if (idr->slots[i]) {
            *id = i;
            return idr->slots[i];
        }
    }

    return NULL;
}
