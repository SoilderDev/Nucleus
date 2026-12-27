[bits 64]

section .entry
global start
extern arch_main

; Stack size (16KB)
STACK_SIZE equ 16384

start:
    ; Disable interrupts
    cli

    ; Set up stack
    mov rsp, stack_top
    mov rbp, rsp

    ; Clear direction flag (required by System V ABI)
    cld

    ; Clear BSS section
    extern __bss_start, __bss_end
    mov rdi, __bss_start
    mov rcx, __bss_end
    sub rcx, rdi
    xor al, al
    rep stosb

    ; Enable SSE
    mov     rax, cr0
    and     rax, ~(1 << 2)    ; Clear CR0.EM
    or      rax, (1 << 1)     ; Set CR0.MP
    mov     cr0, rax

    mov     rax, cr4
    or      rax, (3 << 9)     ; Set CR4.OSFXSR and CR4.OSXMMEXCPT
    mov     cr4, rax

    ; Call the arch main function
    call arch_main

.hang:
    cli
    hlt
    jmp .hang

section .bss
align 16
stack_bottom:
    resb STACK_SIZE
stack_top: