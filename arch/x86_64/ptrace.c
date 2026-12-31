#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/arch/gdt.h>
#include <nucleus/arch/process.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/uaccess.h>

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

// struct user of Linux: registers, FPU state, sizes and debug registers
#define USER_SIZE       928
#define USER_DEBUG_REGS 848
#define USER_DEBUG_END  912
#define USER_DEBUG_STATUS 896
#define DEBUG_STATUS_NONE 0xFFFF0FF0ULL

#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define NT_X86_XSTATE 0x202

// Order of struct user_regs_struct
enum user_reg {
    REG_R15, REG_R14, REG_R13, REG_R12, REG_RBP, REG_RBX, REG_R11, REG_R10, REG_R9, REG_R8, REG_RAX, REG_RCX, REG_RDX,
    REG_RSI, REG_RDI, REG_ORIG_RAX, REG_RIP, REG_CS, REG_EFLAGS, REG_RSP, REG_SS, REG_FS_BASE, REG_GS_BASE, REG_DS,
    REG_ES, REG_FS, REG_GS, REG_COUNT,
};

_Static_assert(REG_COUNT * 8 == USER_REGS_SIZE, "bad register count");

struct iovec {
    void* iov_base;
    usize iov_len;
};

// General registers that can have any value, or NULL
static u64* simple_reg(interrupt_frame_t* regs, u32 which) {
    switch (which) {
    case REG_R15: return &regs->r15;
    case REG_R14: return &regs->r14;
    case REG_R13: return &regs->r13;
    case REG_R12: return &regs->r12;
    case REG_RBP: return &regs->rbp;
    case REG_RBX: return &regs->rbx;
    case REG_R11: return &regs->r11;
    case REG_R10: return &regs->r10;
    case REG_R9: return &regs->r9;
    case REG_R8: return &regs->r8;
    case REG_RAX: return &regs->rax;
    case REG_RCX: return &regs->rcx;
    case REG_RDX: return &regs->rdx;
    case REG_RSI: return &regs->rsi;
    case REG_RDI: return &regs->rdi;
    case REG_RIP: return &regs->rip;
    case REG_RSP: return &regs->rsp;
    default: return NULL;
    }
}

static u64 get_reg(struct task_struct* task, u32 which) {
    interrupt_frame_t* regs = task_pt_regs(task);
    u64* simple = simple_reg(regs, which);

    if (simple) return *simple;

    switch (which) {
    case REG_ORIG_RAX: return regs->vector == VECTOR_SYSCALL ? regs->error : ~0ULL;
    case REG_CS: return regs->cs;
    case REG_SS: return regs->ss;
    case REG_EFLAGS: return regs->rflags & ~(task->forced_step ? RFLAGS_TF : 0);
    case REG_FS_BASE: return task->thread.fsbase;
    case REG_GS_BASE: return task->thread.gsbase;
#ifdef CONFIG_IA32_EMULATION
    case REG_DS: return task->thread.ds;
    case REG_ES: return task->thread.es;
    case REG_FS: return task->thread.fs;
    case REG_GS: return task->thread.gs;
#endif
    default: return 0;
    }
}

#ifdef CONFIG_IA32_EMULATION
static int set_segment(u16* segment, u64 value) {
    u64 index = value / 8;

    if (value && value != GDT_USER_DATA && (index < GDT_TLS_FIRST || index >= GDT_TLS_FIRST + GDT_TLS_COUNT)) return -EIO;

    *segment = value ? value | 3 : 0;

    return 0;
}
#endif

