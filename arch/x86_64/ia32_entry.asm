[bits 64]
default rel

; Must match CPU_* in <nucleus/proc/sched.h> and syscall_entry.asm
VECTOR_SYSCALL equ 256
ENOSYS         equ 38

; Without IA32_EMULATION it is missing, and no gate leads here
extern do_ia32_syscall:weak
extern isr_return

section .text

; int 0x80: like syscall_entry, but the CPU has already built the end of the frame
global ia32_syscall_entry
ia32_syscall_entry:
    swapgs
    mov eax, eax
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
    cld
    mov rdi, rsp
    call do_ia32_syscall        ; returns with interrupts off
    jmp isr_return

; SYSCALL in a 32-bit program, still on its stack
global ia32_no_syscall
ia32_no_syscall:
    mov eax, -ENOSYS
    o32 sysret

%macro LOAD_SEGMENT 1
global load_%1
load_%1:
.load:
    mov %1, edi
    ret
.fault:
    xor edi, edi
    jmp .load
section __ex_table progbits alloc noexec nowrite align=8
    dq .load, .fault
section .text
%endmacro

LOAD_SEGMENT ds
LOAD_SEGMENT es
LOAD_SEGMENT fs
LOAD_SEGMENT gs

section .note.GNU-stack noalloc noexec nowrite progbits
