#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/posix_timer.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))
#define MAX_SCRIPT_DEPTH 4
#define MAX_ARG_COUNT 0x7FFFFFFF

extern u64 hhdm_offset;

int kernel_read(struct file* file, void* buf, usize count, off_t pos) {
    while (count) {
        ssize_t done = file->f_op && file->f_op->read ? file->f_op->read(file, buf, count, &pos) : -ENOEXEC;

        if (done < 0) return done;
        if (!done) return -EIO;

        buf = (u8*)buf + done;
        count -= done;
    }

    return 0;
}

static u8* arg_byte(struct linux_binprm* bprm, u64 pos) {
    u64* page = &bprm->pages[pos / PAGE_SIZE];

    if (!*page)
        *page = (u64)pmm_alloc();

    return *page ? (u8*)PHYS_TO_VIRT(*page) + pos % PAGE_SIZE : NULL;
}

// Adds a string with its terminator below the ones that are there
static int copy_string(struct linux_binprm* bprm, cstr string, usize size, bool from_user) {
    u64 limit = rlimit(RLIMIT_STACK) / 4;
    u64 used = MAX_ARG_PAGES * PAGE_SIZE - bprm->p + size;

    // The pointers to the strings go to the stack as well
    used += (bprm->argc + bprm->envc) * sizeof(u64);

    // Leave a page for what the ELF loader adds
    if (used > (MAX_ARG_PAGES - 1) * PAGE_SIZE || (used > limit && used > 32 * PAGE_SIZE)) return -E2BIG;

    bprm->p -= size;

    for (usize done = 0; done < size;) {
        u64 pos = bprm->p + done;
        usize chunk = PAGE_SIZE - pos % PAGE_SIZE;

        if (chunk > size - done)
            chunk = size - done;

        u8* to = arg_byte(bprm, pos);
        if (!to) return -ENOMEM;

        if (!from_user)
            memcpy(to, string + done, chunk);
        else if (copy_from_user(to, string + done, chunk))
            return -EFAULT;

        done += chunk;
    }

    // The program may have changed the string since it was measured
    *arg_byte(bprm, bprm->p + size - 1) = '\0';

    return 0;
}

static ssize_t string_size(cstr string, bool from_user) {
    if (!from_user) return strlen(string) + 1;

    char buf[256];

    for (usize size = 0; size < MAX_ARG_STRLEN; size += sizeof(buf)) {
        ssize_t length = strncpy_from_user(buf, string + size, sizeof(buf));

        if (length < 0) return length;
        if (length < (ssize_t)sizeof(buf)) return size + length + 1;
    }

    return -E2BIG;
}

static int read_pointer(char* const* array, usize index, bool from_user, char** out) {
    if (from_user && in_ia32_syscall()) {
        u32 pointer;

        if (get_user(pointer, (u32*)array + index)) return -EFAULT;

        *out = (char*)(u64)pointer;

        return 0;
    }

    if (from_user) return get_user(*out, array + index);

    *out = array[index];
    return 0;
}

static i64 count_strings(char* const* array, bool from_user) {
    usize count = 0;
    char* string;

    if (!array) return 0;

    while (count < MAX_ARG_COUNT) {
        if (read_pointer(array, count, from_user, &string)) return -EFAULT;
        if (!string) return count;

        // More pointers than the stack may hold
        if (++count * sizeof(u64) > MAX_ARG_PAGES * PAGE_SIZE) return -E2BIG;

        if (fatal_signal_pending(current)) return -EINTR;

        cond_resched();
    }

    return -E2BIG;
}

static int copy_strings(struct linux_binprm* bprm, char* const* array, usize count, bool from_user) {
    while (count--) {
        char* string;

        if (read_pointer(array, count, from_user, &string) || !string) return -EFAULT;

        ssize_t size = string_size(string, from_user);
        if (size < 0) return size;

        int result = copy_string(bprm, string, size, from_user);
        if (result < 0) return result;
    }

    return 0;
}

// Removes argv[0], which a script line replaces
static int remove_arg_zero(struct linux_binprm* bprm) {
    if (!bprm->argc) return 0;

    for (;;) {
        u8* byte = arg_byte(bprm, bprm->p++);

        if (!byte) return -ENOMEM;
        if (!*byte) break;
    }

    bprm->argc--;

    return 0;
}