static int set_reg(struct task_struct* task, u32 which, u64 value) {
    interrupt_frame_t* regs = task_pt_regs(task);
    u64* simple = simple_reg(regs, which);

    if (simple) {
        *simple = value;
        return 0;
    }

    switch (which) {
    case REG_ORIG_RAX:
        // Debuggers put back the state of an interrupted system call like this
        if (value != ~0ULL)
            regs->vector = VECTOR_SYSCALL;
        if (regs->vector == VECTOR_SYSCALL)
            regs->error = value;
        return 0;
    case REG_CS:
#ifdef CONFIG_IA32_EMULATION
        if (value == GDT_USER32_CODE || value == GDT_USER_CODE) {
            regs->cs = value;
            return 0;
        }
#endif
        return value == regs->cs ? 0 : -EIO;
    case REG_SS:
        return value == regs->ss ? 0 : -EIO;
    case REG_EFLAGS:
        if (value & RFLAGS_TF)
            task->forced_step = false;
        else if (task->forced_step)
            value |= RFLAGS_TF;

        regs->rflags = (regs->rflags & ~RFLAGS_USER) | (value & RFLAGS_USER);
        return 0;
    case REG_FS_BASE:
        if (value >= TASK_SIZE) return -EIO;
        task->thread.fsbase = value;
        return 0;
    case REG_GS_BASE:
        if (value >= TASK_SIZE) return -EIO;
        task->thread.gsbase = value;
        return 0;
#ifdef CONFIG_IA32_EMULATION
    case REG_DS: return set_segment(&task->thread.ds, value);
    case REG_ES: return set_segment(&task->thread.es, value);
    case REG_FS: return set_segment(&task->thread.fs, value);
    case REG_GS: return set_segment(&task->thread.gs, value);
#endif
    default:
        return value & 0xFFFF ? -EIO : 0;
    }
}

void arch_get_regs(struct task_struct* task, u64 out[USER_REGS_SIZE / 8]) {
    for (u32 i = 0; i < REG_COUNT; i++)
        out[i] = get_reg(task, i);
}

int arch_set_regs(struct task_struct* task, const u64* values, usize count) {
    int result = 0;

    for (u32 i = 0; i < count && !result; i++)
        result = set_reg(task, i, values[i]);

    return result;
}

u32 arch_syscall_args(struct task_struct* task, u64 args[6]) {
    interrupt_frame_t* regs = task_pt_regs(task);

#ifdef CONFIG_IA32_EMULATION
    if (task->thread.ia32_syscall) {
        args[0] = (u32)regs->rbx;
        args[1] = (u32)regs->rcx;
        args[2] = (u32)regs->rdx;
        args[3] = (u32)regs->rsi;
        args[4] = (u32)regs->rdi;
        args[5] = (u32)regs->rbp;
        return AUDIT_ARCH_I386;
    }
#endif

    args[0] = regs->rdi;
    args[1] = regs->rsi;
    args[2] = regs->rdx;
    args[3] = regs->r10;
    args[4] = regs->r8;
    args[5] = regs->r9;

    return AUDIT_ARCH_X86_64;
}

// The trap flag makes the CPU raise an exception after one instruction
void arch_enable_step(struct task_struct* task) {
    interrupt_frame_t* regs = task_pt_regs(task);

    if (regs->rflags & RFLAGS_TF) return;

    regs->rflags |= RFLAGS_TF;
    task->forced_step = true;
}

void arch_disable_step(struct task_struct* task) {
    if (task->forced_step)
        task_pt_regs(task)->rflags &= ~RFLAGS_TF;

    task->forced_step = false;
}

static int peek_user(struct task_struct* child, u64 address, u64* user) {
    if ((address & 7) || address >= USER_SIZE) return -EIO;

    // There are no hardware breakpoints, so their registers read as unused
    u64 value = address < USER_REGS_SIZE ? get_reg(child, address / 8) :
                address == USER_DEBUG_STATUS ? DEBUG_STATUS_NONE : 0;

    return put_user(value, user);
}

static int poke_user(struct task_struct* child, u64 address, u64 value) {
    if ((address & 7) || address >= USER_SIZE) return -EIO;
    if (address < USER_REGS_SIZE) return set_reg(child, address / 8, value);
    if (address >= USER_DEBUG_REGS && address < USER_DEBUG_END && !value) return 0;

    return -EIO;
}

