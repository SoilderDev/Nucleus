#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/boot/initramfs.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/boot/mount_root.h>
#include <nucleus/dev/firmware.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/dev/device.h>
#include <nucleus/proc/sched.h>
#include <nucleus/stdio.h>
#include <nucleus/time/timer.h>
#include <generated/autoconf.h>

#define INITRAMFS_NAME "initramfs.cpio"

extern const struct initcall __initcalls_start[];
extern const struct initcall __initcalls_end[];

void do_initcalls(void)
{
    u64 start = timer_ticks();

    for (const struct initcall* call = __initcalls_start; call < __initcalls_end; call++) {
        // Before the call, so that the last one in the log is the one that hangs
        pr_debug("boot/init: calling %s\n", call->name);

        int result = call->fn();

        // Hardware that is not there is no error
        if (result < 0 && result != -ENODEV)
        { pr_err("boot/init: %s failed: %d\n", call->name, result); }
    }

    pr_info("boot/init: %llu initcalls took %llu ms\n", (u64)(__initcalls_end - __initcalls_start),
            timer_ticks() - start);
}

static int try_init(cstr path)
{
    int result = run_init_process(path);

    if (result != 0 && result != -ENOENT)
    { pr_err("boot/init: cannot run %s: %d\n", path, result); }

    // From now on people type on the consoles, so these show critical errors only. Not
    // before, so that everything about a boot that fails is on the screen.
    if (result == 0) {
        pr_notice("boot/init: running %s, %llu ms after the start\n", path, timer_ticks());

        if (log_get_console_level() > LOG_CRIT)
            log_set_console_level(LOG_CRIT);
    }

    return result;
}

static void unpack_files(void)
{
    u64 size;
    void* initramfs = limine_get_module(INITRAMFS_NAME, &size);

    if (initramfs) {
        int files = unpack_initramfs(initramfs, size);
        pr_notice("boot/init: unpacked %d files from the initramfs\n", files);
    }
}

// Becomes process 1. Returning 0 enters the program that was loaded.
static int kernel_init(void* arg)
{
    (void)arg;

    static const cstr paths[] = { "/init", "/sbin/init", "/etc/init", "/bin/init", "/bin/sh" };
    static char path[256];

    // Here and not in kmain(), so that drivers can sleep and start threads
    do_initcalls();
    unpack_files();
    mount_root();
    firmware_root_ready();

    if (vfs_open("/dev/console", O_RDWR, 0) != 0 || vfs_dup(0) != 1 || vfs_dup(0) != 2)
    { pr_err("boot/init: unable to open /dev/console\n"); }

    if (cmdline_get("init", path, sizeof(path)) > 0) {
        if (try_init(path) == 0)
        { return 0; }

        pr_err("boot/init: requested init %s failed\n", path);
    }

    for (usize i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (try_init(paths[i]) == 0)
        { return 0; }
    }

    #ifndef CONFIG_NOINIT_WARN
    pr_emerg("boot/init: no init program found, see docs/processes.md\n");
    #endif

    pr_warn("boot/init: no init program found, see docs/processes.md\n");

    for (;;) {
        set_current_state(TASK_UNINTERRUPTIBLE);
        schedule();
    }
}

void kmain()
{
    if (vfs_init() != 0)
    { pr_emerg("boot/kmain: failed to initialize vfs\n"); }

    if (device_init() != 0)
    { pr_emerg("boot/kmain: failed to initialize device subsystem\n"); }

    if (kernel_thread(kernel_init, NULL, "init", -1) != 1)
    { pr_emerg("boot/kmain: failed to start init\n"); }
}
