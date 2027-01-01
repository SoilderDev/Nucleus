#ifndef _CPUINFO_H
#define _CPUINFO_H

#include <nucleus/kernel.h>

struct seq_file;

// /proc/cpuinfo
void cpuinfo_show(struct seq_file* m);

#define CPU_NAME_SIZE 49

// What the CPU calls itself, cut to fit `size`
void cpu_get_name(char* out, usize size);

#endif // _CPUINFO_H
