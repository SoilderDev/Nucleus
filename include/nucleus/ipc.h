#ifndef _IPC_H
#define _IPC_H

#include <nucleus/proc/cred.h>
#include <nucleus/proc/nsproxy.h>
#include <nucleus/util/list.h>

// Shared memory, semaphores and message queues of System V, which are found by a number

struct seq_file;
struct task_struct;

struct ipc_namespace {
    struct ns_common ns;            // first
    struct user_namespace* user_ns;
    struct list_head objects[3];    // sorted by index
    u32 count[3];
    u16 seq;                        // makes numbers different from those used before
};

extern struct ipc_namespace init_ipc_ns;

struct ipc_namespace* create_ipc_ns(struct user_namespace* user_ns);
void put_ipc_ns(struct ipc_namespace* ns);

// What a task has done with SEM_UNDO goes back when it ends
struct sem_undo_list;
struct sem_undo_list* share_sem_undo(void);     // of the current task, for CLONE_SYSVSEM; may fail with NULL
void exit_sem(struct task_struct* task);

void shm_unmapped(struct inode* inode);

void shm_seq_show(struct seq_file* m);
void sem_seq_show(struct seq_file* m);
void msg_seq_show(struct seq_file* m);

#define SHMMAX (~0ULL - (1ULL << 24))
#define SHMMNI 4096
#define SEMMSL 32000
#define SEMMNI 32000
#define SEMOPM 500
#define MSGMAX 8192
#define MSGMNB 16384
#define MSGMNI 32000

#endif // _IPC_H
