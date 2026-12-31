#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/process.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "ia32.h"

#ifdef CONFIG_IA32_EMULATION

// The frames that the i386 has for signals, as in signal.c

struct sigcontext32 {
    u16 gs, gsh, fs, fsh, es, esh, ds, dsh;
    u32 di, si, bp, sp, bx, dx, cx, ax, trapno, err, ip;
    u16 cs, csh;
    u32 flags, sp_at_signal;
    u16 ss, ssh;
    u32 fpstate, oldmask, cr2;
};

// What FSAVE stores, and then what FXSAVE does
struct fpstate32 {
    u32 cw, sw, tag, ipoff, cssel, dataoff, datasel;
    u8 st[8][10];
    u16 status, magic;              // 0: the rest is there
    u8 fxsave[FXSAVE_SIZE];         // more can follow, see fpu_to_user()
};

#define LEGACY_SIZE 112

struct stack32 {
    u32 ss_sp;
    i32 ss_flags;
    u32 ss_size;
};

struct ucontext32 {
    u32 uc_flags;
    u32 uc_link;
    struct stack32 uc_stack;
    struct sigcontext32 uc_mcontext;
    u32 uc_sigmask[2];
};

struct sigframe32 {
    u32 pretcode;
    i32 sig;
    struct sigcontext32 sc;
    u8 unused[624];                 // once the FPU state
    u32 extramask;
    u8 retcode[8];
};

struct rt_sigframe32 {
    u32 pretcode;
    i32 sig;
    u32 pinfo, puc;
    siginfo32_t info;
    struct ucontext32 uc;
    u8 retcode[8];
};

_Static_assert(sizeof(struct sigcontext32) == 88, "bad sigcontext layout");
_Static_assert(__builtin_offsetof(struct fpstate32, fxsave) == LEGACY_SIZE, "bad fpstate layout");
_Static_assert(sizeof(struct ucontext32) == 116, "bad ucontext layout");

// pop eax; mov eax, 119; int 0x80
static const u8 sigreturn_code[8] = { 0x58, 0xB8, 0x77, 0, 0, 0, 0xCD, 0x80 };
// mov eax, 173; int 0x80
static const u8 rt_sigreturn_code[8] = { 0xB8, 0xAD, 0, 0, 0, 0xCD, 0x80, 0 };

enum siginfo_kind { INFO_KILL, INFO_TIMER, INFO_FAULT, INFO_CHILD, INFO_VALUE, INFO_SYSCALL };

// Which member of the union is used
static enum siginfo_kind siginfo_kind(int sig, int code) {
    if (code == SI_TIMER) return INFO_TIMER;
    if (code < 0) return INFO_VALUE;
    if (code == SI_USER || code == SI_KERNEL) return INFO_KILL;
    if (sig == SIGCHLD) return INFO_CHILD;
    if (sig == SIGSYS) return INFO_SYSCALL;
    if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGTRAP) return INFO_FAULT;

    return INFO_VALUE;
}

void siginfo_to_ia32(siginfo32_t* to, const siginfo_t* from) {
    memset(to, 0, sizeof(*to));
    to->si_signo = from->si_signo;
    to->si_errno = from->si_errno;
    to->si_code = from->si_code;

    switch (siginfo_kind(from->si_signo, from->si_code)) {
    case INFO_FAULT:
        to->addr = (u64)from->si_addr;
        return;
    case INFO_SYSCALL:
        to->call_addr = (u64)from->si_call_addr;
        to->syscall = from->si_syscall;
        to->arch = from->si_arch;
        return;
    case INFO_CHILD:
        to->status = from->si_status;
        to->utime = from->si_utime;
        to->stime = from->si_stime;
        break;
    default:
        to->value = (u64)from->si_value.sival_ptr;
    }

    to->pid = from->si_pid;
    to->uid = from->si_uid;
}

