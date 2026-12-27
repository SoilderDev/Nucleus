#ifndef _IDT_H
#define _IDT_H

#include <nucleus/kernel.h>

void idt_init(void);
void idt_load(void);

#endif // _IDT_H
