#include <nucleus/kernel.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/io.h>
#include <nucleus/proc/sched.h>
#include <nucleus/proc/softirq.h>
#include <nucleus/smp/smp.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include "internal.h"

// Each CPU has a runqueue sorted by virtual runtime: CPU time weighted by the
// nice value. The task with the least runs next, for at least a time slice if
// others wait. The kernel itself is not preemptible: a task gives up the CPU
// only when it sleeps, calls cond_resched() or returns to user mode.

#define WAKEUP_GRAN_NS   1000000ULL
#define SLEEPER_BONUS_NS 6000000ULL
#define NICE_0_WEIGHT    1024
#define LOAD_TICKS       (5 * TIMER_HZ)

// CPU time share by nice value; each step is about 25%
static const u32 nice_weight[40] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
    9548, 7620, 6100, 4904, 3906, 3121, 2501, 1991, 1586, 1277,
    1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
    110, 87, 70, 56, 45, 36, 29, 23, 18, 15,
};

struct rq {
    spinlock_t lock;
    struct list_head queue;     // runnable tasks, except the current one
    u32 nr_queued;
    struct task_struct* curr;
    struct task_struct* idle;
    u64 min_vruntime;
};

static struct rq runqueues[SMP_MAX_CPUS];
static bool running = false;

struct cpu_stat cpu_stats[SMP_MAX_CPUS];
u64 load_averages[3];

static struct rq* this_rq(void) {
    return &runqueues[smp_cpu_id()];
}

bool sched_running(void) {
    return __atomic_load_n(&running, __ATOMIC_ACQUIRE);
}

bool need_resched(void) {
    return __atomic_load_n(&smp_this_cpu()->need_resched, __ATOMIC_ACQUIRE);
}

static void resched_cpu(u32 cpu) {
    __atomic_store_n(&smp_get_cpu(cpu)->need_resched, true, __ATOMIC_SEQ_CST);
    smp_kick(cpu);
}

static u64 weighted(struct task_struct* task, u64 delta) {
    return delta * NICE_0_WEIGHT / nice_weight[task->nice - NICE_MIN];
}

static void update_curr(struct rq* rq) {
    struct task_struct* curr = rq->curr;
    u64 now = ktime_get_ns();
    u64 delta = now > curr->exec_start ? now - curr->exec_start : 0;

    curr->exec_start = now;

    if (curr == rq->idle) return;

    curr->sum_exec_runtime += delta;
    curr->vruntime += weighted(curr, delta);

    u64 min = curr->vruntime;

    if (!list_empty(&rq->queue)) {
        struct task_struct* first = list_entry(rq->queue.next, struct task_struct, run_node);

        if (first->vruntime < min)
            min = first->vruntime;
    }

    if (min > rq->min_vruntime)
        rq->min_vruntime = min;
}

static void enqueue(struct rq* rq, struct task_struct* task) {
    struct list_head* pos = rq->queue.prev;

    while (pos != &rq->queue && list_entry(pos, struct task_struct, run_node)->vruntime > task->vruntime)
        pos = pos->prev;

    list_add(&task->run_node, pos);
    rq->nr_queued++;
}

static void dequeue(struct rq* rq, struct task_struct* task) {
    list_del(&task->run_node);
    rq->nr_queued--;
}

static bool cpu_allowed(struct task_struct* task, u32 cpu) {
    return task->cpus_mask & (1ULL << cpu);
}

static bool cpu_usable(u32 cpu) {
    cpu_t* c = smp_get_cpu(cpu);

    return c && runqueues[cpu].idle && __atomic_load_n(&c->online, __ATOMIC_ACQUIRE);
}

static u32 rq_load(u32 cpu) {
    struct rq* rq = &runqueues[cpu];

    return __atomic_load_n(&rq->nr_queued, __ATOMIC_RELAXED) +
           (__atomic_load_n(&rq->curr, __ATOMIC_RELAXED) != rq->idle);
}

// The CPU the task ran on if it is free, or else the one with the least load
static u32 select_cpu(struct task_struct* task) {
    u32 best = task->cpu;
    u32 best_load = cpu_allowed(task, best) && cpu_usable(best) ? rq_load(best) : ~0U;

    for (u32 cpu = 0; cpu < smp_cpu_count() && best_load; cpu++) {
        if (!cpu_allowed(task, cpu) || !cpu_usable(cpu))
            continue;

        u32 load = rq_load(cpu);

        if (load < best_load) {
            best = cpu;
            best_load = load;
        }
    }

    return best;
}

