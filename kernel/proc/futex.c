#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/proc/futex.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

#define FUTEX_BUCKETS 256
#define ROBUST_LIST_LIMIT 2048

// What a futex word is identified by: its address within an address space, or
// its physical address if it lies in shared memory
struct futex_key {
    struct mm_struct* mm;
    u64 address;
};

struct futex_q {
    struct list_head node;
    struct futex_key key;
    struct task_struct* task;
    u32 bitset;         // 0 if it waits for a lock
    u32 tid;            // its number for the owner of the lock to write
    bool woken;
};

struct futex_bucket {
    spinlock_t lock;
    struct list_head queue;
};

static struct futex_bucket buckets[FUTEX_BUCKETS];

static struct futex_bucket* key_bucket(const struct futex_key* key) {
    u64 hash = (((u64)key->mm >> 4) ^ (key->address >> 2)) * 0x9E3779B97F4A7C15ULL;

    return &buckets[hash >> 56];
}

static struct futex_bucket* lock_bucket(const struct futex_key* key, u64* flags) {
    struct futex_bucket* bucket = key_bucket(key);

    *flags = lock_acquire_irqsave(&bucket->lock);

    if (!bucket->queue.next)
        INIT_LIST_HEAD(&bucket->queue);

    return bucket;
}

static bool same_key(const struct futex_key* a, const struct futex_key* b) {
    return a->mm == b->mm && a->address == b->address;
}

static int get_key(u32* uaddr, bool shared, struct futex_key* key) {
    u64 address = (u64)uaddr;
    u32 value;

    if (address % sizeof(u32)) return -EINVAL;
    if (!access_ok(uaddr, sizeof(*uaddr))) return -EFAULT;

    key->mm = current->mm;
    key->address = address;

    while (shared) {
        if (get_user(value, uaddr)) return -EFAULT;

        u64 phys = vm_shared_phys(current->mm, address, &shared);

        if (phys) {
            key->mm = NULL;
            key->address = phys;
            break;
        }
    }

    return 0;
}

// The bucket lock is held, which is not a place to wait for a page
static int get_user_locked(u32* value, u32* uaddr) {
    pagefault_disable();
    int result = get_user(*value, uaddr);
    pagefault_enable();

    return result;
}

static void wake_waiter(struct futex_q* q) {
    struct task_struct* task = get_task_struct(q->task);

    list_del(&q->node);

    // From here on the waiter may return and its stack frame disappear
    __atomic_store_n(&q->woken, true, __ATOMIC_RELEASE);
    wake_up_process(task);
    put_task_struct(task);
}

static i64 futex_wake(u32* uaddr, bool shared, int count, u32 bitset) {
    struct futex_key key;
    struct futex_q* q;
    struct futex_q* next;
    u64 flags;
    i64 woken = 0;

    if (!bitset) return -EINVAL;

    int result = get_key(uaddr, shared, &key);
    if (result) return result;

    struct futex_bucket* bucket = lock_bucket(&key, &flags);

    list_for_each_entry_safe(q, next, &bucket->queue, node) {
        if (!same_key(&q->key, &key) || !(q->bitset & bitset))
            continue;

        wake_waiter(q);

        if (++woken >= count)
            break;
    }

    lock_release_irqrestore(&bucket->lock, flags);

    return woken;
}

// A waiter can be moved to another bucket while it sleeps
static struct futex_bucket* lock_waiter(struct futex_q* q, u64* flags) {
    for (;;) {
        struct futex_bucket* bucket = key_bucket(&q->key);

        *flags = lock_acquire_irqsave(&bucket->lock);

        if (bucket == key_bucket(&q->key)) return bucket;

        lock_release_irqrestore(&bucket->lock, *flags);
    }
}

// Sleeps until somebody has woken this waiter. 0, or why it gave up.
// `deadline` is in ktime nanoseconds, 0 for none
static i64 wait_until_woken(struct futex_q* q, u64 deadline) {
    struct futex_bucket* bucket;
    u64 flags;
    i64 result = 0;

    for (;;) {
        set_current_state(TASK_INTERRUPTIBLE);

        if (__atomic_load_n(&q->woken, __ATOMIC_SEQ_CST)) break;

        u64 now = deadline ? ktime_get_ns() : 0;

        if (deadline && now >= deadline) {
            result = -ETIMEDOUT;
            break;
        }

        if (signal_pending(current)) {
            result = -ERESTARTSYS;
            break;
        }

        schedule_timeout(deadline ? ns_to_ticks(deadline - now) : SCHEDULE_FOREVER);
    }

    set_current_state(TASK_RUNNING);

    // A wake-up that came meanwhile must not get lost
    bucket = lock_waiter(q, &flags);

    if (q->woken)
        result = 0;
    else
        list_del(&q->node);

    lock_release_irqrestore(&bucket->lock, flags);

    return result;
}

