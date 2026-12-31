#include <nucleus/arch/process.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/net/socket.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/tty/tty.h>
#include "internal.h"

// /proc/PID

#define USER_TICK_NS (NSEC_PER_SEC / 100) // unit of times for programs
#define COPY_LIMIT   (2ULL << 20)

int proc_parse_number(cstr name) {
    i64 value = 0;

    if (!*name || (*name == '0' && name[1])) return -1;

    for (; *name; name++) {
        if (*name < '0' || *name > '9') return -1;

        value = value * 10 + (*name - '0');

        if (value > PID_MAX) return -1;
    }

    return value;
}

pid_t proc_next_pid(struct pid_namespace* ns, pid_t from) {
    struct task_struct* p;
    pid_t next = 0;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p) {
        pid_t nr = pid_nr_ns(p->tgid, ns);

        if (nr && nr >= from && (!next || nr < next))
            next = nr;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return next;
}

// Threads can be found here too, but are not listed
struct inode* proc_pid_lookup(struct super_block* sb, cstr name) {
    struct task_struct* task = find_get_task(pid_from_nr(proc_parse_number(name), sb->private_data));
    if (!task) return NULL;

    struct inode* inode = proc_new_inode(sb, &proc_pid_entry, task, FD_NONE);

    put_task_struct(task);

    return inode;
}

// State

static char state_letter(struct task_struct* task) {
    if (task->exit_state) return task->exit_state == EXIT_DEAD ? 'X' : 'Z';

    u32 state = task->state;

    if (state & __TASK_STOPPED) return 'T';
    if (state & __TASK_TRACED) return 't';
    if (state & TASK_INTERRUPTIBLE) return 'S';
    if (state & TASK_UNINTERRUPTIBLE) return task->flags & PF_KTHREAD ? 'S' : 'D';

    return 'R';
}

static cstr state_name(char letter) {
    switch (letter) {
    case 'R': return "R (running)";
    case 'S': return "S (sleeping)";
    case 'D': return "D (disk sleep)";
    case 'T': return "T (stopped)";
    case 't': return "t (tracing stop)";
    case 'Z': return "Z (zombie)";
    default: return "X (dead)";
    }
}

struct memory_use {
    u64 size, data, stack, code, libraries, shared;
    u64 resident, resident_shared;  // in pages
};

static void get_memory_use(struct mm_struct* mm, struct memory_use* use) {
    struct vm_area_struct* vma;

    memset(use, 0, sizeof(*use));
    mutex_lock(&mm->mmap_lock);

    list_for_each_entry(vma, &mm->mmap, node) {
        u64 size = vma->vm_end - vma->vm_start;

        use->size += size;

        if (vma->vm_flags & VM_GROWSDOWN)
            use->stack += size;
        else if ((vma->vm_flags & (VM_WRITE | VM_SHARED)) == VM_WRITE)
            use->data += size;
        else if ((vma->vm_flags & (VM_EXEC | VM_WRITE)) == VM_EXEC)
            use->libraries += size;

        if (!vma->vm_file) continue;

        for (u64 at = vma->vm_start; at < vma->vm_end; at += PAGE_SIZE) {
            u64 entry = vmm_get_entry_value(mm->pgd, at);

            if (entry && !(entry & PAGE_WRITE))
                use->resident_shared++;
        }
    }

    use->resident = vmm_get_resident(mm->pgd);
    use->code = ((mm->end_code + PAGE_SIZE - 1) & PAGE_MASK) - (mm->start_code & PAGE_MASK);
    use->libraries = use->libraries > use->code ? use->libraries - use->code : 0;
    mutex_unlock(&mm->mmap_lock);
}

static void show_name(struct seq_file* m, struct task_struct* task) {
    for (cstr c = task->comm; *c; c++) {
        if (*c == '\n')
            seq_puts(m, "\\n");
        else if (*c == '\\')
            seq_puts(m, "\\\\");
        else
            seq_putc(m, *c);
    }
}

static void show_cpu_list(struct seq_file* m, u64 mask) {
    bool first = true;

    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(mask >> cpu & 1)) continue;

        int last = cpu;

        while (last < 63 && (mask >> (last + 1) & 1))
            last++;

        seq_printf(m, first ? "%d" : ",%d", cpu);

        if (last > cpu)
            seq_printf(m, "-%d", last);

        first = false;
        cpu = last;
    }
}

