[bits 64]
default rel

; Per-CPU fields: must match CPU_* in <nucleus/proc/sched.h>
CPU_KERNEL_SP equ 8
CPU_USER_SP   equ 16

USER_DS equ 0x2B
USER_CS equ 0x33
VECTOR_SYSCALL equ 256

; Offsets in interrupt_frame_t once the general registers are popped
FRAME_RSP equ 40

extern do_syscall_64
extern schedule_tail
extern exit_to_user_mode
extern isr_return
extern ret_from_kernel_thread

section .text

; SYSCALL: rcx = return address, r11 = flags, stack still the user's.
; Interrupts are off (MSR_FMASK). Builds an interrupt_frame_t, so that signals,
; fork and exec do not care how the kernel was entered.
global syscall_entry
syscall_entry:
    swapgs
    mov [gs:CPU_USER_SP], rsp
    mov rsp, [gs:CPU_KERNEL_SP]

    push qword USER_DS
    push qword [gs:CPU_USER_SP]
    push r11
    push qword USER_CS
    push rcx
    push rax                    ; error: the system call number
    push qword VECTOR_SYSCALL
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    call do_syscall_64          ; returns with interrupts off
    test al, al
    jz isr_return

    ; SYSRET returns to rcx with the flags in r11, both checked by the caller
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    mov rsp, [rsp + FRAME_RSP]
    swapgs
    o64 sysret

; struct task_struct* __switch_to_asm(prev, u64* prev_sp, u64 next_sp)
; Returns prev, on the stack of the next task.
global __switch_to_asm
__switch_to_asm:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rsi], rsp
    mov rsp, rdx
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    mov rax, rdi
    ret

; First code of every new task: rax = previous task, rbx = function,
; r12 = its argument. The stack holds an interrupt_frame_t.
global ret_from_fork
ret_from_fork:
    mov rdi, rax
    call schedule_tail
    sti
    mov rdi, r12
    call rbx
    mov edi, eax
    call ret_from_kernel_thread
    mov rdi, rsp
    call exit_to_user_mode
    jmp isr_return

section .note.GNU-stack noalloc noexec nowrite progbits
