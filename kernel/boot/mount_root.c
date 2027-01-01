#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/boot/mount_root.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/time/timer.h>

#define WAIT_MS 10000           // USB sticks need some seconds until they are found
#define POLL_MS 50

static void log_device(struct block_device* bdev, void* arg) {
    (void)arg;

    pr_alert("boot/root:   /dev/%s  %llu MiB%s%s\n", bdev->dev.name, bdev->nr_sectors / 2048,
             bdev->info.uuid[0] ? "  PARTUUID=" : "", bdev->info.uuid);
}

static bool find(cstr which, char* name, usize size) {
    bool forever = cmdline_get("rootwait", NULL, 0) >= 0;

    for (u32 waited = 0; !blkdev_find(which, name, size); waited += POLL_MS) {
        if (waited >= WAIT_MS && !forever) return false;
        if (waited == 1000)
            pr_notice("boot/root: waiting for %s\n", which);

        timer_sleep_ms(POLL_MS);
    }

    return true;
}

void mount_root(void) {
    static char which[128], type[32], options[256];
    char name[32], path[40];
    struct kstat st;

    if (cmdline_get("root", which, sizeof(which)) <= 0 || !vfs_stat("/init", &st)) return;

    pr_info("boot/root: looking for %s\n", which);

    if (!find(which, name, sizeof(name))) {
        pr_alert("boot/root: there is no %s, but these devices:\n", which);
        for_each_bdev(log_device, NULL);
        pr_emerg("boot/root: unable to find the root filesystem\n");
        return;
    }

    bool has_type = cmdline_get("rootfstype", type, sizeof(type)) > 0;
    bool has_options = cmdline_get("rootflags", options, sizeof(options)) > 0;
    u32 flags = MS_RELATIME | (cmdline_get("rw", NULL, 0) < 0 ? MS_RDONLY : 0);

    snprintf(path, sizeof(path), "/dev/%s", name);

    int result = vfs_mount_root(path, has_type ? type : NULL, flags, has_options ? options : NULL);

    if (result == -EACCES && !(flags & MS_RDONLY)) {
        pr_warn("boot/root: %s is write-protected\n", path);
        result = vfs_mount_root(path, has_type ? type : NULL, flags | MS_RDONLY, has_options ? options : NULL);
    }

    // The disk is the root now, but has no /dev
    if (result == -ENOENT)
        pr_err("boot/root: %s has no directory /dev\n", path);
    else if (result)
        pr_emerg("boot/root: unable to mount %s as the root filesystem: %d\n", path, result);
    else
        pr_notice("boot/root: %s is the root filesystem\n", path);
}
