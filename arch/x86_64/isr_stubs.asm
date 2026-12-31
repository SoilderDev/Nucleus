[bits 64]
default rel

extern isr_dispatch
extern bad_iret
global isr_stub_table

section .text

; Offsets in interrupt_frame_t
FRAME_RIP equ 17 * 8
FRAME_CS  equ 18 * 8

%macro PUSH_REGS 0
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
%endmacro

; Swaps the GS bases if the frame at rsp belongs to user mode. IRETQ also has the base of
; the user already when it faults.
%macro SWAPGS_IF_USER 0
    test qword [rsp + FRAME_CS], 3
    jnz %%swap
    lea rax, [isr_iret]
    cmp [rsp + FRAME_RIP], rax
    jne %%done
%%swap:
    swapgs
%%done:
%endmacro

isr_common:
    PUSH_REGS
    SWAPGS_IF_USER
    cld
    mov rdi, rsp
    call isr_dispatch

; Leaves the kernel through the interrupt frame at rsp, with interrupts off
global isr_return
isr_return:
    SWAPGS_IF_USER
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
    add rsp, 16
isr_iret:
    iretq

; A program can have segments that IRETQ does not accept. The exception
; comes back here, still with the frame for the user on the stack.
isr_bad_iret:
    push qword 0
    push qword 13
    PUSH_REGS
    cld
    mov rdi, rsp
    call bad_iret
    jmp isr_return

section __ex_table progbits alloc noexec nowrite align=8
    dq isr_iret, isr_bad_iret
section .text

%assign i 0
%rep 256
isr_stub_ %+ i:
%if i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30
%else
    push qword 0
%endif
    push qword i
    jmp isr_common
%assign i i + 1
%endrep

section .rodata
align 8
isr_stub_table:
%assign i 0
%rep 256
    dq isr_stub_ %+ i
%assign i i + 1
%endrep

section .note.GNU-stack noalloc noexec nowrite progbits