// With more than FXSAVE_SIZE, the upper halves of the AVX registers are part of it
static int access_fpu(struct task_struct* child, void* user, usize size, bool write) {
    u8 state[FPU_STATE_SIZE] FPU_ALIGNED;

    memcpy(state, child->thread.fpu, sizeof(state));

    if (!write) {
        // Debuggers look here for what the others mean
        if (size > FXSAVE_SIZE)
            *(u64*)(state + XSTATE_FEATURES_OFFSET) = fpu_features();

        return copy_to_user(user, state, size) ? -EFAULT : 0;
    }

    if (copy_from_user(state, user, size)) return -EFAULT;
    if (!fpu_state_fix(state, true)) return -EINVAL;
    if (size <= FXSAVE_SIZE)
        fpu_state_use_legacy(state);

    memcpy(child->thread.fpu, state, sizeof(state));

    return 0;
}

static int access_regs(struct task_struct* child, void* user, usize size, bool write) {
    u64 values[REG_COUNT];

    if (write) return copy_from_user(values, user, size) ? -EFAULT : arch_set_regs(child, values, size / 8);

    arch_get_regs(child, values);

    return copy_to_user(user, values, size) ? -EFAULT : 0;
}

static int access_regset(struct task_struct* child, u64 type, struct iovec* user, bool write) {
    struct iovec iov;
    usize size = type == NT_PRSTATUS ? USER_REGS_SIZE : type == NT_PRFPREG ? FXSAVE_SIZE : fpu_state_size();

    if (type != NT_PRSTATUS && type != NT_PRFPREG && type != NT_X86_XSTATE) return -EINVAL;
    if (type == NT_X86_XSTATE && size == FXSAVE_SIZE) return -ENODEV;
    if (copy_from_user(&iov, user, sizeof(iov))) return -EFAULT;
    if (iov.iov_len & (type == NT_PRFPREG ? 3 : 7)) return -EINVAL;
    if (type == NT_X86_XSTATE && write && iov.iov_len < size) return -EFAULT;

    if (iov.iov_len > size)
        iov.iov_len = size;

    int result = type == NT_PRSTATUS ? access_regs(child, iov.iov_base, iov.iov_len, write)
                                     : access_fpu(child, iov.iov_base, iov.iov_len, write);

    return result ? result : put_user(iov.iov_len, &user->iov_len);
}

int arch_ptrace(struct task_struct* child, u32 request, u64 address, u64 data) {
    switch (request) {
    case PTRACE_PEEKUSR:
        return peek_user(child, address, (u64*)data);
    case PTRACE_POKEUSR:
        return poke_user(child, address, data);
    case PTRACE_GETREGS:
    case PTRACE_SETREGS:
        return access_regs(child, (void*)data, USER_REGS_SIZE, request == PTRACE_SETREGS);
    case PTRACE_GETFPREGS:
    case PTRACE_SETFPREGS:
        return access_fpu(child, (void*)data, FXSAVE_SIZE, request == PTRACE_SETFPREGS);
    case PTRACE_GETREGSET:
    case PTRACE_SETREGSET:
        return access_regset(child, address, (void*)data, request == PTRACE_SETREGSET);
    case PTRACE_ARCH_PRCTL:
        // The arguments are the wrong way round compared to arch_prctl()
        if (data == ARCH_SET_FS || data == ARCH_SET_GS)
            return set_reg(child, data == ARCH_SET_FS ? REG_FS_BASE : REG_GS_BASE, address) ? -EPERM : 0;
        if (data == ARCH_GET_FS || data == ARCH_GET_GS)
            return put_user(get_reg(child, data == ARCH_GET_FS ? REG_FS_BASE : REG_GS_BASE), (u64*)address);
        return -EINVAL;
    default:
        return -EIO;
    }
}