// Somebody without the rights of the new user must not control such a program
static bool tracer_is_limited(void) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    bool limited = current->tracer && !cred_capable(&current->tracer->cred, current->cred.user_ns, CAP_SYS_PTRACE);

    lock_release_irqrestore(&tasklist_lock, flags);

    return limited;
}

// Opens the file and works out the credentials the program will have
static int prepare_file(struct linux_binprm* bprm, int dirfd, cstr path, bool nofollow) {
    struct file* file;

    if (*path) {
        int result = filp_open(dirfd, path, O_RDONLY | FMODE_EXEC | (nofollow ? O_NOFOLLOW : 0), 0, &file);
        if (result < 0) return result;
    } else {
        // execveat() with an empty path runs an open file
        file = fget(dirfd);
        if (!file) return -EBADF;

        struct inode* inode = file->inode;
        struct file* program = NULL;
        int result = -EACCES;

        if (S_ISREG(inode->mode) && file->path.mnt && !(file->path.mnt->flags & MS_NOEXEC))
            result = inode_permission(inode, MAY_EXEC);

        // The descriptor may have been opened without read access
        if (!result) {
            program = alloc_file(inode, inode->i_fop, O_RDONLY);

            if (program) {
                program->path = file->path;
                path_get(&program->path);

                if (program->f_op && program->f_op->open)
                    result = program->f_op->open(inode, program);
            } else {
                result = -ENOMEM;
            }
        }

        fput(file);

        if (result < 0) {
            fput(program);
            return result;
        }

        file = program;
    }

    fput(bprm->file);
    bprm->file = file;
    bprm->cred = current->cred;

    struct inode* inode = file->inode;
    struct cred* cred = &bprm->cred;

    struct user_namespace* ns = cred->user_ns;
    bool mapped = from_kuid(ns, inode->uid) != INVALID_ID && from_kgid(ns, inode->gid) != INVALID_ID;

    if (mapped && !(file->path.mnt->flags & MS_NOSUID) && !current->no_new_privs && !tracer_is_limited()) {
        if (inode->mode & S_ISUID)
            cred->euid = inode->uid;

        if ((inode->mode & (S_ISGID | 010)) == (S_ISGID | 010))
            cred->egid = inode->gid;
    }

    bool set_id = cred->euid != current->cred.euid || cred->egid != current->cred.egid;

    cred->suid = cred->fsuid = cred->euid;
    cred->sgid = cred->fsgid = cred->egid;
    cred_exec(cred, &current->cred, set_id);
    bprm->secure = cred->euid != cred->uid || cred->egid != cred->gid;

    // What the user may not read must not be readable through the process
    if (inode_permission(inode, MAY_READ))
        bprm->unreadable = true;

    memset(bprm->buf, 0, sizeof(bprm->buf));

    usize size = inode->size < sizeof(bprm->buf) ? inode->size : sizeof(bprm->buf);

    return kernel_read(file, bprm->buf, size, 0);
}

static bool is_blank(char c) {
    return c == ' ' || c == '\t';
}

// #!interpreter [argument]
static int load_script(struct linux_binprm* bprm) {
    char* line = bprm->buf + 2;
    char* end = bprm->buf + sizeof(bprm->buf) - 1;
    char* stop = line;

    while (stop < end && *stop && *stop != '\n')
        stop++;

    char* name = line;

    while (name < stop && is_blank(*name))
        name++;

    char* name_end = name;

    while (name_end < stop && !is_blank(*name_end))
        name_end++;

    // Without the end of the line, the name may be cut off
    if (name == stop || (name_end == end)) return -ENOEXEC;

    while (stop > name_end && is_blank(stop[-1]))
        stop--;

    char* arg = name_end;

    while (arg < stop && is_blank(*arg))
        arg++;

    *name_end = '\0';
    *stop = '\0';

    int result = remove_arg_zero(bprm);

    if (!result)
        result = copy_string(bprm, bprm->interp, strlen(bprm->interp) + 1, false);

    bprm->argc++;

    if (!result && arg < stop) {
        result = copy_string(bprm, arg, strlen(arg) + 1, false);
        bprm->argc++;
    }

    if (!result) {
        result = copy_string(bprm, name, strlen(name) + 1, false);
        bprm->argc++;
    }

    if (result < 0) return result;

    strcpy(bprm->interp, name);

    return prepare_file(bprm, AT_FDCWD, bprm->interp, false);
}