void siginfo_from_ia32(siginfo_t* to, const siginfo32_t* from) {
    memset(to, 0, sizeof(*to));
    to->si_signo = from->si_signo;
    to->si_errno = from->si_errno;
    to->si_code = from->si_code;

    switch (siginfo_kind(from->si_signo, from->si_code)) {
    case INFO_FAULT:
        to->si_addr = (void*)(u64)from->addr;
        return;
    case INFO_SYSCALL:
        to->si_call_addr = (void*)(u64)from->call_addr;
        to->si_syscall = from->syscall;
        to->si_arch = from->arch;
        return;
    case INFO_CHILD:
        to->si_status = from->status;
        to->si_utime = from->utime;
        to->si_stime = from->stime;
        break;
    default:
        to->si_value.sival_ptr = (void*)(u64)from->value;
    }

    to->si_pid = from->pid;
    to->si_uid = from->uid;
}

static bool on_sig_stack(u64 sp) {
    return sp > current->sas_ss_sp && sp - current->sas_ss_sp <= current->sas_ss_size;
}

// Offsets in the FXSAVE image
#define FX_CW    0
#define FX_SW    2
#define FX_TAG   4
#define FX_IP    8
#define FX_DATA  16
#define FX_ST(i) (32 + (i) * 16)

// FXSAVE only stores whether a register is empty. The old format also tells zeros and
// special values.
static u32 expand_tag(const u8* fx) {
    u32 top = *(const u16*)(fx + FX_SW) >> 11 & 7;
    u32 tag = 0xFFFF0000;

    for (u32 i = 0; i < 8; i++) {
        u32 kind = 3;

        if (fx[FX_TAG] & (1 << i)) {
            const u8* st = fx + FX_ST((i - top) & 7);
            u32 exponent = *(const u16*)(st + 8) & 0x7FFF;
            u64 mantissa = *(const u64*)st;

            kind = exponent == 0x7FFF ? 2 : exponent ? (mantissa >> 63 ? 0 : 2) : mantissa ? 2 : 1;
        }

        tag |= kind << i * 2;
    }

    return tag;
}

static bool save_fpu(u64 address) {
    struct fpstate32 state;
    u8 fx[FPU_STATE_SIZE] FPU_ALIGNED;

    fpu_init_state(fx);
    memset(&state, 0, LEGACY_SIZE);
    fpu_save(fx);
    state.cw = *(u16*)(fx + FX_CW) | 0xFFFF0000;
    state.sw = *(u16*)(fx + FX_SW) | 0xFFFF0000;
    state.tag = expand_tag(fx);
    state.ipoff = *(u32*)(fx + FX_IP);
    state.cssel = GDT_USER32_CODE;
    state.dataoff = *(u32*)(fx + FX_DATA);
    state.datasel = 0xFFFF0000 | GDT_USER_DATA;
    state.status = *(u16*)(fx + FX_SW);

    for (int i = 0; i < 8; i++)
        memcpy(state.st[i], fx + FX_ST(i), sizeof(state.st[i]));

    return !copy_to_user((void*)address, &state, LEGACY_SIZE) && fpu_to_user(address + LEGACY_SIZE, fx, LEGACY_SIZE);
}

static bool load_fpu(u64 address, u8* fx) {
    struct fpstate32 state;

    if (!address) {
        fpu_init_state(fx);
        return true;
    }

    if (copy_from_user(&state, (void*)address, LEGACY_SIZE) || !fpu_from_user(fx, address + LEGACY_SIZE)) return false;

    // Handlers may have changed either half. The old one wins for what is in both.
    *(u16*)(fx + FX_CW) = state.cw;
    *(u16*)(fx + FX_SW) = state.sw;
    fx[FX_TAG] = 0;

    for (int i = 0; i < 8; i++) {
        if ((state.tag >> i * 2 & 3) != 3)
            fx[FX_TAG] |= 1 << i;

        memcpy(fx + FX_ST(i), state.st[i], sizeof(state.st[i]));
    }

    fpu_state_use_legacy(fx);

    return true;
}

