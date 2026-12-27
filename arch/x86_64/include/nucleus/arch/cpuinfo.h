#ifndef _CPUINFO_H
#define _CPUINFO_H

struct seq_file;

// /proc/cpuinfo
void cpuinfo_show(struct seq_file* m);

#endif // _CPUINFO_H