static i64 futex_wait(u32* uaddr, bool shared, u32 expected, u64 deadline, u32 bitset) {
    struct futex_q q = { .task = current, .bitset = bitset, .woken = false };
    struct futex_bucket* bucket;
    u64 flags;
    u32 value;

    if (!bitset) return -EINVAL;

    INIT_LIST_HEAD(&q.node);

    for (;;) {
        int result = get_key(uaddr, shared, &q.key);
        if (result) return result;

        // A waker changes the word before it takes the lock, so it either is
        // seen here or finds this waiter
        bucket = lock_bucket(&q.key, &flags);

        if (!get_user_locked(&value, uaddr)) break;

        lock_release_irqrestore(&bucket->lock, flags);

        if (get_user(value, uaddr)) return -EFAULT;
    }

    if (value != expected) {
        lock_release_irqrestore(&bucket->lock, flags);
        return -EAGAIN;
    }

    list_add_tail(&q.node, &bucket->queue);
    lock_release_irqrestore(&bucket->lock, flags);

    return wait_until_woken(&q, deadline);
}

// Wakes some waiters and moves others to a second futex
static i64 futex_requeue(u32* uaddr, u32* uaddr2, bool shared, int nr_wake, int nr_requeue,
                         const u32* expected) {
    struct futex_key from, to;
    struct futex_q* q;
    struct futex_q* next;
    i64 count = 0;

    if (nr_wake < 0 || nr_requeue < 0) return -EINVAL;

    for (;;) {
        int result = get_key(uaddr, shared, &from);

        if (!result)
            result = get_key(uaddr2, shared, &to);

        if (result) return result;

        struct futex_bucket* a = key_bucket(&from);
        struct futex_bucket* b = key_bucket(&to);
        struct futex_bucket* first = a < b ? a : b;
        struct futex_bucket* second = a < b ? b : a;
        u64 flags = lock_acquire_irqsave(&first->lock);

        if (second != first)
            lock_acquire(&second->lock);

        if (!a->queue.next)
            INIT_LIST_HEAD(&a->queue);

        if (!b->queue.next)
            INIT_LIST_HEAD(&b->queue);

        u32 value = 0;
        bool fault = expected && get_user_locked(&value, uaddr);
        bool changed = expected && !fault && value != *expected;

        if (!fault && !changed) {
            int moved = 0;
            LIST_HEAD(requeue);

            list_for_each_entry_safe(q, next, &a->queue, node) {
                if (!q->bitset || !same_key(&q->key, &from))
                    continue;

                if (count < nr_wake) {
                    wake_waiter(q);
                } else if (moved < nr_requeue) {
                    list_del(&q->node);
                    list_add_tail(&q->node, &requeue);
                    moved++;
                } else {
                    break;
                }

                count++;
            }

            while (!list_empty(&requeue)) {
                q = list_entry(requeue.next, struct futex_q, node);
                list_del(&q->node);
                q->key = to;
                list_add_tail(&q->node, &b->queue);
            }
        }

        if (second != first)
            lock_release(&second->lock);

        lock_release_irqrestore(&first->lock, flags);

        if (changed) return -EAGAIN;
        if (!fault) return count;
        if (get_user(value, uaddr)) return -EFAULT;
    }
}