static int load_binary(struct linux_binprm* bprm) {
    for (int depth = 0; bprm->buf[0] == '#' && bprm->buf[1] == '!'; depth++) {
        if (depth > MAX_SCRIPT_DEPTH) return -ELOOP;

        int result = load_script(bprm);
        if (result < 0) return result;
    }

    return load_elf_binary(bprm);
}

// Makes the current thread the only one of its process, and its leader
static int de_thread(void) {
    struct signal_struct* signal = current->signal;
    struct sighand_struct* sighand = current->sighand;
    u64 flags = lock_acquire_irqsave(&sighand->siglock);

    if ((signal->flags & SIGNAL_GROUP_EXIT) || signal->group_exec_task) {
        lock_release_irqrestore(&sighand->siglock, flags);
        return -EAGAIN;
    }

    signal->group_exec_task = current;
    zap_other_threads(current);
    lock_release_irqrestore(&sighand->siglock, flags);

    struct task_struct* leader = current->group_leader;
    struct task_struct* old = NULL;

    for (;;) {
        set_current_state(TASK_KILLABLE);
        flags = lock_acquire_irqsave(&tasklist_lock);

        if (leader == current ? signal->nr_threads == 1
                              : signal->nr_threads == 2 && leader->exit_state == EXIT_ZOMBIE) break;

        lock_release_irqrestore(&tasklist_lock, flags);

        if (fatal_signal_pending(current)) {
            set_current_state(TASK_RUNNING);
            signal->group_exec_task = NULL;
            return -EAGAIN;
        }

        schedule();
    }

    set_current_state(TASK_RUNNING);

    if (leader != current) {
        struct task_struct* child;
        struct task_struct* thread;

        // The process keeps its number, so take over the place of the leader
        detach_pid(leader);
        detach_pid(current);

        pid_t old_pid = current->pid;

        current->pid = leader->pid;
        attach_pid(current);
        release_pid(old_pid);

        if (current->pid_ns->reaper == leader)
            current->pid_ns->reaper = current;

        list_add(&current->tasks, &leader->tasks);
        list_add(&current->sibling, &leader->sibling);
        list_del(&leader->tasks);
        list_del(&leader->sibling);

        current->group_leader = current;
        leader->group_leader = current;
        current->start_time = leader->start_time;
        signal->leader = current;

        list_for_each_entry(child, &signal->children, sibling) {
            for_each_thread(child, thread)
                thread->real_parent = current;
        }

        old = leader;
    }

    current->exit_signal = SIGCHLD;
    signal->group_exec_task = NULL;
    lock_release_irqrestore(&tasklist_lock, flags);

    if (old)
        release_task(old);

    return 0;
}

// With CLONE_SIGHAND, another process can share the signal handlers
static int unshare_sighand(void) {
    struct sighand_struct* old = current->sighand;

    if (__atomic_load_n(&old->count, __ATOMIC_ACQUIRE) == 1) return 0;

    struct sighand_struct* sighand = kmalloc(sizeof(*sighand));
    if (!sighand) return -ENOMEM;

    sighand->count = 1;
    lock_init(&sighand->siglock);

    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    lock_acquire(&old->siglock);
    memcpy(sighand->action, old->action, sizeof(sighand->action));
    current->sighand = sighand;
    lock_release(&old->siglock);
    lock_release_irqrestore(&tasklist_lock, flags);
    put_sighand(old);

    return 0;
}

static int unshare_files(void) {
    struct files_struct* old = current->files;

    if (__atomic_load_n(&old->count, __ATOMIC_ACQUIRE) == 1) return 0;

    struct files_struct* files = dup_files(old);
    if (!files) return -ENOMEM;

    task_set_files(files);

    return 0;
}

