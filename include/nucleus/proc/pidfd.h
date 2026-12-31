#ifndef _PIDFD_H
#define _PIDFD_H

#include <nucleus/kernel.h>

// Descriptors that stand for a process. They never mean another one, even when its number is
// used again, and can be read (poll) once it has ended.

struct file;
struct signal_struct;
struct task_struct;

struct file* pidfd_file(struct signal_struct* signal, u32 flags);
// The process, or NULL if it is no pidfd. As long as there is a reference to the file.
struct signal_struct* pidfd_process(const struct file* file);
i64 pidfd_open(struct task_struct* task, u32 flags);
// The number of the process, 0 if it is gone, or an error
pid_t pidfd_pid(int fd, bool* nonblock);

#endif // _PIDFD_H