static void save_context(struct sigcontext32* sc, const struct ksignal* ksig, const interrupt_frame_t* regs, u64 mask,
                         u64 fpu) {
    // Programs may have loaded other segments
    arch_save_state();

    sc->gs = current->thread.gs;
    sc->fs = current->thread.fs;
    sc->es = current->thread.es;
    sc->ds = current->thread.ds;
    sc->di = regs->rdi;
    sc->si = regs->rsi;
    sc->bp = regs->rbp;
    sc->sp = sc->sp_at_signal = regs->rsp;
    sc->bx = regs->rbx;
    sc->dx = regs->rdx;
    sc->cx = regs->rcx;
    sc->ax = regs->rax;
    sc->ip = regs->rip;
    sc->cs = regs->cs;
    sc->ss = regs->ss;
    sc->flags = regs->rflags;
    sc->fpstate = fpu;
    sc->oldmask = mask;

    if (regs->vector != VECTOR_SYSCALL) {
        sc->trapno = regs->vector;
        sc->err = regs->error;
    }

    if (ksig->sig == SIGSEGV || ksig->sig == SIGBUS)
        sc->cr2 = (u64)ksig->info.si_addr;
}

bool ia32_setup_signal_frame(struct ksignal* ksig, u64 saved_mask, interrupt_frame_t* regs) {
    bool rt = ksig->ka.sa_flags & SA_SIGINFO;
    usize size = rt ? sizeof(struct rt_sigframe32) : sizeof(struct sigframe32);
    u64 sp = (u32)regs->rsp;
    bool nested = on_sig_stack(sp);

    if ((ksig->ka.sa_flags & SA_ONSTACK) && current->sas_ss_size && !nested) {
        sp = current->sas_ss_sp + current->sas_ss_size;
        nested = true;
    }

    // Both parts of the FPU state have their place, the second one aligned to 64
    u64 fpu = ((sp - fpu_frame_size()) & ~63ULL) - LEGACY_SIZE;
    u64 address = ((fpu - size + 4) & ~15ULL) - 4;

    if (address >= 1ULL << 32 || (nested && !on_sig_stack(address)) || !save_fpu(fpu)) return false;

    u64 code = ksig->ka.sa_restorer;
    bool restorer = ksig->ka.sa_flags & SA_RESTORER;

    if (rt) {
        struct rt_sigframe32* user = (struct rt_sigframe32*)address;
        struct rt_sigframe32 frame;

        memset(&frame, 0, sizeof(frame));
        frame.pretcode = restorer ? code : (u64)user->retcode;
        frame.sig = ksig->sig;
        frame.pinfo = (u64)&user->info;
        frame.puc = (u64)&user->uc;
        frame.uc.uc_flags = fpu_state_size() > FXSAVE_SIZE ? UC_FP_XSTATE : 0;
        siginfo_to_ia32(&frame.info, &ksig->info);
        frame.uc.uc_stack.ss_sp = current->sas_ss_sp;
        frame.uc.uc_stack.ss_size = current->sas_ss_size;
        frame.uc.uc_stack.ss_flags = (!current->sas_ss_size ? SS_DISABLE :
                                      on_sig_stack((u32)regs->rsp) ? SS_ONSTACK : 0) |
                                     current->sas_ss_flags;
        frame.uc.uc_sigmask[0] = saved_mask;
        frame.uc.uc_sigmask[1] = saved_mask >> 32;
        save_context(&frame.uc.uc_mcontext, ksig, regs, saved_mask, fpu);
        memcpy(frame.retcode, rt_sigreturn_code, sizeof(frame.retcode));

        if (copy_to_user(user, &frame, sizeof(frame))) return false;

        regs->rdx = frame.pinfo;
        regs->rcx = frame.puc;

        if (current->sas_ss_flags & SS_AUTODISARM) {
            current->sas_ss_sp = 0;
            current->sas_ss_size = 0;
            current->sas_ss_flags = 0;
        }
    } else {
        struct sigframe32* user = (struct sigframe32*)address;
        struct sigframe32 frame;

        memset(&frame, 0, sizeof(frame));
        frame.pretcode = restorer ? code : (u64)user->retcode;
        frame.sig = ksig->sig;
        frame.extramask = saved_mask >> 32;
        save_context(&frame.sc, ksig, regs, saved_mask, fpu);
        memcpy(frame.retcode, sigreturn_code, sizeof(frame.retcode));

        if (copy_to_user(user, &frame, sizeof(frame))) return false;

        regs->rdx = regs->rcx = 0;
    }

    regs->rax = ksig->sig;
    regs->rsp = address;
    regs->rip = (u32)ksig->ka.sa_handler;
    regs->cs = GDT_USER32_CODE;
    regs->ss = GDT_USER_DATA;
    regs->rflags &= ~(RFLAGS_DF | RFLAGS_RF | RFLAGS_TF);
    current->thread.ds = current->thread.es = GDT_USER_DATA;
    arch_load_segments();

    io_disable_interrupts();
    fpu_init_state(current->thread.fpu);
    fpu_restore(current->thread.fpu);
    io_enable_interrupts();

    return true;
}