int begin_new_exec(struct linux_binprm* bprm) {
    struct mm_struct* mm = mm_alloc();
    if (!mm) return -ENOMEM;

    bprm->point_of_no_return = true;

    // The caller must not weaken a program with more rights
    if (bprm->secure) {
        current->personality = 0;
        current->pdeath_signal = 0;
    }

    int result = de_thread();

    if (!result)
        result = unshare_files();

    if (!result)
        result = unshare_sighand();

    if (result < 0) {
        mmput(mm);
        return result;
    }

    // Both write to the old address space
    exit_robust_list(current);
    mm_release(current);

    struct mm_struct* old = current->mm;

    mm->exe_file = get_file(bprm->file);
    mm->dumpable = !bprm->secure && !bprm->unreadable;
    arch_use_mm(mm);
    mmput(old);

    current->flags &= ~PF_KTHREAD;
    current->did_exec = true;
    exit_posix_timers(current->signal);
    current->sas_ss_sp = 0;
    current->sas_ss_size = 0;
    current->sas_ss_flags = 0;
    current->set_child_tid = NULL;
    current->restart_block.fn = NULL;
    commit_creds(&bprm->cred);

    flush_signal_handlers(current, false);
    files_close_on_exec(current->files);

    return 0;
}

i64 setup_arg_pages(struct linux_binprm* bprm, u64 top, bool executable) {
    usize first = bprm->p / PAGE_SIZE;
    usize count = MAX_ARG_PAGES - first;
    u64 bottom = top - count * PAGE_SIZE;
    int result = vm_setup_stack(current->mm, top, bprm->pages + first, count);

    if (!result && executable)
        result = vm_mprotect(current->mm, bottom, count * PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);

    if (result < 0) return result;

    bprm->exec += top - MAX_ARG_PAGES * PAGE_SIZE;

    return top - MAX_ARG_PAGES * PAGE_SIZE + bprm->p;
}

static cstr base_name(cstr path) {
    cstr slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

int do_execve(int dirfd, cstr path, char* const* argv, char* const* envp, bool nofollow, bool from_user) {
    struct linux_binprm* bprm = kzalloc(sizeof(*bprm));
    if (!bprm) return -ENOMEM;

    int result = -ENOMEM;
    char* name = kmalloc(VFS_PATH_MAX);
    bprm->interp = kmalloc(VFS_PATH_MAX);

    if (!name || !bprm->interp) goto out;

    // The name by which the program, or an interpreter, can find the file
    if (*path == '/' || dirfd == AT_FDCWD)
        snprintf(name, VFS_PATH_MAX, "%s", path);
    else if (*path)
        snprintf(name, VFS_PATH_MAX, "/dev/fd/%d/%s", dirfd, path);
    else
        snprintf(name, VFS_PATH_MAX, "/dev/fd/%d", dirfd);

    strcpy(bprm->interp, name);

    result = prepare_file(bprm, dirfd, path, nofollow);
    if (result < 0) goto out;

    i64 argc = count_strings(argv, from_user);
    i64 envc = count_strings(envp, from_user);

    result = argc < 0 ? argc : envc < 0 ? envc : 0;
    if (result < 0) goto out;

    bprm->argc = argc;
    bprm->envc = envc;
    bprm->p = MAX_ARG_PAGES * PAGE_SIZE - sizeof(u64);

    result = copy_string(bprm, name, strlen(name) + 1, false);
    if (result < 0) goto out;

    bprm->exec = bprm->p;
    result = copy_strings(bprm, envp, envc, from_user);
    if (result < 0) goto out;

    result = copy_strings(bprm, argv, argc, from_user);
    if (result < 0) goto out;

    // Programs rely on argv[0]
    if (!argc) {
        result = copy_string(bprm, "", 1, false);
        if (result < 0) goto out;

        bprm->argc = 1;
    }

    pid_t old_pid = current->pid;

    result = load_binary(bprm);

    if (!result) {
        set_task_comm(current, base_name(name));
        ptrace_event_pid(PTRACE_EVENT_EXEC, old_pid);
    } else if (bprm->point_of_no_return && !fatal_signal_pending(current))
        force_sig(SIGKILL);

out:
    for (int i = 0; i < MAX_ARG_PAGES; i++) {
        if (bprm->pages[i])
            pmm_free((void*)bprm->pages[i]);
    }

    fput(bprm->file);
    kfree(bprm->interp);
    kfree(name);
    kfree(bprm);

    return result;
}

int run_init_process(cstr path) {
    char* argv[] = { (char*)path, NULL };
    char* envp[] = { "HOME=/", "TERM=linux", NULL };

    return do_execve(AT_FDCWD, path, argv, envp, false, false);
}