// Virtual time differs between CPUs, so a task keeps its distance to the minimum.
// If it only kept the time it is ahead, waking up on another CPU would always pay.
static void move_vruntime(struct task_struct* task, struct rq* from, struct rq* to) {
    i64 distance = task->vruntime - __atomic_load_n(&from->min_vruntime, __ATOMIC_RELAXED);

    if (distance < -(i64)SLEEPER_BONUS_NS)
        distance = -(i64)SLEEPER_BONUS_NS;

    task->vruntime = to->min_vruntime + distance;
}

// Puts a task that is on no runqueue on one. Called with its pi_lock held.
static void activate(struct task_struct* task, bool fresh) {
    u32 cpu = select_cpu(task);
    struct rq* rq = &runqueues[cpu];

    lock_acquire(&rq->lock);
    update_curr(rq);

    if (cpu != task->cpu)
        move_vruntime(task, &runqueues[task->cpu], rq);

    // A task that slept must not be able to use up all the time it missed. A new
    // one waits for a time slice, or creating many could keep others from running.
    u64 floor = fresh ? rq->min_vruntime + weighted(task, SLICE_NS) : rq->min_vruntime - SLEEPER_BONUS_NS;

    if (task->vruntime < floor)
        task->vruntime = floor;

    task->cpu = cpu;
    task->on_rq = true;
    enqueue(rq, task);

    bool preempt = rq->curr == rq->idle || task->vruntime + WAKEUP_GRAN_NS < rq->curr->vruntime;

    lock_release(&rq->lock);

    if (preempt)
        resched_cpu(cpu);
}

bool try_to_wake_up(struct task_struct* task, u32 states) {
    u64 flags = lock_acquire_irqsave(&task->pi_lock);
    bool woken = false;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (task->state & states) {
        struct rq* rq = &runqueues[task->cpu];

        // Not switched away yet: it only has to stay
        if (__atomic_load_n(&task->on_rq, __ATOMIC_ACQUIRE)) {
            lock_acquire(&rq->lock);

            if (task->on_rq) {
                task->state = TASK_RUNNING;
                woken = true;
            }

            lock_release(&rq->lock);
        }

        if (!woken) {
            // Its stack may still be in use by the switch on another CPU
            while (__atomic_load_n(&task->on_cpu, __ATOMIC_ACQUIRE))
                cpu_pause();

            task->state = TASK_RUNNING;
            activate(task, false);
            woken = true;
        }
    }

    lock_release_irqrestore(&task->pi_lock, flags);

    return woken;
}

void wake_up_process(struct task_struct* task) {
    try_to_wake_up(task, TASK_NORMAL);
}

void wake_up_new_task(struct task_struct* task) {
    u64 flags = lock_acquire_irqsave(&task->pi_lock);

    task->state = TASK_RUNNING;
    activate(task, true);
    lock_release_irqrestore(&task->pi_lock, flags);
}

// Makes a task that runs in user mode on another CPU enter the kernel
void kick_process(struct task_struct* task) {
    if (__atomic_load_n(&task->on_cpu, __ATOMIC_ACQUIRE))
        smp_kick(task->cpu);
}

static bool signal_wakes(struct task_struct* task) {
    if (!signal_pending(task)) return false;
    if (task->state & TASK_INTERRUPTIBLE) return true;

    return (task->state & TASK_WAKEKILL) && fatal_signal_pending(task);
}

void schedule(void) {
    u64 flags;

    __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) :: "memory");

    struct rq* rq = this_rq();
    struct task_struct* prev = current;

    lock_acquire(&rq->lock);
    smp_this_cpu()->need_resched = false;
    update_curr(rq);

    bool voluntary = false;

    if (prev->state != TASK_RUNNING && prev != rq->idle) {
        if (signal_wakes(prev)) {
            prev->state = TASK_RUNNING;
        } else {
            voluntary = true;
            __atomic_store_n(&prev->on_rq, false, __ATOMIC_RELEASE);
        }
    }

    if (prev != rq->idle && prev->on_rq) {
        // After sched_setaffinity() the task may have to leave this CPU.
        // schedule_tail() moves it once its stack is free.
        if (cpu_allowed(prev, prev->cpu))
            enqueue(rq, prev);
        else
            prev->on_rq = false;
    }

    struct task_struct* next = rq->idle;

    if (!list_empty(&rq->queue)) {
        next = list_entry(rq->queue.next, struct task_struct, run_node);
        dequeue(rq, next);
    }

    next->exec_start = next->slice_start = ktime_get_ns();

    if (next == prev) {
        lock_release(&rq->lock);
    } else {
        if (voluntary)
            prev->nvcsw++;
        else
            prev->nivcsw++;

        cpu_stats[smp_cpu_id()].switches++;
        next->on_cpu = true;
        __atomic_store_n(&rq->curr, next, __ATOMIC_RELAXED);

        // schedule_tail() releases the lock on the other side
        arch_switch_to(prev, next);
    }

    __asm__ volatile("pushq %0\n\tpopfq" :: "r"(flags) : "memory", "cc");
}

