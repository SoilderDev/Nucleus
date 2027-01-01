#define _NEED_KMAIN

#include <nucleus/arch/io.h>
#include <nucleus/arch/serial.h>
#include <nucleus/arch/cpuinfo.h>
#include <nucleus/stdio.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/acpi/acpi.h>
#include <nucleus/smp/smp.h>
#include <nucleus/arch/idt.h>
#include <nucleus/irq/irq.h>
#include <nucleus/time/timer.h>
#include <nucleus/arch/process.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <generated/version.h>

// loglevel=N on the command line: 0 (emergencies only) to 7 (everything)
static void set_log_level(void)
{
    char value[4];

    if (cmdline_get("loglevel", value, sizeof(value)) == 1 && value[0] >= '0' && value[0] <= '7')
        log_set_level(value[0] - '0');
}

static void log_machine(void)
{
    char name[CPU_NAME_SIZE];
    cstr cmdline = cmdline_get_all();

    if (bootloader_info)
    { pr_info("boot/arch: started by %s %s\n", bootloader_info->name, bootloader_info->version); }

    pr_info("boot/arch: command line: %s\n", cmdline ? cmdline : "");

    cpu_get_name(name, sizeof(name));
    pr_info("boot/arch: cpu: %s\n", name);
}

// Bootloader memory holds its responses, its page tables, and the code that
// waiting CPUs run. It can only be reused once none of them are needed.
static void reclaim_boot_memory(void)
{
    if (!smp_boot_cpus_released()) {
        pr_warn("boot/arch: keeping bootloader memory, not all cpus started\n");
        return;
    }

    if (limine_relocate() != 0 || !vmm_release_boot_tables()) {
        pr_warn("boot/arch: keeping bootloader memory\n");
        return;
    }

    u64 pages = pmm_reclaim_bootloader();
    pr_notice("boot/arch: reclaimed %llu KB of bootloader memory\n", pages * PAGE_SIZE / 1024);
}

void arch_main()
{
    serial_init();
    pr_info("Nucleus v%s(%s) from %s\n", VER_STRING, VER_NAME, VER_BUILD);

    limine_init();
    set_log_level();
    pr_notice("boot/arch: got limine bootloader info\n");
    log_machine();

    smp_init_bsp();
    pr_notice("boot/arch: initalized smp bsp\n");

    arch_init_cpu();
    traps_init();

    idt_init();
    pr_notice("boot/arch: initalized idt\n");
    idt_load();
    pr_notice("boot/arch: loaded idt\n");

    if (pmm_init() != 0)
    { pr_emerg("boot/arch: unable to initialize pmm\n"); }
    pr_notice("boot/arch: initalized pmm\n");
    
    vmm_init();
    pr_notice("boot/arch: initialized vmm\n");

    if (kmem_cache_init() != 0)
    { pr_emerg("boot/arch: unable to intialize kmem cache\n"); }
    pr_notice("boot/arch: initalized kmem cache\n");

    if (vmalloc_init() != 0)
    { pr_emerg("boot/arch: unable to initalize vmalloc\n"); }
    pr_notice("boot/arch: intialized vmalloc\n");

    if (acpi_init() != 0)
    { pr_warn("boot/arch: running without acpi, with one cpu and the pic\n"); }
    else
    { pr_notice("boot/arch: initalized acpi\n"); }

    irq_init();
    pr_notice("boot/arch: initalized irq\n");

    irq_init_cpu();
    pr_notice("boot/arch: initalized irq for cpu\n");

    smp_init();
    pr_notice("boot/arch: initalized smp\n");

    timer_init();
    pr_notice("boot/arch: initalized timer\n");

    timer_init_cpu();
    pr_notice("boot/arch: initalized timer for cpu\n");

    timekeeping_init();
    pr_notice("boot/arch: initalized timekeeping\n");

    sched_init();
    pr_notice("boot/arch: initalized scheduler\n");

    syscall_init();
    pr_notice("boot/arch: initalized syscalls\n");

    io_enable_interrupts();

    if (smp_cpu_count() > 1) {
        usize started = smp_start_all(NULL, NULL);
        pr_notice("boot/arch: started %llu of %llu other cpus\n", (u64)started, (u64)smp_cpu_count() - 1);
    }

    reclaim_boot_memory();

    kmain();

    // From here on this is the idle task of the first cpu
    smp_idle_loop();
}