// One number for each namespace, from that of this /proc down to that of the process
static void show_numbers(struct seq_file* m, cstr name, struct task_struct* task, struct pid_namespace* top, pid_t pid) {
    seq_puts(m, name);

    // It leaves its namespace when it is released
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for (int level = top->level; level <= task->pid_ns->level; level++) {
        struct pid_namespace* ns = task->pid_ns;

        while (ns->level > level)
            ns = ns->parent;

        seq_printf(m, "\t%d", pid_nr_ns(pid, ns));
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    seq_putc(m, '\n');
}

static int show_status(struct seq_file* m, struct task_struct* task) {
    struct pid_namespace* pid_ns = proc_pid_ns(m->file->inode);
    struct mm_struct* mm = get_task_mm(task);
    struct files_struct* files = get_task_files(task);
    struct fs_struct* fs = get_task_fs(task);
    struct user_namespace* ns = current->cred.user_ns;
    struct cred cred;
    sigset_t pending, shared, blocked, ignored = 0, caught = 0;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    pid_t parent = task->real_parent ? task->real_parent->tgid : 0;
    pid_t tracer = task->tracer ? task->tracer->tgid : 0;
    u32 threads = task->signal->nr_threads;
    pid_t pgrp = task->signal->pgrp, session = task->signal->session;

    cred = task->cred;
    pending = task->pending.signal;
    shared = task->signal->shared_pending.signal;
    blocked = task->blocked;

    for (int i = 0; task->sighand && i < NSIG; i++) {
        u64 handler = task->sighand->action[i].sa_handler;

        if (handler == SIG_IGN)
            ignored |= sigmask(i + 1);
        else if (handler != SIG_DFL)
            caught |= sigmask(i + 1);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    seq_puts(m, "Name:\t");
    show_name(m, task);
    seq_putc(m, '\n');

    if (fs) {
        seq_printf(m, "Umask:\t%04o\n", fs->umask);
        put_fs(fs);
    }

    seq_printf(m, "State:\t%s\n", state_name(state_letter(task)));
    seq_printf(m, "Tgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t%d\n", pid_nr_ns(task->tgid, pid_ns),
               pid_nr_ns(task->pid, pid_ns), pid_nr_ns(parent, pid_ns), pid_nr_ns(tracer, pid_ns));
    seq_printf(m, "Uid:\t%u\t%u\t%u\t%u\n", from_kuid_munged(ns, cred.uid), from_kuid_munged(ns, cred.euid),
               from_kuid_munged(ns, cred.suid), from_kuid_munged(ns, cred.fsuid));
    seq_printf(m, "Gid:\t%u\t%u\t%u\t%u\n", from_kgid_munged(ns, cred.gid), from_kgid_munged(ns, cred.egid),
               from_kgid_munged(ns, cred.sgid), from_kgid_munged(ns, cred.fsgid));
    seq_printf(m, "FDSize:\t%d\nGroups:\t", files ? VFS_MAX_FDS : 0);

    for (u32 i = 0; i < cred.ngroups; i++)
        seq_printf(m, "%u ", from_kgid_munged(ns, cred.groups[i]));

    seq_putc(m, '\n');
    show_numbers(m, "NStgid:", task, pid_ns, task->tgid);
    show_numbers(m, "NSpid:", task, pid_ns, task->pid);
    show_numbers(m, "NSpgid:", task, pid_ns, pgrp);
    show_numbers(m, "NSsid:", task, pid_ns, session);
    seq_printf(m, "Kthread:\t%d\n", task->flags & PF_KTHREAD ? 1 : 0);

    if (mm) {
        struct memory_use use;

        get_memory_use(mm, &use);
        seq_printf(m, "VmSize:\t%8llu kB\nVmLck:\t%8u kB\nVmRSS:\t%8llu kB\n", use.size / 1024, 0,
                   use.resident * PAGE_SIZE / 1024);
        seq_printf(m, "VmData:\t%8llu kB\nVmStk:\t%8llu kB\nVmExe:\t%8llu kB\nVmLib:\t%8llu kB\nVmSwap:\t%8u kB\n",
                   use.data / 1024, use.stack / 1024, use.code / 1024, use.libraries / 1024, 0);
        mmput(mm);
    }

    seq_printf(m, "Threads:\t%u\n", threads);
    seq_printf(m, "SigPnd:\t%016llx\nShdPnd:\t%016llx\nSigBlk:\t%016llx\nSigIgn:\t%016llx\nSigCgt:\t%016llx\n",
               pending, shared, blocked, ignored, caught);

    seq_printf(m, "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\nCapAmb:\t%016llx\n",
               cred.cap_inheritable, cred.cap_permitted, cred.cap_effective, cred.cap_bset, cred.cap_ambient);
    flags = lock_acquire_irqsave(&tasklist_lock);

    u32 filters = seccomp_filter_count(task);

    lock_release_irqrestore(&tasklist_lock, flags);
    seq_printf(m, "NoNewPrivs:\t%d\nSeccomp:\t%d\nSeccomp_filters:\t%u\n", task->no_new_privs, task->seccomp.mode, filters);

    u64 cpus = task->cpus_mask;

    seq_printf(m, "Cpus_allowed:\t%08x,%08x\nCpus_allowed_list:\t", (u32)(cpus >> 32), (u32)cpus);
    show_cpu_list(m, cpus);
    seq_printf(m, "\nvoluntary_ctxt_switches:\t%llu\nnonvoluntary_ctxt_switches:\t%llu\n", task->nvcsw, task->nivcsw);

    if (files)
        put_files(files);

    return 0;
}

static int show_uid_map(struct seq_file* m, struct task_struct* task) {
    show_id_map(m, task, false);

    return 0;
}

static int show_gid_map(struct seq_file* m, struct task_struct* task) {
    show_id_map(m, task, true);

    return 0;
}

static int write_uid_map(struct task_struct* task, char* text, usize size) {
    (void)size;

    return write_id_map(task, text, false);
}

static int write_gid_map(struct task_struct* task, char* text, usize size) {
    (void)size;

    return write_id_map(task, text, true);
}

static int show_setgroups(struct seq_file* m, struct task_struct* task) {
    seq_puts(m, task->cred.user_ns->setgroups_denied ? "deny\n" : "allow\n");

    return 0;
}

static int set_setgroups(struct task_struct* task, char* text, usize size) {
    (void)size;

    return write_setgroups(task, text);
}

// The fields are explained in proc_pid_stat(5)
static int write_stat(struct seq_file* m, struct task_struct* task, bool group) {
    struct mm_struct* mm = get_task_mm(task);
    struct memory_use use = { 0 };
    struct mm_struct none = { 0 };
    bool visible = ptrace_may_access(task, PTRACE_MODE_READ | PTRACE_MODE_FSCREDS);

    if (mm)
        get_memory_use(mm, &use);

    struct mm_struct* shown = mm && visible ? mm : &none;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct signal_struct* s = task->signal;
    u64 user = 0, system = 0, min_flt = 0, maj_flt = 0;
    sigset_t ignored = 0, caught = 0;
    struct task_struct* t;

    if (group) {
        user = s->utime;
        system = s->stime;
        min_flt = s->min_flt;
        maj_flt = s->maj_flt;
    }

    for_each_thread(task, t) {
        u64 u, k;

        if (!group && t != task) continue;

        account_cputime(t, &u, &k);
        user += u;
        system += k;
        min_flt += t->min_flt;
        maj_flt += t->maj_flt;
    }

    for (int i = 0; task->sighand && i < NSIG; i++) {
        u64 handler = task->sighand->action[i].sa_handler;

        if (handler == SIG_IGN)
            ignored |= sigmask(i + 1);
        else if (handler != SIG_DFL)
            caught |= sigmask(i + 1);
    }

    pid_t parent = task->real_parent ? task->real_parent->tgid : 0;
    pid_t pgrp = s->pgrp, session = s->session;
    u32 threads = s->nr_threads;
    u32 tty = s->tty ? encode_dev(tty_devnum(s->tty)) : 0;
    pid_t tty_pgrp = s->tty ? s->tty->pgrp : -1;
    u64 cutime = s->cutime, cstime = s->cstime, cmin_flt = s->cmin_flt, cmaj_flt = s->cmaj_flt;
    u64 pending = task->pending.signal, blocked = task->blocked;
    u64 rss_limit = s->rlim[RLIMIT_RSS].rlim_cur;

    lock_release_irqrestore(&tasklist_lock, flags);

    struct pid_namespace* ns = proc_pid_ns(m->file->inode);

    parent = pid_nr_ns(parent, ns);
    pgrp = pid_nr_ns(pgrp, ns);
    session = pid_nr_ns(session, ns);
    tty_pgrp = pid_nr_ns(tty_pgrp, ns);
    seq_printf(m, "%d (", pid_nr_ns(task->pid, ns));
    show_name(m, task);
    seq_printf(m, ") %c %d %d %d %u %d %u", state_letter(task), parent, pgrp, session, tty, tty_pgrp, task->flags);
    seq_printf(m, " %llu %llu %llu %llu", min_flt, cmin_flt, maj_flt, cmaj_flt);
    seq_printf(m, " %llu %llu %llu %llu", user / USER_TICK_NS, system / USER_TICK_NS, cutime / USER_TICK_NS,
               cstime / USER_TICK_NS);
    seq_printf(m, " %d %d %u 0 %llu", 20 + task->nice, task->nice, threads, task->start_time / USER_TICK_NS);
    seq_printf(m, " %llu %llu %llu", use.size, use.resident, rss_limit);
    seq_printf(m, " %llu %llu %llu 0 0", shown->start_code, shown->end_code, shown->start_stack);
    seq_printf(m, " %llu %llu %llu %llu 0 0 0", pending & 0x7FFFFFFF, blocked & 0x7FFFFFFF, ignored & 0x7FFFFFFF,
               caught & 0x7FFFFFFF);
    seq_printf(m, " %d %u 0 0 0 0 0", task->exit_signal, task->cpu);
    seq_printf(m, " %llu %llu %llu %llu %llu %llu %llu", shown->start_data, shown->end_data, shown->start_brk,
               shown->arg_start, shown->arg_end, shown->env_start, shown->env_end);
    seq_printf(m, " %d\n", visible ? task->exit_code : 0);

    if (mm)
        mmput(mm);

    return 0;
}

static int show_stat(struct seq_file* m, struct task_struct* task) {
    return write_stat(m, task, true);
}

static int show_thread_stat(struct seq_file* m, struct task_struct* task) {
    return write_stat(m, task, false);
}

static int show_personality(struct seq_file* m, struct task_struct* task) {
    seq_printf(m, "%08x\n", task->personality);

    return 0;
}

static int show_statm(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    struct memory_use use = { 0 };

    if (mm) {
        get_memory_use(mm, &use);
        mmput(mm);
    }

    seq_printf(m, "%llu %llu %llu %llu 0 %llu 0\n", use.size / PAGE_SIZE, use.resident, use.resident_shared,
               use.code / PAGE_SIZE, (use.data + use.stack) / PAGE_SIZE);

    return 0;
}

static int show_comm(struct seq_file* m, struct task_struct* task) {
    seq_puts(m, task->comm);
    seq_putc(m, '\n');

    return 0;
}

static int write_comm(struct task_struct* task, char* text, usize size) {
    (void)size;

    if (task->tgid != current->tgid) return -EINVAL;

    set_task_comm(task, text);

    return 0;
}

static int show_limits(struct seq_file* m, struct task_struct* task) {
    static const struct {
        cstr name, unit;
    } names[RLIM_NLIMITS] = {
        { "Max cpu time", "seconds" }, { "Max file size", "bytes" }, { "Max data size", "bytes" },
        { "Max stack size", "bytes" }, { "Max core file size", "bytes" }, { "Max resident set", "bytes" },
        { "Max processes", "processes" }, { "Max open files", "files" }, { "Max locked memory", "bytes" },
        { "Max address space", "bytes" }, { "Max file locks", "locks" }, { "Max pending signals", "signals" },
        { "Max msgqueue size", "bytes" }, { "Max nice priority", "" }, { "Max realtime priority", "" },
        { "Max realtime timeout", "us" },
    };

    seq_printf(m, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");

    for (int i = 0; i < RLIM_NLIMITS; i++) {
        struct rlimit limit = task->signal->rlim[i];
        char soft[24] = "unlimited", hard[24] = "unlimited";

        if (limit.rlim_cur != RLIM_INFINITY)
            snprintf(soft, sizeof(soft), "%llu", limit.rlim_cur);
        if (limit.rlim_max != RLIM_INFINITY)
            snprintf(hard, sizeof(hard), "%llu", limit.rlim_max);

        seq_printf(m, "%-25s %-20s %-20s %-10s\n", names[i].name, soft, hard, names[i].unit);
    }

    return 0;
}

static int show_oom_score_adj(struct seq_file* m, struct task_struct* task) {
    seq_printf(m, "%d\n", task->signal->oom_score_adj);

    return 0;
}

static int write_oom_score_adj(struct task_struct* task, char* text, usize size) {
    (void)size;

    bool negative = *text == '-';
    int value = 0;

    text += negative;

    if (*text < '0' || *text > '9') return -EINVAL;

    for (; *text >= '0' && *text <= '9' && value <= 1000; text++)
        value = value * 10 + (*text - '0');

    if (value > 1000 || (*text && *text != '\n')) return -EINVAL;

    if (negative)
        value = -value;

    // Only user 0 may make a process safer
    if (value < task->signal->oom_score_adj && !capable(CAP_SYS_RESOURCE)) return -EACCES;

    task->signal->oom_score_adj = value;

    return 0;
}

static int show_oom_score(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    i64 points = 0;

    if (mm) {
        points = vmm_get_resident(mm->pgd) * 1000 / (pmm_get_total_memory() / PAGE_SIZE);
        mmput(mm);
    }

    // Like Linux: 0 to 2000, with 667 for a process without memory or changes
    points = (1000 + points + task->signal->oom_score_adj) * 2 / 3;
    seq_printf(m, "%lld\n", points < 0 ? 0 : points);

    return 0;
}

static int show_syscall(struct seq_file* m, struct task_struct* task) {
    interrupt_frame_t* regs = task_pt_regs(task);

    if (!task->mm || task->state == TASK_RUNNING || task->on_cpu) {
        seq_puts(m, "running\n");
        return 0;
    }

    if (regs->vector != VECTOR_SYSCALL) {
        seq_printf(m, "-1 0x%llx 0x%llx\n", regs->rsp, regs->rip);
        return 0;
    }

    u64 args[6];

    arch_syscall_args(task, args);
    seq_printf(m, "%d 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n", (int)regs->error, args[0], args[1],
               args[2], args[3], args[4], args[5], regs->rsp, regs->rip);

    return 0;
}

// Memory

static int show_range(struct seq_file* m, struct mm_struct* mm, u64 start, u64 end) {
    u8 buf[256];

    if (end - start > COPY_LIMIT)
        end = start + COPY_LIMIT;

    while (start < end && !m->overflow) {
        usize size = end - start < sizeof(buf) ? end - start : sizeof(buf);
        usize done = access_remote_vm(mm, start, buf, size, false, false);

        seq_write(m, buf, done);

        if (done < size) break;

        start += done;
    }

    return 0;
}

static int show_cmdline(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    if (!mm) return 0;

    u8 last = 0;

    if (mm->env_end) {
        show_range(m, mm, mm->arg_start, mm->arg_end);

        // Programs that change their title write over the end, into the
        // environment
        if (access_remote_vm(mm, mm->arg_end - 1, &last, 1, false, false) == 1 && last) {
            for (u64 at = mm->arg_end; at < mm->env_end && !m->overflow; at++) {
                if (access_remote_vm(mm, at, &last, 1, false, false) != 1 || !last) break;

                seq_putc(m, last);
            }
        }
    }

    mmput(mm);

    return 0;
}

static int show_environ(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    if (!mm) return 0;

    if (mm->env_end)
        show_range(m, mm, mm->env_start, mm->env_end);

    mmput(mm);

    return 0;
}

static int show_auxv(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    if (!mm) return 0;

    seq_write(m, mm->auxv, mm_is_ia32(mm) ? sizeof(mm->auxv) / 2 : sizeof(mm->auxv));
    mmput(mm);

    return 0;
}

struct shown_area {
    u64 start, end, flags, offset;
    struct file* file;
};

static void show_area(struct seq_file* m, struct mm_struct* mm, struct shown_area* area) {
    char line[128];
    struct inode* inode = area->file ? area->file->inode : NULL;
    u32 dev = inode && inode->sb ? inode->sb->dev : 0;
    int width = snprintf(line, sizeof(line), "%08llx-%08llx %c%c%c%c %08llx %02x:%02x %llu", area->start, area->end,
                         area->flags & VM_READ ? 'r' : '-', area->flags & VM_WRITE ? 'w' : '-',
                         area->flags & VM_EXEC ? 'x' : '-', area->flags & VM_SHARED ? 's' : 'p',
                         area->file ? area->offset : 0, MAJOR(dev), MINOR(dev), inode ? inode->ino : 0);
    cstr name = NULL;

    if (area->start <= mm->brk && area->end >= mm->start_brk && !area->file)
        name = "[heap]";
    else if (area->start <= mm->start_stack && area->end >= mm->start_stack)
        name = "[stack]";

    seq_puts(m, line);

    if (area->file || name) {
        for (seq_putc(m, ' '); width < 72; width++)
            seq_putc(m, ' ');

        if (area->file)
            seq_path(m, &area->file->path);
        else
            seq_puts(m, name);
    }

    seq_putc(m, '\n');
}

static int show_maps(struct seq_file* m, struct task_struct* task) {
    struct mm_struct* mm = get_task_mm(task);
    if (!mm) return 0;

    // Names cannot be looked up with mmap_lock held
    struct vm_area_struct* vma;
    struct shown_area* areas = NULL;
    usize count = 0, room = 0;

    do {
        kvfree(areas);
        room = mm->map_count + 8;
        areas = kvmalloc(room * sizeof(*areas));

        if (!areas) {
            mmput(mm);
            return -ENOMEM;
        }

        mutex_lock(&mm->mmap_lock);

        if (mm->map_count <= room) {
            list_for_each_entry(vma, &mm->mmap, node) {
                areas[count++] = (struct shown_area) {
                    vma->vm_start, vma->vm_end, vma->vm_flags, vma->vm_pgoff * PAGE_SIZE,
                    vma->vm_file ? get_file(vma->vm_file) : NULL,
                };
            }

            room = 0;
        }

        mutex_unlock(&mm->mmap_lock);
    } while (room);

    for (usize i = 0; i < count; i++) {
        show_area(m, mm, &areas[i]);
        fput(areas[i].file);
    }

    kvfree(areas);
    mmput(mm);

    return 0;
}

// The position in this file is the address
static ssize_t mem_access(struct file* file, void* buf, usize count, off_t* pos, bool write) {
    struct mm_struct* mm = file->private_data;

    if (!mm || !count || !mm_tryget(mm)) return 0;

    usize done = access_remote_vm(mm, *pos, buf, count, write, true);

    mmput(mm);

    *pos += done;

    return done ? (ssize_t)done : -EIO;
}

static ssize_t mem_read(struct file* file, void* buf, usize count, off_t* pos) {
    return mem_access(file, buf, count, pos, false);
}

static ssize_t mem_write(struct file* file, const void* buf, usize count, off_t* pos) {
    return mem_access(file, (void*)buf, count, pos, true);
}

static int mem_open(struct inode* inode, struct file* file) {
    struct task_struct* task = proc_get_task(inode);
    if (!task) return -ESRCH;

    bool allowed = ptrace_may_access(task, PTRACE_MODE_ATTACH | PTRACE_MODE_FSCREDS);

    if (allowed) {
        struct mm_struct* mm = get_task_mm(task);

        // An open file must not keep the memory of a process
        file->private_data = mm_pin(mm);
        mmput(mm);
    }

    put_task_struct(task);

    return allowed ? 0 : -EACCES;
}

static void mem_release(struct inode* inode, struct file* file) {
    (void)inode;

    mm_unpin(file->private_data);
}

static off_t mem_llseek(struct file* file, off_t offset, int whence) {
    if (whence == SEEK_CUR)
        offset += file->pos;
    else if (whence != SEEK_SET)
        return -EINVAL;

    return file->pos = offset;
}

static const struct file_operations mem_fops = {
    .open = mem_open,
    .release = mem_release,
    .read = mem_read,
    .write = mem_write,
    .llseek = mem_llseek,
};

static int show_mounts(struct seq_file* m, struct task_struct* task) {
    mounts_show(m, task, false);

    return 0;
}

static int show_mountinfo(struct seq_file* m, struct task_struct* task) {
    mounts_show(m, task, true);

    return 0;
}

// Links to objects. vfs_lock is held.

static int cwd_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    struct fs_struct* fs = get_task_fs(task);
    if (!fs) return -ENOENT;

    *out = fs->pwd;
    path_get(out);
    put_fs(fs);

    return 0;
}

static int root_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    struct fs_struct* fs = get_task_fs(task);
    if (!fs) return -ENOENT;

    *out = fs->root;
    path_get(out);
    put_fs(fs);

    return 0;
}

static int exe_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool found = task->mm && task->mm->exe_file;

    if (found) {
        *out = task->mm->exe_file->path;
        path_get(out);
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return found ? 0 : -ENOENT;
}

// Namespaces

static int user_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWUSER, out);
}

