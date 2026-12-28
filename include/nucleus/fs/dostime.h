#ifndef _NUCLEUS_FS_DOSTIME_H
#define _NUCLEUS_FS_DOSTIME_H

#include <nucleus/kernel.h>

// Dates of DOS, from 1980 to 2107 and in steps of two seconds, as FAT and exFAT store them.
// `cs` is the rest in units of 10 ms. Results that are of no interest can be NULL.
i64 dos_time_to_ns(u16 time, u16 date);
void ns_to_dos_time(i64 ns, u16* time, u16* date, u8* cs);

#endif // _NUCLEUS_FS_DOSTIME_H
