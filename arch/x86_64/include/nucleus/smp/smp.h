#ifndef _SMP_H
#define _SMP_H

#include <nucleus/kernel.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/util/spinlock.h>

#define SMP_MAX_CPUS 64
#define SMP_STACK_SIZE 65536

typedef void (*smp_fn_t)(void* arg);

struct task_struct;

typedef struct cpu {
    // Used from assembly: see CPU_* in <nucleus/proc/sched.h>
    struct cpu* self;
    u64 kernel_sp;                  // stack for the next SYSCALL
    u64 user_sp;
    struct task_struct* current_task;

    usize id;
    struct task_struct* idle;
    address_space_t* active_space;  // user address space in CR3, or NULL
    bool need_resched;
    u32 lapic_id;
    u32 processor_id;

    bool online;
    bool ready;
    bool started;
    bool stop_requested;
    bool tlb_pending;

    smp_fn_t work_fn;
    void* work_arg;
    spinlock_t work_lock;

    smp_fn_t call_fn;
    void* call_arg;
    u32 call_state;
    u64 call_done;

    u64 lapic_ticks_per_ms;
    u8* kernel_stack;
    u8* ist_stacks[IST_COUNT];
    u64 gdt[GDT_ENTRIES] __attribute__((aligned(16)));
    tss_t tss;
    struct limine_mp_info* boot_info;
} cpu_t;

void smp_init_bsp(void);
void smp_init(void);
bool smp_boot_cpus_released(void);
void smp_set_setup_hook(void (*hook)(void));

usize smp_cpu_count(void);
usize smp_online_count(void);
cpu_t* smp_get_cpu(usize id);
cpu_t* smp_this_cpu(void);
usize smp_cpu_id(void);

bool smp_start_cpu(usize id, smp_fn_t entry, void* arg);
usize smp_start_all(smp_fn_t entry, void* arg);
bool smp_run(usize id, smp_fn_t fn, void* arg);
bool smp_call(usize id, smp_fn_t fn, void* arg, bool wait);
void smp_call_others(smp_fn_t fn, void* arg, bool wait);

void smp_kick(usize id);

// What a CPU does when no task can run
__attribute__((noreturn)) void smp_idle_loop(void);

void smp_stop_cpu(usize id);
void smp_stop_others(void);

// Flushes kernel addresses on all CPUs, or user addresses on the CPUs that use
// `space`
void smp_tlb_flush(address_space_t* space, u64 address, usize pages);
void smp_handle_nmi(void);

#endif // _SMP_H