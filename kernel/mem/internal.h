#ifndef _MEM_INTERNAL_H
#define _MEM_INTERNAL_H

#include <nucleus/mem/mm.h>

// Page table flags for a range. Private pages never get write access here: the
// write fault decides whether the page has to be copied first.
u64 vma_page_flags(struct vm_area_struct* vma);

// Frees memory by killing a process, see oom.c
bool out_of_memory(void);

#endif // _MEM_INTERNAL_H
