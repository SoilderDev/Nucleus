#include <nucleus/acpi/acpi.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/random.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/smp/smp.h>
#include <nucleus/stdio.h>
#include <nucleus/dev/device.h>
#include <nucleus/util/workqueue.h>
#include <generated/version.h>
#include "internal.h"

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

#define PR_GET_DUMPABLE     3
#define PR_SET_PDEATHSIG    1
#define PR_GET_PDEATHSIG    2
#define PR_SET_DUMPABLE     4
#define PR_SET_NAME         15
#define PR_GET_NAME         16
#define PR_GET_SECCOMP       21
#define PR_SET_SECCOMP       22
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39

#define GRND_NONBLOCK 1
#define GRND_RANDOM   2
#define GRND_INSECURE 4

#define LINUX_REBOOT_MAGIC1  0xFEE1DEAD
#define LINUX_REBOOT_MAGIC2  672274793
#define LINUX_REBOOT_MAGIC2A 85072278
#define LINUX_REBOOT_MAGIC2B 369367448
#define LINUX_REBOOT_MAGIC2C 537993216
#define LINUX_REBOOT_CMD_RESTART   0x01234567
#define LINUX_REBOOT_CMD_HALT      0xCDEF0123
#define LINUX_REBOOT_CMD_CAD_ON    0x89ABCDEF
#define LINUX_REBOOT_CMD_CAD_OFF   0x00000000
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321FEDC

struct utsname {
    char sysname[UTS_LENGTH + 1];
    char nodename[UTS_LENGTH + 1];
    char release[UTS_LENGTH + 1];
    char version[UTS_LENGTH + 1];
    char machine[UTS_LENGTH + 1];
    char domainname[UTS_LENGTH + 1];
};

#ifdef CONFIG_UNAME_LINUX
#define SYSNAME "Linux"
#else
#define SYSNAME "Nucleus"
#endif

// C libraries take the release for the version of the Linux interface. The two names that can
// change are in the namespace.
static const struct utsname uts = {
    .sysname = SYSNAME,
    .release = "6.6.0-nucleus",
    .version = "v" VER_STRING "(" VER_NAME ")  SMP " VER_BUILD,
    .machine = "x86_64",
};

static mutex_t uts_lock = MUTEX_INIT;

SYSCALL_DEFINE1(uname, struct utsname*, user) {
    struct utsname copy = uts;

    mutex_lock(&uts_lock);
    memcpy(copy.nodename, current->nsproxy->uts_ns->nodename, sizeof(copy.nodename));
    memcpy(copy.domainname, current->nsproxy->uts_ns->domainname, sizeof(copy.domainname));
    mutex_unlock(&uts_lock);

    return copy_to_user(user, &copy, sizeof(copy)) ? -EFAULT : 0;
}

static char* uts_field(enum uts_name which) {
    struct uts_namespace* ns = current->nsproxy->uts_ns;
    char* const fields[] = { (char*)uts.sysname, ns->nodename, (char*)uts.release, (char*)uts.version, ns->domainname };

    return fields[which];
}

void uts_get(enum uts_name which, char out[UTS_LENGTH + 1]) {
    mutex_lock(&uts_lock);
    memcpy(out, uts_field(which), UTS_LENGTH + 1);
    mutex_unlock(&uts_lock);
}

void uts_set(enum uts_name which, cstr name, usize length) {
    char value[UTS_LENGTH + 1] = { 0 };

    memcpy(value, name, length < UTS_LENGTH ? length : UTS_LENGTH);
    mutex_lock(&uts_lock);
    memcpy(uts_field(which), value, sizeof(value));
    mutex_unlock(&uts_lock);
}

void uts_copy_names(struct uts_namespace* from, struct uts_namespace* to) {
    mutex_lock(&uts_lock);
    memcpy(to->nodename, from->nodename, sizeof(to->nodename));
    memcpy(to->domainname, from->domainname, sizeof(to->domainname));
    mutex_unlock(&uts_lock);
}

