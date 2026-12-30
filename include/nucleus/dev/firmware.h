#ifndef _DEV_FIRMWARE_H
#define _DEV_FIRMWARE_H

#include <nucleus/kernel.h>

// Programs that a driver has to load into its device, from files in /lib/firmware

struct device;

struct firmware {
    usize size;
    const u8* data;
};

// Waits until the root filesystem is mounted, so it must not be called while drivers are
// initialized, but from a thread. -ENOENT if there is no such file.
int request_firmware(const struct firmware** firmware, cstr name, struct device* dev);
// The same without a message if there is no such file
int firmware_request_nowarn(const struct firmware** firmware, cstr name, struct device* dev);
void release_firmware(const struct firmware* firmware);     // can be NULL

// The root filesystem is there
void firmware_root_ready(void);

#endif // _DEV_FIRMWARE_H