// Runs first after a switch, on the stack of the new task
void schedule_tail(struct task_struct* prev) {
    struct rq* rq = this_rq();
    bool dead = prev->state == TASK_DEAD;
    bool migrate = prev->state == TASK_RUNNING && !prev->on_rq && !(prev->flags & PF_IDLE);

    // After this, prev can run on another CPU
    __atomic_store_n(&prev->on_cpu, false, __ATOMIC_RELEASE);
    lock_release(&rq->lock);

    if (dead) {
        put_task_struct(prev);
    } else if (migrate) {
        lock_acquire(&prev->pi_lock);
        activate(prev, false);
        lock_release(&prev->pi_lock);
    }
}

struct sleep_timer {
    struct timer_list timer;
    struct task_struct* task;
};

static void timeout_expired(struct timer_list* timer) {
    wake_up_process(container_of(timer, struct sleep_timer, timer)->task);
}

// Sleeps in the state set by the caller. Returns the ticks that were left.
u64 schedule_timeout(u64 ticks) {
    if (ticks == SCHEDULE_FOREVER) {
        schedule();
        return ticks;
    }

    struct sleep_timer sleep;
    u64 expires = timer_ticks() + ticks;

    sleep.task = current;
    timer_setup(&sleep.timer, timeout_expired);
    mod_timer(&sleep.timer, expires);
    schedule();
    del_timer_sync(&sleep.timer);

    u64 now = timer_ticks();

    return now < expires ? expires - now : 0;
}

void cond_resched(void) {
    if (need_resched() && !(current->flags & PF_IDLE))
        schedule();
}

// Lets the other tasks of this CPU go first. It costs a time slice at most: the
// virtual time of one with a high nice value can be seconds ahead.
void yield(void) {
    u64 flags = lock_acquire_irqsave(&this_rq()->lock);
    struct rq* rq = this_rq();

    update_curr(rq);

    if (!list_empty(&rq->queue)) {
        struct task_struct* last = list_entry(rq->queue.prev, struct task_struct, run_node);

        u64 limit = current->vruntime + weighted(current, SLICE_NS);

        if (current->vruntime <= last->vruntime)
            current->vruntime = last->vruntime < limit ? last->vruntime + 1 : limit;
    }

    lock_release_irqrestore(&rq->lock, flags);
    schedule();
}

u32 nr_running(void) {
    u32 count = 0;

    for (usize cpu = 0; cpu < smp_cpu_count(); cpu++) {
        struct rq* rq = &runqueues[cpu];
        struct task_struct* curr = __atomic_load_n(&rq->curr, __ATOMIC_RELAXED);

        count += __atomic_load_n(&rq->nr_queued, __ATOMIC_RELAXED) + (curr && curr != rq->idle);
    }

    return count;
}

// Each average moves towards the current number by the part of its time that
// has passed: e^(-5s/1min) and so on, as a fraction of 2048
static void update_load(void) {
    static const u32 decay[3] = { 1884, 2014, 2037 };
    struct task_struct* p;
    struct task_struct* t;
    u64 active = nr_running();

    lock_acquire(&tasklist_lock);

    for_each_process(p) {
        for_each_thread(p, t) {
            // Kernel threads sleep like this without having work
            if ((t->state & TASK_UNINTERRUPTIBLE) && !(t->flags & PF_KTHREAD))
                active++;
        }
    }

    lock_release(&tasklist_lock);

    active <<= LOAD_SHIFT;

    for (int i = 0; i < 3; i++) {
        u64 sum = load_averages[i] * decay[i] + active * ((1 << LOAD_SHIFT) - decay[i]);

        // Round up while it grows, or it would never get there
        if (active >= load_averages[i])
            sum += (1 << LOAD_SHIFT) - 1;

        load_averages[i] = sum >> LOAD_SHIFT;
    }
}

void scheduler_tick(bool user) {
    struct rq* rq = this_rq();
    struct cpu_stat* stat = &cpu_stats[smp_cpu_id()];

    stat->ticks++;

    if (!smp_cpu_id() && running && !(stat->ticks % LOAD_TICKS))
        update_load();

    if (!rq->idle) return;

    struct task_struct* curr = current;

    if (curr == rq->idle)
        stat->idle++;
    else if (!user)
        stat->system++;
    else if (curr->nice > 0)
        stat->nice++;
    else
        stat->user++;

    if (curr != rq->idle)
        account_tick(curr, user);

    lock_acquire(&rq->lock);
    update_curr(rq);

    if (curr != rq->idle && !list_empty(&rq->queue)) {
        struct task_struct* first = list_entry(rq->queue.next, struct task_struct, run_node);

        if (curr->exec_start - curr->slice_start >= SLICE_NS && first->vruntime < curr->vruntime)
            smp_this_cpu()->need_resched = true;
    }

    lock_release(&rq->lock);
}