static int uts_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWUTS, out);
}

static int mnt_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWNS, out);
}

static int pid_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWPID, out);
}

static int net_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWNET, out);
}

#ifdef CONFIG_SYSVIPC
static int ipc_ns_link(struct task_struct* task, int fd, struct path* out) {
    (void)fd;

    return ns_get_path(task, CLONE_NEWIPC, out);
}
#endif

static const struct proc_entry ns_table[] = {
#ifdef CONFIG_SYSVIPC
    { .name = "ipc", .mode = S_IFLNK | 0777, .get_link = ipc_ns_link },
#endif
    { .name = "net", .mode = S_IFLNK | 0777, .get_link = net_ns_link },
    { .name = "pid", .mode = S_IFLNK | 0777, .get_link = pid_ns_link },
    { .name = "mnt", .mode = S_IFLNK | 0777, .get_link = mnt_ns_link },
    { .name = "user", .mode = S_IFLNK | 0777, .get_link = user_ns_link },
    { .name = "uts", .mode = S_IFLNK | 0777, .get_link = uts_ns_link },
    { 0 },
};

// Threads

static struct task_struct* get_thread(struct inode* dir, pid_t nr) {
    struct task_struct* task = find_get_task(pid_from_nr(nr, proc_pid_ns(dir)));

