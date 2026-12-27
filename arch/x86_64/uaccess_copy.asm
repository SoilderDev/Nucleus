[bits 64]
default rel

; Pairs of an instruction that may fault on a user address and the place to
; continue at if it does
%macro EX_TABLE 2
section __ex_table progbits alloc noexec nowrite align=8
    dq %1, %2
section .text
%endmacro

section .text

; usize __copy_user(void* to, const void* from, usize size)
; Returns the number of bytes left.
global __copy_user
__copy_user:
    mov rcx, rdx
    shr rcx, 3
    and edx, 7
.words:
    rep movsq
    mov ecx, edx
.bytes:
    rep movsb
.done:
    mov rax, rcx
    ret
.words_fault:
    ; Copy bytes until the exact place of the fault
    lea rcx, [rdx + rcx * 8]
    jmp .bytes
EX_TABLE .words, .words_fault
EX_TABLE .bytes, .done

; usize __clear_user(void* to, usize size)
global __clear_user
__clear_user:
    mov rcx, rsi
    xor eax, eax
.store:
    rep stosb
.done:
    mov rax, rcx
    ret
EX_TABLE .store, .done

; int __cmpxchg_user(u32* ptr, u32 expected, u32 desired, u32* old)
global __cmpxchg_user
__cmpxchg_user:
    mov eax, esi
    mov r8, rcx
.xchg:
    lock cmpxchg [rdi], edx
    mov [r8], eax
    xor eax, eax
    ret
.fault:
    mov eax, -14                ; -EFAULT
    ret
EX_TABLE .xchg, .fault

section .note.GNU-stack noalloc noexec nowrite progbits