// Takes a waiting task from another CPU
static bool steal_task(void) {
    u32 self = smp_cpu_id();
    struct rq* to = &runqueues[self];

    for (u32 cpu = 0; cpu < smp_cpu_count(); cpu++) {
        struct rq* from = &runqueues[cpu];

        if (cpu == self || !__atomic_load_n(&from->nr_queued, __ATOMIC_RELAXED))
            continue;

        struct task_struct* task;
        struct task_struct* found = NULL;

        // In a fixed order, so that two CPUs cannot wait for each other
        lock_acquire(cpu < self ? &from->lock : &to->lock);
        lock_acquire(cpu < self ? &to->lock : &from->lock);

        list_for_each_entry(task, &from->queue, run_node) {
            if (cpu_allowed(task, self) && !task->on_cpu) {
                found = task;
                break;
            }
        }

        if (found) {
            dequeue(from, found);
            move_vruntime(found, from, to);
            found->cpu = self;
            enqueue(to, found);
        }

        lock_release(&from->lock);
        lock_release(&to->lock);

        if (found) return true;
    }

    return false;
}

// One round of the idle loop, called with interrupts disabled
void sched_idle(void) {
    if (need_resched() || steal_task()) {
        io_enable_interrupts();
        schedule();
        return;
    }

    cpu_sti_hlt();
}

static void init_idle(struct task_struct* task, u32 cpu) {
    struct rq* rq = &runqueues[cpu];

    lock_init(&rq->lock);
    INIT_LIST_HEAD(&rq->queue);
    rq->curr = task;
    rq->min_vruntime = SLEEPER_BONUS_NS;
    task->cpu = cpu;
    task->on_cpu = true;
    task->cpus_mask = 1ULL << cpu;
    __atomic_store_n(&rq->idle, task, __ATOMIC_RELEASE);
}

void sched_init(void) {
    init_idle(&init_task, 0);
    fork_init();
    softirq_prepare();
    __atomic_store_n(&running, true, __ATOMIC_RELEASE);
    pr_notice("sched: ready\n");
}

// Allocates the idle task of another CPU before it starts
bool sched_init_cpu(struct cpu* cpu) {
    if (cpu->idle) return true;

    struct task_struct* task = alloc_idle_task(cpu->id);
    if (!task) return false;

    cpu->current_task = task;
    cpu->idle = task;

    return true;
}

// Called by the new CPU itself, which can then receive tasks
void sched_start_cpu(void) {
    cpu_t* cpu = smp_this_cpu();

    init_idle(cpu->idle, cpu->id);
}

int sched_setaffinity(struct task_struct* task, u64 mask) {
    u64 usable = 0;

    for (u32 cpu = 0; cpu < smp_cpu_count(); cpu++) {
        if (cpu_usable(cpu))
            usable |= 1ULL << cpu;
    }

    if (!(mask & usable)) return -EINVAL;

    u64 flags = lock_acquire_irqsave(&task->pi_lock);
    struct rq* rq;

    // A queued task can be stolen until its runqueue is locked
    for (;;) {
        rq = &runqueues[__atomic_load_n(&task->cpu, __ATOMIC_ACQUIRE)];
        lock_acquire(&rq->lock);

        if (rq == &runqueues[task->cpu]) break;

        lock_release(&rq->lock);
    }

    task->cpus_mask = mask;

    bool misplaced = !cpu_allowed(task, task->cpu);
    bool queued = misplaced && task->on_rq && rq->curr != task && task->state == TASK_RUNNING &&
                  !list_empty(&task->run_node);

    if (queued) {
        dequeue(rq, task);
        task->on_rq = false;
    }

    lock_release(&rq->lock);

    if (queued)
        activate(task, false);
    else if (misplaced && task->on_cpu)
        resched_cpu(task->cpu);

    lock_release_irqrestore(&task->pi_lock, flags);

    // Move away at once if this CPU is no longer allowed
    if (task == current && misplaced)
        schedule();

    return 0;
}

void set_user_nice(struct task_struct* task, int nice) {
    task->nice = nice < NICE_MIN ? NICE_MIN : nice > NICE_MAX ? NICE_MAX : nice;
}
