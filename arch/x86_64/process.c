#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/process.h>
#include <nucleus/arch/io.h>
#include <nucleus/proc/sched.h>
#include <nucleus/smp/smp.h>
#include <nucleus/uaccess.h>

#define EFER_SCE (1ULL << 0)
#define EFER_NXE (1ULL << 11)

#define CR0_MP (1ULL << 1)
#define CR0_EM (1ULL << 2)
#define CR0_TS (1ULL << 3)
#define CR0_NE (1ULL << 5)
#define CR0_WP (1ULL << 16)

#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)

#define FPU_DEFAULT_CONTROL 0x037F
#define MXCSR_DEFAULT       0x1F80
#define FPU_CONTROL_OFFSET  0
#define MXCSR_OFFSET        24
#define MXCSR_MASK_OFFSET   28

extern void syscall_entry(void);
extern void ia32_no_syscall(void);
extern void ret_from_fork(void);
extern struct task_struct* __switch_to_asm(struct task_struct* prev, u64* prev_sp, u64 next_sp);

static u32 mxcsr_mask = 0xFFBF;

void arch_init_cpu(void) {
    u64 cr0, cr4;

    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(CR0_EM | CR0_TS);
    // WP makes kernel writes to read-only user pages fault, which copy-on-write
    // needs
    cr0 |= CR0_MP | CR0_NE | CR0_WP;
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0));

    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4));

    u8 state[FPU_STATE_SIZE] __attribute__((aligned(16)));

    memset(state, 0, sizeof(state));
    fpu_save(state);

    u32 mask = *(u32*)(state + MXCSR_MASK_OFFSET);

    if (mask)
        mxcsr_mask = mask;

    cpu_wrmsr(MSR_EFER, cpu_rdmsr(MSR_EFER) | EFER_SCE | EFER_NXE);

    // SYSRET derives the user selectors from this base: SS = base + 8,
    // CS = base + 16. AMD processors do not add the privilege level to SS, so
    // it has to be part of the base.
    cpu_wrmsr(MSR_STAR, ((u64)(GDT_USER_DATA - 8) << 48) | ((u64)GDT_KERNEL_CODE << 32));
    cpu_wrmsr(MSR_LSTAR, (u64)syscall_entry);
#ifdef CONFIG_IA32_EMULATION
    // Without a vDSO, 32-bit programs only use int 0x80. On AMD, SYSCALL needs an entry
    // all the same.
    cpu_wrmsr(MSR_CSTAR, (u64)ia32_no_syscall);
    cpu_wrmsr(MSR_SYSENTER_CS, 0);
#endif
    cpu_wrmsr(MSR_FMASK, RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | RFLAGS_NT | RFLAGS_RF | RFLAGS_AC);
}

void fpu_init_state(u8* state) {
    memset(state, 0, FPU_STATE_SIZE);
    *(u16*)(state + FPU_CONTROL_OFFSET) = FPU_DEFAULT_CONTROL;
    *(u32*)(state + MXCSR_OFFSET) = MXCSR_DEFAULT;
}

void fpu_save(u8* state) {
    __asm__ volatile("fxsave64 (%0)" :: "r"(state) : "memory");
}

void fpu_restore(const u8* state) {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(state) : "memory");
}

// Reserved MXCSR bits would make FXRSTOR fault
bool fpu_state_valid(const u8* state) {
    return !(*(const u32*)(state + MXCSR_OFFSET) & ~mxcsr_mask);
}

#ifdef CONFIG_IA32_EMULATION

// A selector without a valid segment becomes 0
extern void load_ds(u16 selector);
extern void load_es(u16 selector);
extern void load_fs(u16 selector);
extern void load_gs(u16 selector);

