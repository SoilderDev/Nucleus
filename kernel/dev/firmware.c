#include <nucleus/dev/device.h>
#include <nucleus/dev/firmware.h>
#include <nucleus/errno.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include <nucleus/util/wait.h>

#define FIRMWARE_DIR "/lib/firmware/"
#define MAX_SIZE     (256U << 20)

static DECLARE_WAIT_QUEUE_HEAD(root_wait);
static bool root_ready;

void firmware_root_ready(void) {
    __atomic_store_n(&root_ready, true, __ATOMIC_RELEASE);
    wake_up_all(&root_wait);
}

static int read_file(struct file* file, u8* data, usize size) {
    off_t pos = 0;

    while ((usize)pos < size) {
        ssize_t done = file_read(file, data + pos, size - pos, &pos);

        if (done <= 0) return done ? done : -EIO;
    }

    return 0;
}

static int load(struct firmware* firmware, cstr path) {
    struct file* file;
    int error = filp_open(AT_FDCWD, path, O_RDONLY, 0, &file);

    if (error < 0) return error;

    firmware->size = file->inode->size;

    u8* data = firmware->size && firmware->size <= MAX_SIZE ? vmalloc(firmware->size) : NULL;

    error = data ? read_file(file, data, firmware->size) : firmware->size ? -ENOMEM : -EINVAL;
    fput(file);

    if (error)
        vfree(data);
    else
        firmware->data = data;

    return error;
}

int firmware_request_nowarn(const struct firmware** out, cstr name, struct device* dev) {
    struct firmware* firmware = kzalloc(sizeof(*firmware));
    char path[160];

    *out = NULL;

    if (!firmware) return -ENOMEM;

    wait_event(root_wait, __atomic_load_n(&root_ready, __ATOMIC_ACQUIRE));

    int error = snprintf(path, sizeof(path), FIRMWARE_DIR "%s", name) < (int)sizeof(path) ? load(firmware, path) :
                -ENAMETOOLONG;

    if (error) {
        kfree(firmware);

        if (error != -ENOENT)
            pr_err("%s: firmware %s cannot be read: %d\n", dev ? dev->name : "firmware", name, error);

        return error;
    }

    *out = firmware;
    pr_info("%s: loaded firmware %s, %llu bytes\n", dev ? dev->name : "firmware", name, (u64)firmware->size);

    return 0;
}

int request_firmware(const struct firmware** out, cstr name, struct device* dev) {
    int error = firmware_request_nowarn(out, name, dev);

    if (error == -ENOENT)
        pr_err("%s: there is no firmware %s%s\n", dev ? dev->name : "firmware", FIRMWARE_DIR, name);

    return error;
}

void release_firmware(const struct firmware* firmware) {
    if (!firmware) return;

    vfree((void*)firmware->data);
    kfree((void*)firmware);
}
