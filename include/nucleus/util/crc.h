#ifndef _CRC_H
#define _CRC_H

#include <nucleus/kernel.h>

// Checksums of data on disks. To go on with more data, pass the last result as `crc`.
// Nothing is inverted, neither at the start nor at the end.
u32 crc32c(u32 crc, const void* data, usize size);      // Castagnoli: ext4
u16 crc16(u16 crc, const void* data, usize size);       // reflected 0x8005: ext4, USB

#endif // _CRC_H
