#include <nucleus/arch/cpuinfo.h>
#include <nucleus/block/blkdev.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/dev/device.h>
#include <nucleus/input/input.h>
#include <nucleus/ipc.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/smp/smp.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/console.h>
#include <nucleus/tty/tty.h>
#include <nucleus/video/fb.h>
#include <generated/version.h>
#include "internal.h"

// Files in /proc that are about the whole system

#define USER_TICKS (TIMER_HZ / 100)

static ssize_t write_link(char* buf, usize size, cstr text) {
    usize length = strlen(text);

    if (length > size)
        length = size;

    memcpy(buf, text, length);

    return length;
}

static ssize_t self_readlink(struct inode* inode, char* buf, usize size) {
    pid_t pid = pid_nr_ns(current->tgid, proc_pid_ns(inode));
    char text[16];

    if (!pid) return -ENOENT;

    snprintf(text, sizeof(text), "%d", pid);

    return write_link(buf, size, text);
}

static ssize_t thread_self_readlink(struct inode* inode, char* buf, usize size) {
    struct pid_namespace* ns = proc_pid_ns(inode);
    pid_t pid = pid_nr_ns(current->tgid, ns);
    char text[32];

    if (!pid) return -ENOENT;

    snprintf(text, sizeof(text), "%d/task/%d", pid, pid_nr_ns(current->pid, ns));

    return write_link(buf, size, text);
}

static void show_cmdline(struct seq_file* m) {
    cstr text = cmdline_get_all();

    seq_printf(m, "%s\n", text ? text : "");
}

static void show_loadavg(struct seq_file* m) {
    u32 threads = 0;
    pid_t last = 0;
    struct task_struct* p;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        threads += p->signal->nr_threads;

        if (pid_vnr(p->pid) > last)
            last = pid_vnr(p->pid);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    for (int i = 0; i < 3; i++) {
        // Rounded to hundredths
        u64 load = load_averages[i] + (1 << LOAD_SHIFT) / 200;

        seq_printf(m, "%llu.%02llu ", load >> LOAD_SHIFT, ((load & ((1 << LOAD_SHIFT) - 1)) * 100) >> LOAD_SHIFT);
    }

    seq_printf(m, "%u/%u %d\n", nr_running(), threads, last);
}

static void show_devices(struct seq_file* m) {
    char_devices_show(m);
    block_devices_show(m);
}

static void show_meminfo(struct seq_file* m) {
    u64 total = pmm_get_total_memory() / 1024;
    u64 free = pmm_get_free_memory() / 1024;
    u64 files = ramfs_page_count * (PAGE_SIZE / 1024);

    u64 kb = PAGE_SIZE / 1024;
    u64 buffers = page_cache_stats.pages * kb;
    u64 dirty = page_cache_stats.dirty * kb;
    u64 writing = page_cache_stats.writing * kb;
    u64 clean = buffers > dirty + writing ? buffers - dirty - writing : 0;

    // Files are in memory and cannot be dropped, but what is cached of disks can
    seq_printf(m, "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\n", total, free, free + clean);
    seq_printf(m, "Buffers:        %8llu kB\nCached:         %8llu kB\nSwapCached:     %8u kB\n", buffers, files, 0);
    seq_printf(m, "Unevictable:    %8llu kB\nMlocked:        %8u kB\n", files, 0);
    seq_printf(m, "SwapTotal:      %8u kB\nSwapFree:       %8u kB\nDirty:          %8llu kB\n", 0, 0, dirty);
    seq_printf(m, "Writeback:      %8llu kB\nShmem:          %8llu kB\n", writing, files);
}

static void show_vmstat(struct seq_file* m) {
    seq_printf(m, "nr_free_pages %llu\nnr_file_pages %llu\nnr_shmem %llu\nnr_unevictable %llu\n",
               (u64)pmm_get_free_memory() / PAGE_SIZE, ramfs_page_count + page_cache_stats.pages, (u64)ramfs_page_count,
               (u64)ramfs_page_count);
    seq_printf(m, "nr_dirty %llu\nnr_writeback %llu\n", page_cache_stats.dirty, page_cache_stats.writing);
    // In KiB
    seq_printf(m, "pgpgin %llu\npgpgout %llu\n", block_totals.read / 2, block_totals.written / 2);
    seq_puts(m, "pswpin 0\npswpout 0\n");
}

static void show_cpu_line(struct seq_file* m, cstr name, const struct cpu_stat* stat) {
    seq_printf(m, "%s %llu %llu %llu %llu 0 0 0 0 0 0\n", name, stat->user / USER_TICKS, stat->nice / USER_TICKS,
               stat->system / USER_TICKS, stat->idle / USER_TICKS);
}

