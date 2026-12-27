#ifndef _INITRAMFS_H
#define _INITRAMFS_H

#include <nucleus/kernel.h>

// Unpacks a cpio archive ("newc" format, not compressed) into the current
// directory. Returns the number of files or an error.
int unpack_initramfs(const void* start, usize size);

#endif // _INITRAMFS_H
