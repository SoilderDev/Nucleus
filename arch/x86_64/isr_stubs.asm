[bits 64]
default rel

extern isr_dispatch
global isr_stub_table

section .text

isr_common:
    test qword [rsp + 24], 3
    jz .entry
    swapgs
.entry:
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
    cld
    mov rdi, rsp
    call isr_dispatch

; Leaves the kernel through the interrupt frame at rsp, with interrupts off
global isr_return
isr_return:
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
    test qword [rsp + 24], 3
    jz .exit
    swapgs
.exit:
    add rsp, 16
    iretq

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