static void show_stat(struct seq_file* m) {
    struct cpu_stat sum = { 0 };
    u32 blocked = 0;
    struct task_struct* p;
    struct task_struct* t;

    for (usize i = 0; i < smp_cpu_count(); i++) {
        sum.user += cpu_stats[i].user;
        sum.nice += cpu_stats[i].nice;
        sum.system += cpu_stats[i].system;
        sum.idle += cpu_stats[i].idle;
        sum.switches += cpu_stats[i].switches;
        sum.interrupts += cpu_stats[i].interrupts + cpu_stats[i].ticks;
    }

    show_cpu_line(m, "cpu ", &sum);

    for (usize i = 0; i < smp_cpu_count(); i++) {
        char name[16];

        snprintf(name, sizeof(name), "cpu%llu", (u64)i);
        show_cpu_line(m, name, &cpu_stats[i]);
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        for_each_thread(p, t)
            blocked += (t->state & TASK_UNINTERRUPTIBLE) && !(t->flags & PF_KTHREAD);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    i64 boot = (ktime_get_real_ns() - (i64)ktime_get_ns()) / NSEC_PER_SEC;

    seq_printf(m, "intr %llu\nctxt %llu\nbtime %lld\nprocesses %llu\nprocs_running %u\nprocs_blocked %u\n",
               sum.interrupts, sum.switches, boot, total_forks, nr_running(), blocked);
}

static void show_uptime(struct seq_file* m) {
    u64 up = ktime_get_ns() / 10000000;
    u64 idle = 0;

    for (usize i = 0; i < smp_cpu_count(); i++)
        idle += cpu_stats[i].idle / USER_TICKS;

    seq_printf(m, "%llu.%02llu %llu.%02llu\n", up / 100, up % 100, idle / 100, idle % 100);
}

static void show_version(struct seq_file* m) {
    char name[UTS_LENGTH + 1], release[UTS_LENGTH + 1], version[UTS_LENGTH + 1];

    uts_get(UTS_SYSNAME, name);
    uts_get(UTS_RELEASE, release);
    uts_get(UTS_VERSION, version);
    seq_printf(m, "%s version %s (gcc %s) %s %s\n", name, release, __VERSION__, version, VER_BUILD);
}

static const struct proc_entry input_table[] = {
    PROC_FILE("devices", input_seq_show),
    { 0 },
};

static const struct proc_entry bus_table[] = {
    PROC_DIR("input", input_table),
    { 0 },
};

#ifdef CONFIG_SYSVIPC
static const struct proc_entry sysvipc_table[] = {
    PROC_FILE("msg", msg_seq_show),
    PROC_FILE("sem", sem_seq_show),
    PROC_FILE("shm", shm_seq_show),
    { 0 },
};
#endif

static const struct proc_entry tty_table[] = {
    PROC_FILE("drivers", tty_drivers_show),
    { 0 },
};

// Sorted, as this is the order of the directory
const struct proc_entry proc_root_table[] = {
    PROC_DIR("bus", bus_table),
    PROC_FILE("cmdline", show_cmdline),
    PROC_FILE("consoles", consoles_show),
    PROC_FILE("cpuinfo", cpuinfo_show),
    PROC_FILE("devices", show_devices),
    PROC_FILE("diskstats", diskstats_show),
    PROC_FILE("fb", fb_seq_show),
    PROC_FILE("filesystems", filesystems_show),
    PROC_FILE("interrupts", interrupts_show),
    PROC_FILE("loadavg", show_loadavg),
    PROC_FILE("meminfo", show_meminfo),
    PROC_FILE("misc", misc_show),
    { .name = "mounts", .mode = S_IFLNK | 0777, .text = "self/mounts" },
    { .name = "net", .mode = S_IFLNK | 0777, .text = "self/net" },
    PROC_FILE("partitions", partitions_show),
    { .name = "self", .mode = S_IFLNK | 0777, .readlink = self_readlink },
    PROC_FILE("stat", show_stat),
    PROC_TEXT("swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"),
    PROC_DIR("sys", proc_sys_table),
#ifdef CONFIG_SYSVIPC
    PROC_DIR("sysvipc", sysvipc_table),
#endif
    { .name = "thread-self", .mode = S_IFLNK | 0777, .readlink = thread_self_readlink },
    PROC_DIR("tty", tty_table),
    PROC_FILE("uptime", show_uptime),
    PROC_FILE("version", show_version),
    PROC_FILE("vmstat", show_vmstat),
    { 0 },
};
