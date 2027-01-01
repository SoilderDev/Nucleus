#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/arch/arch.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/idt.h>
#include <nucleus/arch/isr.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/irq/irq.h>
#include <nucleus/irq/apic.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/pit.h>
#include <nucleus/time/timer.h>
#include <nucleus/proc/sched.h>
#include <nucleus/smp/smp.h>

_Static_assert(__builtin_offsetof(cpu_t, kernel_sp) == CPU_KERNEL_SP, "bad CPU_KERNEL_SP");
_Static_assert(__builtin_offsetof(cpu_t, user_sp) == CPU_USER_SP, "bad CPU_USER_SP");
_Static_assert(__builtin_offsetof(cpu_t, current_task) == CPU_CURRENT, "bad CPU_CURRENT");

#define TLB_FULL_FLUSH 32
#define START_TIMEOUT_MS 1000
#define STOP_SPINS 10000000

extern void smp_switch_stack(u64 top, void (*fn)(cpu_t*), cpu_t* cpu);

static cpu_t cpus[SMP_MAX_CPUS];
static usize cpu_total = 1;
static usize online_total = 1;
static void (*setup_hook)(void) = NULL;
static u8 bsp_ist[IST_COUNT][IST_STACK_SIZE] __attribute__((aligned(16)));

static spinlock_t start_lock = SPINLOCK_INIT;
static spinlock_t tlb_lock = SPINLOCK_INIT;
static u64 tlb_address = 0;
static usize tlb_pages = 0;

static inline bool cpu_online(cpu_t* cpu) {
    return __atomic_load_n(&cpu->online, __ATOMIC_SEQ_CST);
}

usize smp_cpu_count(void) {
    return cpu_total;
}

usize smp_online_count(void) {
    return __atomic_load_n(&online_total, __ATOMIC_SEQ_CST);
}

cpu_t* smp_get_cpu(usize id) {
    return id < cpu_total ? &cpus[id] : NULL;
}

cpu_t* smp_this_cpu(void) {
    cpu_t* cpu;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

usize smp_cpu_id(void) {
    return smp_this_cpu()->id;
}

void smp_set_setup_hook(void (*hook)(void)) {
    setup_hook = hook;
}

static void flush_local(u64 address, usize pages) {
    if (pages > TLB_FULL_FLUSH) {
        vmm_set_cr3(vmm_get_cr3());
        return;
    }

    for (usize i = 0; i < pages; i++)
        vmm_invlpg((void*)(address + (u64)i * PAGE_SIZE));
}

// Whether a CPU can have entries of an address space in its TLB. Switching
// address spaces flushes them.
static bool uses_space(cpu_t* cpu, address_space_t* space) {
    if (space == vmm_get_kernel_space()) return true;

    return __atomic_load_n(&cpu->active_space, __ATOMIC_SEQ_CST) == space;
}

void smp_tlb_flush(address_space_t* space, u64 address, usize pages) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    // The task cannot move to another CPU meanwhile: the kernel is not
    // preemptible
    if (uses_space(smp_this_cpu(), space))
        flush_local(address, pages);

    if (smp_online_count() <= 1) return;

    u64 flags = lock_acquire_irqsave(&tlb_lock);
    cpu_t* self = smp_this_cpu();

    tlb_address = address;
    tlb_pages = pages;

    for (usize i = 0; i < cpu_total; i++) {
        if (&cpus[i] == self || !cpu_online(&cpus[i]) || !uses_space(&cpus[i], space))
            continue;

        __atomic_store_n(&cpus[i].tlb_pending, true, __ATOMIC_SEQ_CST);
        lapic_send_nmi(cpus[i].lapic_id);
    }

    for (usize i = 0; i < cpu_total; i++) {
        while (__atomic_load_n(&cpus[i].tlb_pending, __ATOMIC_SEQ_CST) && cpu_online(&cpus[i]))
            cpu_pause();
    }

    lock_release_irqrestore(&tlb_lock, flags);
}

void smp_handle_nmi(void) {
    if (smp_online_count() <= 1 && cpu_total <= 1) return;

    u32 id = lapic_id();
    cpu_t* cpu = NULL;

    for (usize i = 0; i < cpu_total; i++) {
        if (cpus[i].lapic_id == id) {
            cpu = &cpus[i];
            break;
        }
    }

    if (!cpu) return;

    if (__atomic_load_n(&cpu->stop_requested, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&cpu->online, false, __ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&online_total, 1, __ATOMIC_SEQ_CST);
        cpu_halt_forever();
    }

    if (__atomic_load_n(&cpu->tlb_pending, __ATOMIC_SEQ_CST)) {
        flush_local(tlb_address, tlb_pages);
        __atomic_store_n(&cpu->tlb_pending, false, __ATOMIC_SEQ_CST);
    }
}

static void ipi_handler(interrupt_frame_t* frame, void* ctx) {
    (void)frame;
    (void)ctx;

    cpu_t* cpu = smp_this_cpu();

    if (__atomic_load_n(&cpu->call_state, __ATOMIC_ACQUIRE) != 2) return;

    cpu->call_fn(cpu->call_arg);

    __atomic_add_fetch(&cpu->call_done, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->call_state, 0, __ATOMIC_RELEASE);
}