// 0 stays 0
static u16 user_selector(u16 selector) {
    return selector ? selector | 3 : 0;
}

static bool restore_context(const struct sigcontext32* sc, u64 mask) {
    interrupt_frame_t* regs = task_pt_regs(current);
    struct thread_struct* t = &current->thread;
    u8 fx[FPU_STATE_SIZE] FPU_ALIGNED;

    if (!load_fpu(sc->fpstate, fx)) return false;

    set_current_blocked(mask);

    regs->rdi = sc->di;
    regs->rsi = sc->si;
    regs->rbp = sc->bp;
    regs->rsp = sc->sp;
    regs->rbx = sc->bx;
    regs->rdx = sc->dx;
    regs->rcx = sc->cx;
    regs->rax = sc->ax;
    regs->rip = sc->ip;
    regs->cs = sc->cs | 3;
    regs->ss = sc->ss | 3;
    regs->rflags = (regs->rflags & ~RFLAGS_USER) | (sc->flags & RFLAGS_USER);
    regs->error = ~0ULL;

    arch_save_state();

    // Without a segment, a base that 64-bit code has set stays
    u16 fs = user_selector(sc->fs), gs = user_selector(sc->gs);
    bool changed = fs != t->fs || gs != t->gs;

    t->ds = user_selector(sc->ds);
    t->es = user_selector(sc->es);
    t->fs = fs;
    t->gs = gs;

    if (changed || t->ds != GDT_USER_DATA || t->es != GDT_USER_DATA)
        arch_load_segments();

    io_disable_interrupts();
    fpu_restore(fx);
    io_enable_interrupts();

    return true;
}

static i64 finish(bool ok) {
    current->restart_block.fn = NULL;

    if (!ok) {
        force_sig(SIGSEGV);
        return 0;
    }

    return task_pt_regs(current)->rax;
}

// The handler has returned, and its caller has taken the signal number from the stack
i64 ia32_sigreturn(void) {
    struct sigframe32* user = (struct sigframe32*)((u64)(u32)task_pt_regs(current)->rsp - 8);
    struct sigcontext32 sc;
    u32 extra;

    return finish(!copy_from_user(&sc, &user->sc, sizeof(sc)) && !get_user(extra, &user->extramask) &&
                  restore_context(&sc, sc.oldmask | (u64)extra << 32));
}

i64 ia32_rt_sigreturn(void) {
    struct rt_sigframe32* user = (struct rt_sigframe32*)((u64)(u32)task_pt_regs(current)->rsp - 4);
    struct ucontext32 uc;

    if (copy_from_user(&uc, &user->uc, sizeof(uc)) ||
        !restore_context(&uc.uc_mcontext, uc.uc_sigmask[0] | (u64)uc.uc_sigmask[1] << 32))
        return finish(false);

    if (!on_sig_stack(task_pt_regs(current)->rsp)) {
        current->sas_ss_sp = uc.uc_stack.ss_sp;
        current->sas_ss_size = uc.uc_stack.ss_flags & SS_DISABLE ? 0 : uc.uc_stack.ss_size;
        current->sas_ss_flags = uc.uc_stack.ss_flags & SS_AUTODISARM;
    }

    return finish(true);
}

#endif
