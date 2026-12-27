#ifndef _SPINLOCK_H
#define _SPINLOCK_H

#include <nucleus/kernel.h>
#include <stdbool.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>

typedef struct {
    volatile u8 lock;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void lock_acquire(spinlock_t* sl) {
    while (__atomic_test_and_set(&sl->lock, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&sl->lock, __ATOMIC_RELAXED)) {
#ifdef X86_64
            cpu_pause();
#endif
        }
    }
}

static inline bool lock_try_acquire(spinlock_t* sl) {
    return !__atomic_test_and_set(&sl->lock, __ATOMIC_ACQUIRE);
}

static inline void lock_release(spinlock_t* sl) {
    __atomic_clear(&sl->lock, __ATOMIC_RELEASE);
}

#ifdef X86_64
static inline u64 lock_acquire_irqsave(spinlock_t* sl) {
    u64 flags;
    __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) :: "memory");
    lock_acquire(sl);
    return flags;
}

static inline void lock_release_irqrestore(spinlock_t* sl, u64 flags) {
    lock_release(sl);
    __asm__ volatile("pushq %0\n\tpopfq" :: "r"(flags) : "memory", "cc");
}

#endif

static inline void lock_init(spinlock_t *sl) {
    *sl = (spinlock_t)SPINLOCK_INIT;
}

#endif // _SPINLOCK_H