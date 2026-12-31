#ifndef _NSPROXY_H
#define _NSPROXY_H

#include <nucleus/kernel.h>

struct cred;
struct fs_struct;
struct path;
struct task_struct;
struct user_namespace;

struct inode;

// Start of every namespace. The type is its CLONE_NEW* flag.
struct ns_common {
    u32 count;
    u32 type;
    u64 id;             // inode number in /proc/PID/ns
};

// The numbers of the first namespaces, as on Linux
#define PROC_UTS_INIT_INO  0xEFFFFFFEu
#define PROC_USER_INIT_INO 0xEFFFFFFDu
#define PROC_NET_INIT_INO  0xEFFFFFF9u
#define PROC_IPC_INIT_INO  0xEFFFFFFFu
#define PROC_PID_INIT_INO  0xEFFFFFFCu
#define PROC_MNT_INIT_INO  0xF0000000u
#define PROC_FIRST_FREE_INO 0xF0000001u

u64 alloc_ns_id(void);

// The namespaces of a task, except for that of the user, which belongs to its credentials. Tasks
// share this, and it does not change: who enters another namespace gets a new one.
struct nsproxy {
    u32 count;
    struct mnt_namespace* mnt_ns;
    struct uts_namespace* uts_ns;
    struct net* net_ns;
#ifdef CONFIG_SYSVIPC
    struct ipc_namespace* ipc_ns;
#endif
    struct pid_namespace* pid_ns;   // for its children; its own one is task->pid_ns
};

extern struct nsproxy init_nsproxy;

void get_nsproxy(struct nsproxy* ns);
void put_nsproxy(struct nsproxy* ns);

// Replaces the one of the current task. NULL when it exits.
void switch_task_namespaces(struct nsproxy* ns);

// For a new task, with its credentials and directories. They already have the new user namespace,
// if there is one.
int copy_namespaces(u64 flags, struct task_struct* task);

// The link in /proc/PID/ns
int ns_get_path(struct task_struct* task, u32 type, struct path* out);
bool ns_can_mount(const struct inode* inode);

// Names of the system
struct uts_namespace {
    struct ns_common ns;
    struct user_namespace* user_ns;
    char nodename[65];
    char domainname[65];
};

extern struct uts_namespace init_uts_ns;

#endif // _NSPROXY_H