    if (task && task->tgid != PROC_I(dir)->pid) {
        put_task_struct(task);
        return NULL;
    }

    return task;
}

static const struct proc_entry thread_entry;

static int task_lookup(struct inode* dir, cstr name, struct inode** out) {
    struct task_struct* task = get_thread(dir, proc_parse_number(name));
    if (!task) return -ENOENT;

    *out = proc_new_inode(dir->sb, &thread_entry, task, FD_NONE);
    put_task_struct(task);

    return *out ? 0 : -ENOMEM;
}

static int task_iterate(struct file* file, struct dirent* out) {
    if (proc_dot_entries(file, out)) return 1;

    struct task_struct* task = proc_get_task(file->inode);
    if (!task) return 0;

    struct task_struct* t;
    pid_t next = 0;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_thread(task, t) {
        pid_t nr = pid_nr_ns(t->pid, proc_pid_ns(file->inode));

        if (nr >= file->pos - 2 && (!next || nr < next))
            next = nr;
    }

    lock_release_irqrestore(&tasklist_lock, flags);
    put_task_struct(task);

    if (!next) return 0;

    char name[16];

    snprintf(name, sizeof(name), "%d", next);

    return proc_dirent(file, out, name, S_IFDIR, next + 3);
}

static const struct inode_operations task_iops = { .lookup = task_lookup, .revalidate = proc_task_revalidate };
static const struct file_operations task_fops = { .iterate = task_iterate };