void smp_init_bsp(void) {
    cpus[0].self = &cpus[0];
    cpus[0].online = true;
    cpus[0].ready = true;
    cpus[0].current_task = &init_task;
    cpus[0].idle = &init_task;

    for (int i = 0; i < IST_COUNT; i++)
        cpus[0].ist_stacks[i] = bsp_ist[i];

    gdt_init_cpu(&cpus[0]);
}

void smp_init(void) {
    if (!irq_uses_apic()) return;

    isr_register(VECTOR_IPI, ipi_handler, NULL);
    cpus[0].lapic_id = lapic_id();

    if (!mp_info) return;

    for (u64 i = 0; i < mp_info->cpu_count; i++) {
        struct limine_mp_info* info = mp_info->cpus[i];

        if (info->lapic_id == cpus[0].lapic_id) {
            cpus[0].processor_id = info->processor_id;
            continue;
        }

        if (cpu_total >= SMP_MAX_CPUS)
            continue;

        cpu_t* cpu = &cpus[cpu_total];
        cpu->self = cpu;
        cpu->id = cpu_total;
        cpu->lapic_id = info->lapic_id;
        cpu->processor_id = info->processor_id;
        cpu->boot_info = info;
        cpu_total++;
    }

    pr_info("smp: %llu cpus found\n", (u64)cpu_total);
}

// True once no CPU is still parked in the bootloader's memory
bool smp_boot_cpus_released(void) {
    return !mp_info || mp_info->cpu_count <= smp_online_count();
}

__attribute__((noreturn)) void smp_idle_loop(void) {
    cpu_t* cpu = smp_this_cpu();

    for (;;) {
        io_disable_interrupts();

        smp_fn_t fn = __atomic_load_n(&cpu->work_fn, __ATOMIC_ACQUIRE);

        if (!fn) {
            sched_idle();
            continue;
        }

        io_enable_interrupts();
        fn(cpu->work_arg);
        __atomic_store_n(&cpu->work_fn, NULL, __ATOMIC_RELEASE);
    }
}

static void ap_main(cpu_t* cpu) {
    gdt_init_cpu(cpu);
    idt_load();
    vmm_init_pat();
    arch_init_cpu();

    __atomic_add_fetch(&online_total, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&cpu->online, true, __ATOMIC_SEQ_CST);
    vmm_switch_space(vmm_get_kernel_space());

    irq_init_cpu();
    sched_start_cpu();
    timer_init_cpu();

    if (setup_hook)
        setup_hook();

    __atomic_store_n(&cpu->ready, true, __ATOMIC_RELEASE);

    smp_idle_loop();
}

static void ap_entry(struct limine_mp_info* info) {
    cpu_t* cpu = (cpu_t*)info->extra_argument;

    vmm_switch_space(vmm_get_kernel_space());
    smp_switch_stack((u64)cpu->kernel_stack + SMP_STACK_SIZE, ap_main, cpu);
}

static bool cpu_alloc_stacks(cpu_t* cpu) {
    cpu->kernel_stack = vmalloc(SMP_STACK_SIZE);
    bool ok = cpu->kernel_stack != NULL;

    for (int i = 0; i < IST_COUNT; i++) {
        cpu->ist_stacks[i] = vmalloc(IST_STACK_SIZE);
        ok = ok && cpu->ist_stacks[i];
    }

    if (ok) return true;

    vfree(cpu->kernel_stack);
    cpu->kernel_stack = NULL;

    for (int i = 0; i < IST_COUNT; i++) {
        vfree(cpu->ist_stacks[i]);
        cpu->ist_stacks[i] = NULL;
    }

    return false;
}

bool smp_start_cpu(usize id, smp_fn_t entry, void* arg) {
    if (!id || id >= cpu_total) return false;
    if (!lock_try_acquire(&start_lock)) return false;

    cpu_t* cpu = &cpus[id];
    bool started = false;

    bool launched = cpu->kernel_stack != NULL;

    if (!launched && sched_init_cpu(cpu) && cpu_alloc_stacks(cpu)) {
        cpu->boot_info->extra_argument = (u64)cpu;
        __atomic_store_n(&cpu->boot_info->goto_address, ap_entry, __ATOMIC_SEQ_CST);
        launched = true;
    }

    // After a timeout the CPU may still arrive, so a retry waits for it again
    if (launched && !cpu->started) {
        for (int ms = 0; ms < START_TIMEOUT_MS && !started; ms++) {
            pit_wait_us(1000);
            started = __atomic_load_n(&cpu->ready, __ATOMIC_ACQUIRE);
        }

        if (!started)
            pr_err("smp: cpu %llu did not start\n", (u64)id);
        else
            pr_debug("smp: cpu %llu runs, apic id %u\n", (u64)id, cpu->lapic_id);

        cpu->started = started;
    }

    lock_release(&start_lock);

    return started && (!entry || smp_run(id, entry, arg));
}