// Changes *uaddr2 as described by `encoded`, wakes waiters of uaddr, and those
// of uaddr2 if its old value passes a comparison
static i64 futex_wake_op(u32* uaddr, u32* uaddr2, bool shared, int nr_wake, int nr_wake2, u32 encoded) {
    u32 op = (encoded >> 28) & 7;
    u32 cmp = (encoded >> 24) & 15;
    i32 oparg = (i32)(encoded << 8) >> 20;
    i32 cmparg = (i32)(encoded << 20) >> 20;
    u32 old, seen;

    if (encoded & (8U << 28))
        oparg = 1U << (oparg & 31);

    if (op > 4 || cmp > 5) return -ENOSYS;
    if ((u64)uaddr2 % sizeof(u32)) return -EINVAL;
    if (get_user(old, uaddr2)) return -EFAULT;

    for (;;) {
        u32 value = op == 0 ? (u32)oparg :
                    op == 1 ? old + oparg :
                    op == 2 ? old | oparg :
                    op == 3 ? old & ~oparg : old ^ oparg;

        if (cmpxchg_user(uaddr2, old, value, &seen)) return -EFAULT;
        if (seen == old) break;

        old = seen;
    }

    i32 value = old;
    bool passed = cmp == 0 ? value == cmparg :
                  cmp == 1 ? value != cmparg :
                  cmp == 2 ? value < cmparg :
                  cmp == 3 ? value <= cmparg :
                  cmp == 4 ? value > cmparg : value >= cmparg;

    i64 woken = futex_wake(uaddr, shared, nr_wake, FUTEX_BITSET_MATCH_ANY);

    if (woken >= 0 && passed) {
        i64 more = futex_wake(uaddr2, shared, nr_wake2, FUTEX_BITSET_MATCH_ANY);

        woken = more < 0 ? more : woken + more;
    }

    return woken;
}

// Locks with priority inheritance. The word has the id of the owner, and unlocking hands the
// lock over to who has waited longest. The owner does not get the priority of the waiters.

// Changes the word with the lock of its bucket held. False if it has another value by now, or
// is not there, which the next try finds out.
static bool change_locked(u32* uaddr, u32 from, u32 to) {
    u32 seen;

    pagefault_disable();
    int result = cmpxchg_user(uaddr, from, to, &seen);
    pagefault_enable();

    return !result && seen == from;
}

static struct futex_q* first_locker(struct futex_bucket* bucket, const struct futex_key* key, bool* more) {
    struct futex_q* found = NULL;
    struct futex_q* q;

    *more = false;

    list_for_each_entry(q, &bucket->queue, node) {
        if (q->bitset || !same_key(&q->key, key)) continue;

        if (found) {
            *more = true;
            break;
        }

        found = q;
    }

    return found;
}

// Makes sure that the word can be changed, without the lock of the bucket
static int touch_word(u32* uaddr, u32* value) {
    u32 seen;

    if (get_user(*value, uaddr) || cmpxchg_user(uaddr, *value, *value, &seen)) return -EFAULT;

    return 0;
}

static bool task_exists(u32 tid) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct task_struct* task = find_task_by_vpid(tid);
    bool exists = task && !(task->flags & PF_EXITING);

    lock_release_irqrestore(&tasklist_lock, flags);

    return exists;
}

static i64 futex_lock_pi(u32* uaddr, bool shared, u64 deadline, bool try) {
    struct futex_q q = { .task = current, .tid = pid_vnr(current->pid) };

    for (;;) {
        u32 value;
        u64 flags;
        bool more;
        int result = get_key(uaddr, shared, &q.key);

        if (!result)
            result = touch_word(uaddr, &value);

        if (result) return result;

        u32 owner = value & FUTEX_TID_MASK;

        if (owner == q.tid) return -EDEADLK;
        if (owner && try) return -EAGAIN;
        if (owner && !task_exists(owner)) return -ESRCH;

        struct futex_bucket* bucket = lock_bucket(&q.key, &flags);

        if (!owner) {
            u32 waiters = first_locker(bucket, &q.key, &more) ? FUTEX_WAITERS : 0;
            bool taken = change_locked(uaddr, value, q.tid | waiters | (value & FUTEX_OWNER_DIED));

            lock_release_irqrestore(&bucket->lock, flags);

            if (taken) return 0;
            continue;
        }

        // Tells the owner to come here when it unlocks
        if (!change_locked(uaddr, value, value | FUTEX_WAITERS)) {
            lock_release_irqrestore(&bucket->lock, flags);
            continue;
        }

        q.woken = false;
        list_add_tail(&q.node, &bucket->queue);
        lock_release_irqrestore(&bucket->lock, flags);

        return wait_until_woken(&q, deadline);
    }
}