static const struct proc_entry net_table[] = {
#ifdef CONFIG_INET
    PROC_FILE("arp", arp_seq_show),
    PROC_FILE("dev", dev_seq_show),
    PROC_FILE("dev_mcast", dev_mcast_seq_show),
    PROC_FILE("icmp", icmp_seq_show),
    PROC_FILE("igmp", igmp_seq_show),
#ifdef CONFIG_PACKET
    PROC_FILE("packet", packet_seq_show),
#endif
    PROC_FILE("raw", raw_seq_show),
    PROC_FILE("route", route_seq_show),
    PROC_FILE("snmp", snmp_seq_show),
    PROC_FILE("tcp", tcp_seq_show),
    PROC_FILE("udp", udp_seq_show),
#ifdef CONFIG_IPV6
    PROC_FILE("icmp6", icmp6_seq_show),
    PROC_FILE("if_inet6", if_inet6_seq_show),
    PROC_FILE("igmp6", igmp6_seq_show),
    PROC_FILE("ipv6_route", ipv6_route_seq_show),
    PROC_FILE("raw6", raw6_seq_show),
    PROC_FILE("snmp6", snmp6_seq_show),
    PROC_FILE("sockstat6", inet6_sockstat_show),
    PROC_FILE("tcp6", tcp6_seq_show),
    PROC_FILE("udp6", udp6_seq_show),
#endif
#endif
#ifdef CONFIG_NETLINK
    { .name = "netlink", .mode = S_IFREG | 0444, .show = netlink_seq_show },
#endif
    { .name = "sockstat", .mode = S_IFREG | 0444, .show = sockstat_show },
#ifdef CONFIG_UNIX
    { .name = "unix", .mode = S_IFREG | 0444, .show = unix_seq_show },
#endif
    { 0 },
};

