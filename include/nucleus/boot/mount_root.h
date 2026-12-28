#ifndef _MOUNT_ROOT_H
#define _MOUNT_ROOT_H

// Makes the disk that the option root= names the root filesystem. Does nothing without
// that option, or if the initramfs has an /init, which then has to do it.
void mount_root(void);

#endif // _MOUNT_ROOT_H
