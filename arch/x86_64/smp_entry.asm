[bits 64]
default rel

section .text
global smp_switch_stack

smp_switch_stack:
    mov rsp, rdi
    and rsp, -16
    xor rbp, rbp
    mov rdi, rdx
    call rsi
.halt:
    cli
    hlt
    jmp .halt

section .note.GNU-stack noalloc noexec nowrite progbits