// What processes and threads have in common
#define COMMON_ENTRIES \
    { .name = "auxv", .mode = S_IFREG | 0400, .show_task = show_auxv, .is_private = true }, \
    { .name = "cmdline", .mode = S_IFREG | 0444, .show_task = show_cmdline }, \
    { .name = "comm", .mode = S_IFREG | 0644, .show_task = show_comm, .write = write_comm }, \
    { .name = "cwd", .mode = S_IFLNK | 0777, .get_link = cwd_link }, \
    { .name = "environ", .mode = S_IFREG | 0400, .show_task = show_environ, .is_private = true }, \
    { .name = "exe", .mode = S_IFLNK | 0777, .get_link = exe_link }, \
    { .name = "fd", .mode = S_IFDIR | 0500, .iops = &proc_fd_iops, .fops = &proc_fd_fops }, \
    { .name = "fdinfo", .mode = S_IFDIR | 0555, .iops = &proc_fdinfo_iops, .fops = &proc_fdinfo_fops }, \
    { .name = "gid_map", .mode = S_IFREG | 0644, .show_task = show_gid_map, .write = write_gid_map }, \
    { .name = "limits", .mode = S_IFREG | 0444, .show_task = show_limits }, \
    { .name = "maps", .mode = S_IFREG | 0444, .show_task = show_maps, .is_private = true }, \
    { .name = "mem", .mode = S_IFREG | 0600, .fops = &mem_fops }, \
    { .name = "mountinfo", .mode = S_IFREG | 0444, .show_task = show_mountinfo }, \
    { .name = "mounts", .mode = S_IFREG | 0444, .show_task = show_mounts }, \
    { .name = "net", .mode = S_IFDIR | 0555, .children = net_table }, \
    { .name = "ns", .mode = S_IFDIR | 0511, .children = ns_table }, \
    { .name = "oom_score", .mode = S_IFREG | 0444, .show_task = show_oom_score }, \
    { .name = "oom_score_adj", .mode = S_IFREG | 0644, .show_task = show_oom_score_adj, \
      .write = write_oom_score_adj }, \
    { .name = "personality", .mode = S_IFREG | 0400, .show_task = show_personality, .is_private = true }, \
    { .name = "root", .mode = S_IFLNK | 0777, .get_link = root_link }, \
    { .name = "setgroups", .mode = S_IFREG | 0644, .show_task = show_setgroups, .write = set_setgroups }, \
    { .name = "statm", .mode = S_IFREG | 0444, .show_task = show_statm }, \
    { .name = "status", .mode = S_IFREG | 0444, .show_task = show_status }, \
    { .name = "syscall", .mode = S_IFREG | 0400, .show_task = show_syscall, .is_private = true }, \
    { .name = "uid_map", .mode = S_IFREG | 0644, .show_task = show_uid_map, .write = write_uid_map }, \
    { .name = "wchan", .mode = S_IFREG | 0444, .text = "0" }

static const struct proc_entry thread_table[] = {
    COMMON_ENTRIES,
    { .name = "stat", .mode = S_IFREG | 0444, .show_task = show_thread_stat },
    { 0 },
};

static const struct proc_entry pid_table[] = {
    COMMON_ENTRIES,
    { .name = "stat", .mode = S_IFREG | 0444, .show_task = show_stat },
    { .name = "task", .mode = S_IFDIR | 0555, .iops = &task_iops, .fops = &task_fops },
    { 0 },
};

static const struct proc_entry thread_entry = { .name = "", .mode = S_IFDIR | 0555, .children = thread_table };
const struct proc_entry proc_pid_entry = { .name = "", .mode = S_IFDIR | 0555, .children = pid_table };
