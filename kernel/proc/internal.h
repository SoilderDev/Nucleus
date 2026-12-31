#ifndef _PROC_INTERNAL_H
#define _PROC_INTERNAL_H

#include <nucleus/proc/sched.h>

struct task_struct* alloc_idle_task(u32 cpu);

// With tasklist_lock held
struct task_struct* find_reaper(struct task_struct* task);
void zap_pid_ns(struct task_struct* init);

// Charges a tick to the running task. Interrupt context.
void account_tick(struct task_struct* task, bool user);

// Ends the itimers of a process whose last thread exits
void exit_itimers(struct signal_struct* signal);
void itimers_init(struct signal_struct* signal);

// Exit. With tasklist_lock held; the tasks collected in `dead` are given to
// put_dead_tasks() after releasing it.
void release_task_locked(struct task_struct* task, struct list_head* dead);
void put_dead_tasks(struct list_head* dead);

// Signals and stops. With siglock held.
bool take_part_in_stop(void);       // whether the whole process is stopped now
bool has_pending(struct task_struct* task);
void recalc_sigpending_locked(void);
bool peek_signal(struct sigpending* pending, u64 index, siginfo_t* info);

// Tells the tracer or the parent about a stop. With tasklist_lock held.
void notify_stopped(struct task_struct* task, bool tracer, int why);

#define BINPRM_BUF_SIZE 256
#define MAX_ARG_STRLEN  131072
#define MAX_ARG_PAGES   512         // 2 MiB, a quarter of the default stack

// A program that is being loaded
struct linux_binprm {
    char buf[BINPRM_BUF_SIZE];      // start of the file
    struct file* file;
    u64 pages[MAX_ARG_PAGES];       // physical pages for the top of its stack
    u64 p;                          // lowest used byte in them
    usize argc, envc;
    char* interp;                   // name of the file, for the next script line
    u64 exec;                       // offset of the file name in `pages`
    struct cred cred;
    bool secure;                    // runs with more rights than its caller
    bool unreadable;                // the user can run but not read it
    bool point_of_no_return;
};

// Replaces the address space and ends all other threads. After this, an error
// kills the process.
int begin_new_exec(struct linux_binprm* bprm);

// Puts the pages with the strings below `top` and returns the lowest string
// address, or an error
i64 setup_arg_pages(struct linux_binprm* bprm, u64 top, bool executable);

int load_elf_binary(struct linux_binprm* bprm);

// Reads exactly `count` bytes, or fails
int kernel_read(struct file* file, void* buf, usize count, off_t pos);

#endif // _PROC_INTERNAL_H
