[bits 64]
default rel

section .text
global gdt_load

gdt_load:
    lgdt [rdi]
    mov ax, 0x18                    ; GDT_KERNEL_DATA
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    push qword 0x10                 ; GDT_KERNEL_CODE
    lea rax, [.reload]
    push rax
    retfq
.reload:
    mov ax, 0x40                    ; GDT_TSS
    ltr ax
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