#define READ_SEGMENT(name)                                  \
    ({                                                      \
        u16 value_;                                         \
        __asm__ volatile("mov %%" #name ", %0" : "=r"(value_)); \
        value_;                                             \
    })

// Loading a selector is slow, and those of 64-bit programs are always 0
static bool must_load(u16 now, u16 next) {
    return now != next || (next && next != GDT_USER_DATA);
}

void arch_read_bases(void) {
    struct thread_struct* t = &current->thread;
    u16 fs = READ_SEGMENT(fs), gs = READ_SEGMENT(gs);

    // Programs change the base when they load a segment
    if (fs || t->fs)
        t->fsbase = cpu_rdmsr(MSR_FS_BASE);
    if (gs || t->gs)
        t->gsbase = cpu_rdmsr(MSR_KERNEL_GS_BASE);

    t->fs = fs;
    t->gs = gs;
}

static void save_segments(void) {
    current->thread.ds = READ_SEGMENT(ds);
    current->thread.es = READ_SEGMENT(es);
    arch_read_bases();
}

// With interrupts off
static void restore_segments(cpu_t* cpu, struct thread_struct* t) {
    memcpy(&cpu->gdt[GDT_TLS_FIRST], t->tls, sizeof(t->tls));

    if (must_load(READ_SEGMENT(ds), t->ds))
        load_ds(t->ds);
    if (must_load(READ_SEGMENT(es), t->es))
        load_es(t->es);
    if (must_load(READ_SEGMENT(fs), t->fs))
        load_fs(t->fs);

    if (must_load(READ_SEGMENT(gs), t->gs)) {
        load_gs(t->gs);
        cpu_wrmsr(MSR_GS_BASE, (u64)cpu);
    }
}

void arch_load_segments(void) {
    struct thread_struct* t = &current->thread;

    io_disable_interrupts();

    // Here the segments decide about the bases, not the other way round
    memcpy(&smp_this_cpu()->gdt[GDT_TLS_FIRST], t->tls, sizeof(t->tls));
    load_ds(t->ds);
    load_es(t->es);

    if (t->fs || READ_SEGMENT(fs)) {
        load_fs(t->fs);
        t->fsbase = cpu_rdmsr(MSR_FS_BASE);
    }

    if (t->gs || READ_SEGMENT(gs)) {
        cpu_t* cpu = smp_this_cpu();

        load_gs(t->gs);
        t->gsbase = cpu_rdmsr(MSR_GS_BASE);
        cpu_wrmsr(MSR_GS_BASE, (u64)cpu);
        cpu_wrmsr(MSR_KERNEL_GS_BASE, t->gsbase);
    }

    io_enable_interrupts();
}

#else
static void save_segments(void) {}
static void restore_segments(cpu_t* cpu, struct thread_struct* t) { (void)cpu, (void)t; }
#endif

void arch_save_state(void) {
    fpu_save(current->thread.fpu);
    save_segments();
}

// An explicit base goes without a segment
void arch_set_fsbase(u64 base) {
#ifdef CONFIG_IA32_EMULATION
    current->thread.fs = 0;
    load_fs(0);
#endif
    current->thread.fsbase = base;
    cpu_wrmsr(MSR_FS_BASE, base);
}

// In the kernel, the user's GS base waits in KERNEL_GS_BASE for swapgs
void arch_set_gsbase(u64 base) {
#ifdef CONFIG_IA32_EMULATION
    if (READ_SEGMENT(gs)) {
        cpu_t* cpu = smp_this_cpu();
        u64 flags;

        __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
        load_gs(0);
        cpu_wrmsr(MSR_GS_BASE, (u64)cpu);

        if (flags & RFLAGS_IF)
            io_enable_interrupts();
    }

    current->thread.gs = 0;
#endif
    current->thread.gsbase = base;
    cpu_wrmsr(MSR_KERNEL_GS_BASE, base);
}

static void switch_mm(cpu_t* cpu, struct mm_struct* mm) {
    address_space_t* space = mm ? mm->pgd : NULL;

    if (cpu->active_space == space) return;

    // Published before the switch: a TLB flush that misses it happened before
    // the CR3 load below, which then sees the new page tables
    __atomic_store_n(&cpu->active_space, space, __ATOMIC_SEQ_CST);
    vmm_switch_space(space ? space : vmm_get_kernel_space());
}

void arch_use_mm(struct mm_struct* mm) {
    // Others look at task->mm with this lock held
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    current->mm = mm;
    switch_mm(smp_this_cpu(), mm);
    lock_release_irqrestore(&tasklist_lock, flags);
}

// Called by the scheduler with interrupts disabled
void arch_switch_to(struct task_struct* prev, struct task_struct* next) {
    cpu_t* cpu = smp_this_cpu();

    if (!(prev->flags & PF_KTHREAD))
        arch_save_state();

    switch_mm(cpu, next->mm);

    if (next->stack) {
        u64 top = (u64)next->stack + THREAD_SIZE;

        cpu->kernel_sp = top;
        gdt_set_kernel_stack(top);
    }

    if (!(next->flags & PF_KTHREAD)) {
        fpu_restore(next->thread.fpu);
        restore_segments(cpu, &next->thread);
        cpu_wrmsr(MSR_FS_BASE, next->thread.fsbase);
        cpu_wrmsr(MSR_KERNEL_GS_BASE, next->thread.gsbase);
    }

    cpu->current_task = next;
    schedule_tail(__switch_to_asm(prev, &prev->thread.sp, next->thread.sp));
}

void arch_setup_task(struct task_struct* task, int (*fn)(void*), void* arg) {
    u64* sp = (u64*)task_pt_regs(task);

    // Popped by __switch_to_asm
    *--sp = (u64)ret_from_fork;
    *--sp = 0;          // rbp
    *--sp = (u64)fn;    // rbx
    *--sp = (u64)arg;   // r12
    *--sp = 0;          // r13
    *--sp = 0;          // r14
    *--sp = 0;          // r15

    task->thread.sp = (u64)sp;
}

void arch_start_thread(interrupt_frame_t* frame, u64 entry, u64 stack, bool ia32) {
    memset(frame, 0, sizeof(*frame));
    frame->vector = VECTOR_SYSCALL;
    frame->error = ~0ULL;
    frame->rip = entry;
    frame->cs = ia32 ? GDT_USER32_CODE : GDT_USER_CODE;
    frame->rflags = RFLAGS_IF | RFLAGS_FIXED;
    frame->rsp = stack;
    frame->ss = GDT_USER_DATA;

    io_disable_interrupts();
    fpu_init_state(current->thread.fpu);
    fpu_restore(current->thread.fpu);
    arch_set_fsbase(0);
    arch_set_gsbase(0);
#ifdef CONFIG_IA32_EMULATION
    current->thread.ds = current->thread.es = ia32 ? GDT_USER_DATA : 0;
    memset(current->thread.tls, 0, sizeof(current->thread.tls));
    restore_segments(smp_this_cpu(), &current->thread);
#endif
    io_enable_interrupts();
}