static i64 set_name(enum uts_name which, const char* user, int length) {
    char name[UTS_LENGTH];

    if (!ns_capable(current->nsproxy->uts_ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    if (length < 0 || length > UTS_LENGTH) return -EINVAL;
    if (copy_from_user(name, user, length)) return -EFAULT;

    uts_set(which, name, length);

    return 0;
}

SYSCALL_DEFINE2(sethostname, const char*, name, int, length) {
    return set_name(UTS_NODENAME, name, length);
}

SYSCALL_DEFINE2(setdomainname, const char*, name, int, length) {
    return set_name(UTS_DOMAINNAME, name, length);
}

struct sysinfo {
    i64 uptime;
    u64 loads[3];
    u64 totalram, freeram, sharedram, bufferram;
    u64 totalswap, freeswap;
    u16 procs;
    u16 pad;
    u64 totalhigh, freehigh;
    u32 mem_unit;
};

_Static_assert(sizeof(struct sysinfo) == 112, "bad sysinfo layout");

SYSCALL_DEFINE1(sysinfo, struct sysinfo*, user) {
    struct sysinfo info;
    struct task_struct* p;

    memset(&info, 0, sizeof(info));
    info.uptime = (ktime_get_ns() + NSEC_PER_SEC - 1) / NSEC_PER_SEC;
    info.totalram = pmm_get_total_memory();
    info.freeram = pmm_get_free_memory();
    info.mem_unit = 1;

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for_each_process(p)
        info.procs += p->signal->nr_threads;

    lock_release_irqrestore(&tasklist_lock, flags);

    for (int i = 0; i < 3; i++)
        info.loads[i] = load_averages[i] << (16 - LOAD_SHIFT);

    if (in_ia32_syscall()) {
        // The numbers have to fit
        u32 out[16] = { [0] = info.uptime, [1] = info.loads[0], [2] = info.loads[1], [3] = info.loads[2],
                        [4] = info.totalram / PAGE_SIZE, [5] = info.freeram / PAGE_SIZE, [10] = info.procs,
                        [13] = PAGE_SIZE };

        return copy_to_user(user, out, sizeof(out)) ? -EFAULT : 0;
    }

    return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
}

// Resource limits

static i64 do_prlimit(struct task_struct* task, u32 resource, const struct rlimit* new_limit, struct rlimit* old) {
    if (resource >= RLIM_NLIMITS) return -EINVAL;

    struct rlimit* slot = &task->signal->rlim[resource];

    if (new_limit) {
        if (new_limit->rlim_cur > new_limit->rlim_max) return -EINVAL;
        if (resource == RLIMIT_NOFILE && new_limit->rlim_max > VFS_MAX_FDS) return -EPERM;
    }

    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    i64 result = new_limit && new_limit->rlim_max > slot->rlim_max && !capable(CAP_SYS_RESOURCE) ? -EPERM : 0;

    if (!result) {
        if (old)
            *old = *slot;

        if (new_limit)
            *slot = *new_limit;
    }

    lock_release_irqrestore(&tasklist_lock, flags);

    return result;
}

SYSCALL_DEFINE2(getrlimit, u32, resource, struct rlimit*, user) {
    struct rlimit limit;
    i64 result = do_prlimit(current, resource, NULL, &limit);

    return result ? result : copy_to_user(user, &limit, sizeof(limit)) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(setrlimit, u32, resource, const struct rlimit*, user) {
    struct rlimit limit;

    if (copy_from_user(&limit, user, sizeof(limit))) return -EFAULT;

    return do_prlimit(current, resource, &limit, NULL);
}

SYSCALL_DEFINE4(prlimit64, pid_t, pid, u32, resource, const struct rlimit*, user, struct rlimit*, user_old) {
    struct rlimit limit, old;

    if (user && copy_from_user(&limit, user, sizeof(limit))) return -EFAULT;

    struct task_struct* task = pid ? find_get_task_by_vpid(pid) : get_task_struct(current);
    if (!task) return -ESRCH;

    struct cred* self = &current->cred;
    struct cred* cred = &task->cred;
    bool allowed = task == current || ns_capable(cred->user_ns, CAP_SYS_RESOURCE) ||
                   (self->uid == cred->uid && self->uid == cred->euid && self->uid == cred->suid &&
                    self->gid == cred->gid && self->gid == cred->egid && self->gid == cred->sgid);

    i64 result = allowed ? do_prlimit(task, resource, user ? &limit : NULL, &old) : -EPERM;

    put_task_struct(task);

    if (!result && user_old && copy_to_user(user_old, &old, sizeof(old))) return -EFAULT;

    return result;
}

// Resource use

struct usage {
    u64 user, system;
    u64 min_flt, maj_flt;
    u64 nvcsw, nivcsw;
};

static void add_thread(struct usage* sum, struct task_struct* task) {
    u64 user, system;

    account_cputime(task, &user, &system);
    sum->user += user;
    sum->system += system;
    sum->min_flt += task->min_flt;
    sum->maj_flt += task->maj_flt;
    sum->nvcsw += task->nvcsw;
    sum->nivcsw += task->nivcsw;
}

static void get_usage(int who, struct usage* sum) {
    struct signal_struct* s = current->signal;
    struct task_struct* t;
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    memset(sum, 0, sizeof(*sum));

    if (who == RUSAGE_CHILDREN) {
        *sum = (struct usage) { s->cutime, s->cstime, s->cmin_flt, s->cmaj_flt, s->cnvcsw, s->cnivcsw };
    } else if (who == RUSAGE_THREAD) {
        add_thread(sum, current);
    } else {
        *sum = (struct usage) { s->utime, s->stime, s->min_flt, s->maj_flt, s->nvcsw, s->nivcsw };

        for_each_thread(current, t)
            add_thread(sum, t);
    }

    lock_release_irqrestore(&tasklist_lock, flags);
}

SYSCALL_DEFINE2(getrusage, int, who, struct rusage*, user) {
    struct usage sum;
    struct rusage out;

    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) return -EINVAL;

    get_usage(who, &sum);
    memset(&out, 0, sizeof(out));
    out.ru_utime = ns_to_timeval(sum.user);
    out.ru_stime = ns_to_timeval(sum.system);
    out.ru_minflt = sum.min_flt;
    out.ru_majflt = sum.maj_flt;
    out.ru_nvcsw = sum.nvcsw;
    out.ru_nivcsw = sum.nivcsw;

    return put_user_words(user, &out, sizeof(out) / sizeof(i64));
}

SYSCALL_DEFINE1(times, i64*, user) {
    const u64 tick = NSEC_PER_SEC / 100; // USER_HZ

    if (user) {
        struct usage self, children;

        get_usage(RUSAGE_SELF, &self);
        get_usage(RUSAGE_CHILDREN, &children);

        i64 out[4] = { self.user / tick, self.system / tick, children.user / tick, children.system / tick };

        if (put_user_words(user, out, 4)) return -EFAULT;
    }

    return ktime_get_ns() / tick;
}

SYSCALL_DEFINE5(prctl, int, option, u64, arg2, u64, arg3, u64, arg4, u64, arg5) {
    char name[TASK_COMM_LEN] = { 0 };

    switch (option) {
    case PR_SET_PDEATHSIG:
        if (arg2 > NSIG) return -EINVAL;
        current->pdeath_signal = arg2;
        return 0;
    case PR_GET_PDEATHSIG:
        return put_user((int)current->pdeath_signal, (int*)arg2) ? -EFAULT : 0;
    case PR_SET_NAME:
        if (strncpy_from_user(name, (const char*)arg2, TASK_COMM_LEN - 1) < 0) return -EFAULT;
        name[TASK_COMM_LEN - 1] = '\0';
        set_task_comm(current, name);
        return 0;
    case PR_GET_NAME:
        return copy_to_user((void*)arg2, current->comm, TASK_COMM_LEN) ? -EFAULT : 0;
    case PR_GET_DUMPABLE:
        return current->mm->dumpable;
    case PR_SET_DUMPABLE:
        if (arg2 > 1) return -EINVAL;
        current->mm->dumpable = arg2;
        return 0;
    case PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1 || arg3 || arg4 || arg5) return -EINVAL;
        current->no_new_privs = true;
        return 0;
    case PR_GET_NO_NEW_PRIVS:
        if (arg2 || arg3 || arg4 || arg5) return -EINVAL;
        return current->no_new_privs;
    case PR_SET_SECCOMP:
        return prctl_set_seccomp(arg2, (const void*)arg3);
    case PR_GET_SECCOMP:
        return current->seccomp.mode;
    case PR_SET_CHILD_SUBREAPER:
        current->signal->child_subreaper = arg2;
        return 0;
    case PR_GET_CHILD_SUBREAPER:
        return put_user((int)current->signal->child_subreaper, (int*)arg2) ? -EFAULT : 0;
    default:
        return cred_prctl(option, arg2, arg3, arg4, arg5);
    }
}

// Only the native personality exists. Debuggers turn off random addresses.
SYSCALL_DEFINE1(personality, u32, persona) {
    u32 old = current->personality;

    if (persona == 0xFFFFFFFF) return old;
    if (persona & ~ADDR_NO_RANDOMIZE) return -EINVAL;

    current->personality = persona;

    return old;
}

SYSCALL_DEFINE3(getrandom, void*, user, usize, count, u32, flags) {
    u8 buf[256];
    usize done = 0;

    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -EINVAL;
    if ((flags & (GRND_RANDOM | GRND_INSECURE)) == (GRND_RANDOM | GRND_INSECURE)) return -EINVAL;

    if (count > MAX_RW_COUNT)
        count = MAX_RW_COUNT;

    while (done < count) {
        usize chunk = count - done < sizeof(buf) ? count - done : sizeof(buf);

        get_random_bytes(buf, chunk);

        usize missing = copy_to_user((u8*)user + done, buf, chunk);

        done += chunk - missing;

        if (missing) return done ? (i64)done : -EFAULT;
        if (signal_pending(current) && done < count) break;

        cond_resched();
    }

    return done;
}

static bool restart_on_cad = true;

static void restart(struct work_struct* work) {
    (void)work;

    device_shutdown(SYSTEM_RESTART);
    pr_notice("reboot: restarting system\n");
    acpi_reboot();
}

void ctrl_alt_del(void) {
    static struct work_struct work = { .func = restart };

    // Devices cannot be shut down in the interrupt of the keyboard
    if (restart_on_cad) {
        schedule_work(&work);
        return;
    }

    struct task_struct* init = find_get_task(1);

    if (init) {
        send_sig(SIGINT, init, true);
        put_task_struct(init);
    }
}

SYSCALL_DEFINE4(reboot, u32, magic1, u32, magic2, u32, cmd, void*, arg) {
    (void)arg;

    if (!capable(CAP_SYS_BOOT)) return -EPERM;

    if (magic1 != LINUX_REBOOT_MAGIC1 ||
        (magic2 != LINUX_REBOOT_MAGIC2 && magic2 != LINUX_REBOOT_MAGIC2A &&
         magic2 != LINUX_REBOOT_MAGIC2B && magic2 != LINUX_REBOOT_MAGIC2C)) return -EINVAL;

    switch (cmd) {
    case LINUX_REBOOT_CMD_RESTART:
        restart(NULL);
        return -EIO;
    case LINUX_REBOOT_CMD_POWER_OFF:
    case LINUX_REBOOT_CMD_HALT:
        device_shutdown(cmd == LINUX_REBOOT_CMD_HALT ? SYSTEM_HALT : SYSTEM_POWER_OFF);

        // Without ACPI, halting is the best that can be done
        if (cmd == LINUX_REBOOT_CMD_POWER_OFF) {
            pr_notice("reboot: power down\n");
            acpi_poweroff();
        }

        pr_notice("reboot: system halted\n");
        smp_stop_others();
        cpu_halt_forever();
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:
        restart_on_cad = cmd == LINUX_REBOOT_CMD_CAD_ON;
        return 0;
    default:
        return -EINVAL;
    }
}
