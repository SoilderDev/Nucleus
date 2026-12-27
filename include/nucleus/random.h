#ifndef _RANDOM_H
#define _RANDOM_H

#include <nucleus/kernel.h>

void get_random_bytes(void* buf, usize size);
u64 get_random_u64(void);

// Mixes unpredictable data into the generator
void add_entropy(const void* data, usize size);

#endif // _RANDOM_H