// Gives the lock of the current task to the next one. `died` is FUTEX_OWNER_DIED or 0.
static i64 futex_hand_over(u32* uaddr, bool shared, u32 died) {
    for (;;) {
        struct futex_key key;
        u32 value;
        u64 flags;
        bool more;
        int result = get_key(uaddr, shared, &key);

        if (!result)
            result = touch_word(uaddr, &value);

        if (result) return result;
        if ((value & FUTEX_TID_MASK) != (u32)pid_vnr(current->pid)) return -EPERM;

        struct futex_bucket* bucket = lock_bucket(&key, &flags);
        struct futex_q* next = first_locker(bucket, &key, &more);
        bool done = change_locked(uaddr, value, (next ? next->tid : 0) | (more ? FUTEX_WAITERS : 0) | died);

        if (done && next)
            wake_waiter(next);

        lock_release_irqrestore(&bucket->lock, flags);

        if (done) return 0;
    }
}

i64 do_futex(u32* uaddr, int op, u32 val, u64 deadline, u32* uaddr2, u32 val2, u32 val3) {
    bool shared = !(op & FUTEX_PRIVATE_FLAG);

    switch (op & FUTEX_CMD_MASK) {
    case FUTEX_WAIT:
        return futex_wait(uaddr, shared, val, deadline, FUTEX_BITSET_MATCH_ANY);
    case FUTEX_WAIT_BITSET:
        return futex_wait(uaddr, shared, val, deadline, val3);
    case FUTEX_WAKE:
        return futex_wake(uaddr, shared, val, FUTEX_BITSET_MATCH_ANY);
    case FUTEX_WAKE_BITSET:
        return futex_wake(uaddr, shared, val, val3);
    case FUTEX_REQUEUE:
        return futex_requeue(uaddr, uaddr2, shared, val, val2, NULL);
    case FUTEX_CMP_REQUEUE:
        return futex_requeue(uaddr, uaddr2, shared, val, val2, &val3);
    case FUTEX_WAKE_OP:
        return futex_wake_op(uaddr, uaddr2, shared, val, val2, val3);
    case FUTEX_LOCK_PI:
    case FUTEX_LOCK_PI2:
        return futex_lock_pi(uaddr, shared, deadline, false);
    case FUTEX_TRYLOCK_PI:
        return futex_lock_pi(uaddr, shared, 0, true);
    case FUTEX_UNLOCK_PI:
        return futex_hand_over(uaddr, shared, 0);
    default:
        return -ENOSYS;
    }
}

// Marks a lock whose owner died, and wakes one waiter to deal with it
static void robust_futex_death(u32* uaddr) {
    u32 value, seen;

    if ((u64)uaddr % sizeof(u32) || get_user(value, uaddr)) return;

    while ((value & FUTEX_TID_MASK) == (u32)pid_vnr(current->pid)) {
        if (cmpxchg_user(uaddr, value, (value & FUTEX_WAITERS) | FUTEX_OWNER_DIED, &seen)) return;

        if (seen == value) {
            if (value & FUTEX_WAITERS)
                futex_wake(uaddr, true, 1, FUTEX_BITSET_MATCH_ANY);
            return;
        }

        value = seen;
    }
}

static void robust_entry(u64 entry, i64 offset) {
    // Bit 0 marks locks with priority inheritance
    if (entry & 1)
        futex_hand_over((u32*)((entry & ~1ULL) + offset), true, FUTEX_OWNER_DIED);
    else if (entry)
        robust_futex_death((u32*)(entry + offset));
}

// The program that ends does not have to be in a system call of its own kind
static bool read_words(void* to, const void* user, int count, bool ia32) {
    u64* out = to;

    if (!ia32) return copy_from_user(out, user, count * sizeof(*out));

    for (int i = 0; i < count; i++) {
        u32 value;

        if (get_user(value, (const u32*)user + i)) return true;

        out[i] = value;
    }

    return false;
}

// The list is kept in user memory, so expect anything
void exit_robust_list(struct task_struct* task) {
    struct robust_list_head* user = task->robust_list;
    struct robust_list_head head;
    bool ia32 = task->ia32_robust_list;

    if (!user || !task->mm || read_words(&head, user, 3, ia32)) return;

    task->robust_list = NULL;

    u64 entry = head.next;

    for (int i = 0; i < ROBUST_LIST_LIMIT && (entry & ~1ULL) != (u64)user; i++) {
        u64 next;
        bool failed = read_words(&next, (void*)(entry & ~1ULL), 1, ia32);

        if (entry != head.list_op_pending)
            robust_entry(entry, ia32 ? (i32)head.futex_offset : head.futex_offset);

        if (failed) return;

        entry = next;
        cond_resched();
    }

    robust_entry(head.list_op_pending, ia32 ? (i32)head.futex_offset : head.futex_offset);
}