usize smp_start_all(smp_fn_t entry, void* arg) {
    usize started = 0;

    for (usize i = 1; i < cpu_total; i++) {
        if (smp_start_cpu(i, entry, arg))
            started++;
    }

    return started;
}

struct thread_work {
    smp_fn_t fn;
    void* arg;
};

static int work_thread(void* data) {
    struct thread_work work = *(struct thread_work*)data;

    kfree(data);
    work.fn(work.arg);
    do_exit(0);
}

static bool run_in_thread(usize id, smp_fn_t fn, void* arg) {
    struct thread_work* work = kmalloc(sizeof(*work));
    if (!work) return false;

    work->fn = fn;
    work->arg = arg;

    if (kernel_thread(work_thread, work, "smp_run", id) >= 0) return true;

    kfree(work);
    return false;
}

bool smp_run(usize id, smp_fn_t fn, void* arg) {
    if (!id || id >= cpu_total || !fn) return false;

    cpu_t* cpu = &cpus[id];

    if (!cpu_online(cpu) || !__atomic_load_n(&cpu->ready, __ATOMIC_ACQUIRE)) return false;

    // The idle loop only gets its turn when the CPU has nothing else to do, so
    // use a kernel thread as soon as there are tasks
    if (sched_running()) return run_in_thread(id, fn, arg);

    bool accepted = false;
    u64 flags = lock_acquire_irqsave(&cpu->work_lock);

    if (!__atomic_load_n(&cpu->work_fn, __ATOMIC_ACQUIRE)) {
        cpu->work_arg = arg;
        __atomic_store_n(&cpu->work_fn, fn, __ATOMIC_RELEASE);
        accepted = true;
    }

    lock_release_irqrestore(&cpu->work_lock, flags);

    if (accepted)
        lapic_send_ipi(cpu->lapic_id, VECTOR_IPI);

    return accepted;
}

// Wakes a halted CPU so that it checks its wait condition again
void smp_kick(usize id) {
    if (id >= cpu_total || id == smp_cpu_id() || !irq_uses_apic()) return;

    if (cpu_online(&cpus[id]))
        lapic_send_ipi(cpus[id].lapic_id, VECTOR_IPI);
}

bool smp_call(usize id, smp_fn_t fn, void* arg, bool wait) {
    if (id >= cpu_total || !fn) return false;

    if (id == smp_cpu_id()) {
        bool enabled = cpu_interrupts_enabled();

        io_disable_interrupts();
        fn(arg);

        if (enabled)
            io_enable_interrupts();

        return true;
    }

    if (!cpu_interrupts_enabled()) return false;

    cpu_t* cpu = &cpus[id];

    if (!cpu_online(cpu) || !__atomic_load_n(&cpu->ready, __ATOMIC_ACQUIRE)) return false;

    u32 expected = 0;

    while (!__atomic_compare_exchange_n(&cpu->call_state, &expected, 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (!cpu_online(cpu)) return false;

        expected = 0;
        cpu_pause();
    }

    u64 done = __atomic_load_n(&cpu->call_done, __ATOMIC_ACQUIRE);

    cpu->call_fn = fn;
    cpu->call_arg = arg;
    __atomic_store_n(&cpu->call_state, 2, __ATOMIC_RELEASE);

    lapic_send_ipi(cpu->lapic_id, VECTOR_IPI);

    while (wait && __atomic_load_n(&cpu->call_done, __ATOMIC_ACQUIRE) == done) {
        if (!cpu_online(cpu)) return false;
        cpu_pause();
    }

    return true;
}

void smp_call_others(smp_fn_t fn, void* arg, bool wait) {
    usize self = smp_cpu_id();

    for (usize i = 0; i < cpu_total; i++) {
        if (i != self)
            smp_call(i, fn, arg, wait);
    }
}

void smp_stop_cpu(usize id) {
    if (id >= cpu_total) return;

    irq_migrate(id);

    if (id == smp_cpu_id()) {
        io_disable_interrupts();
        __atomic_store_n(&cpus[id].online, false, __ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&online_total, 1, __ATOMIC_SEQ_CST);
        cpu_halt_forever();
    }

    cpu_t* cpu = &cpus[id];

    if (!cpu_online(cpu)) return;

    __atomic_store_n(&cpu->stop_requested, true, __ATOMIC_SEQ_CST);
    lapic_send_nmi(cpu->lapic_id);

    for (u64 i = 0; i < STOP_SPINS && cpu_online(cpu); i++)
        cpu_pause();
}

void smp_stop_others(void) {
    if (smp_online_count() <= 1) {
        debug_break_lock();
        return;
    }

    usize self = smp_cpu_id();

    for (usize i = 0; i < cpu_total; i++) {
        if (i == self || !cpu_online(&cpus[i]))
            continue;

        __atomic_store_n(&cpus[i].stop_requested, true, __ATOMIC_SEQ_CST);
        lapic_send_nmi(cpus[i].lapic_id);
    }

    for (usize i = 0; i < cpu_total; i++) {
        if (i == self)
            continue;

        for (u64 spin = 0; spin < STOP_SPINS && cpu_online(&cpus[i]); spin++)
            cpu_pause();
    }

    debug_break_lock();
}
