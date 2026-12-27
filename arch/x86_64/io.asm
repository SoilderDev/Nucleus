[bits 64]

global outb
outb:
    mov dx, di
    mov al, sil
    out dx, al
    ret

global inb
inb:
    mov dx, di
    xor eax, eax
    in al, dx
    ret

global outw
outw:
    mov dx, di
    mov ax, si
    out dx, ax
    ret

global inw
inw:
    mov dx, di
    in ax, dx
    ret

global outl
outl:
    mov dx, di
    mov eax, esi
    out dx, eax
    ret

global inl
inl:
    mov dx, di
    in eax, dx
    ret

global io_hlt_loop
io_hlt_loop:
    hlt
    jmp io_hlt_loop

global io_enable_interrupts
io_enable_interrupts:
    sti
    ret

global io_disable_interrupts
io_disable_interrupts:
    cli
    ret
