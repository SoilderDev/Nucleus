#ifndef _PIC_H
#define _PIC_H

#include <nucleus/kernel.h>

void pic_init(void);
void pic_mask(u8 irq);
void pic_unmask(u8 irq);
void pic_eoi(u8 irq);
bool pic_in_service(u8 irq);

#endif // _PIC_H
