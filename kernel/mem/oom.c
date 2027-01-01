#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/smp/panic.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>
#include "internal.h"

// How long a killed process may take to give its memory back
#define OOM_PATIENCE_MS 1000
#define OOM_NEVER (-1000)

static u64 last_kill; // protected by tasklist_lock

// The first thread may have ended before the others
static struct mm_struct* process_mm(struct task_struct* process) {
    struct task_struct* t;

    for_each_thread(process, t) {
        if (t->mm)
            return t->mm;
    }

    return NULL;
}

// Called without locks when a page fault finds no free memory. Kills the largest
// process, except init, and waits a moment. Returns whether to try again; if not,
// the caller itself has to die.
bool out_of_memory(void) {
    struct task_struct* p;
    struct task_struct* victim = NULL;
    i64 most = 0;
    u64 largest = 0;
    bool dying = false;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool patient = timer_ticks() - last_kill < OOM_PATIENCE_MS;

    for_each_process(p) {
        struct mm_struct* mm = process_mm(p);

        if (!mm || (p->signal->flags & SIGNAL_UNKILLABLE)) continue;

        if (p->signal->flags & SIGNAL_GROUP_EXIT) {
            dying = true;
            continue;
        }

        int adjust = p->signal->oom_score_adj;

        if (adjust == OOM_NEVER) continue;

        // The adjustment is in thousandths of the memory
        i64 size = vmm_get_resident(mm->pgd);
        i64 points = size + adjust * (i64)(pmm_get_total_memory() / PAGE_SIZE / 1000);

        if (!victim || points > most) {
            victim = p;
            most = points;
            largest = size;
        }
    }

    if (current->signal->flags & SIGNAL_GROUP_EXIT) {
        lock_release_irqrestore(&tasklist_lock, flags);
        return false;
    }

    // The memory of the previous victim may be enough
    if (!dying || !patient) {
        if (!victim)
            kernel_panic("out of memory and no killable processes");

        struct mm_struct* mm = process_mm(victim);

        pr_crit("mm: out of memory: killing %s[%d], %llu KB\n", victim->comm, victim->pid,
                largest * PAGE_SIZE / 1024);

        // Its memory is only freed when nobody else uses it
        for_each_process(p) {
            if (process_mm(p) == mm)
                send_sig_info(SIGKILL, NULL, p, true);
        }

        last_kill = timer_ticks();
    }

    bool killed = current->signal->flags & SIGNAL_GROUP_EXIT;

    lock_release_irqrestore(&tasklist_lock, flags);

    if (killed) return false;

    timer_sleep_ms(10);
    return true;
}
