#ifndef _CRED_H
#define _CRED_H

#include <nucleus/kernel.h>
#include <nucleus/proc/nsproxy.h>

#define NGROUPS_MAX 32

// The rights of user 0, one by one
#define CAP_CHOWN              0
#define CAP_DAC_OVERRIDE       1
#define CAP_DAC_READ_SEARCH    2
#define CAP_FOWNER             3
#define CAP_FSETID             4
#define CAP_KILL               5
#define CAP_SETGID             6
#define CAP_SETUID             7
#define CAP_SETPCAP            8
#define CAP_LINUX_IMMUTABLE    9
#define CAP_NET_BIND_SERVICE   10
#define CAP_NET_BROADCAST      11
#define CAP_NET_ADMIN          12
#define CAP_NET_RAW            13
#define CAP_IPC_LOCK           14
#define CAP_IPC_OWNER          15
#define CAP_SYS_MODULE         16
#define CAP_SYS_RAWIO          17
#define CAP_SYS_CHROOT         18
#define CAP_SYS_PTRACE         19
#define CAP_SYS_PACCT          20
#define CAP_SYS_ADMIN          21
#define CAP_SYS_BOOT           22
#define CAP_SYS_NICE           23
#define CAP_SYS_RESOURCE       24
#define CAP_SYS_TIME           25
#define CAP_SYS_TTY_CONFIG     26
#define CAP_MKNOD              27
#define CAP_LEASE              28
#define CAP_AUDIT_WRITE        29
#define CAP_AUDIT_CONTROL      30
#define CAP_SETFCAP            31
#define CAP_MAC_OVERRIDE       32
#define CAP_MAC_ADMIN          33
#define CAP_SYSLOG             34
#define CAP_WAKE_ALARM         35
#define CAP_BLOCK_SUSPEND      36
#define CAP_AUDIT_READ         37
#define CAP_PERFMON            38
#define CAP_BPF                39
#define CAP_CHECKPOINT_RESTORE 40
#define CAP_LAST_CAP           40

#define CAP_BIT(cap) (1ULL << (cap))
#define CAP_FULL     (CAP_BIT(CAP_LAST_CAP + 1) - 1)

// The capabilities that go with the user files are used as
#define CAP_FS_MASK (CAP_BIT(CAP_CHOWN) | CAP_BIT(CAP_DAC_OVERRIDE) | CAP_BIT(CAP_DAC_READ_SEARCH) | \
                     CAP_BIT(CAP_FOWNER) | CAP_BIT(CAP_FSETID) | CAP_BIT(CAP_LINUX_IMMUTABLE) | \
                     CAP_BIT(CAP_MKNOD) | CAP_BIT(CAP_MAC_OVERRIDE))

// cred->securebits. The bit above each one locks it.
#define SECBIT_NOROOT               0x01
#define SECBIT_NOROOT_LOCKED        0x02
#define SECBIT_NO_SETUID_FIXUP      0x04
#define SECBIT_KEEP_CAPS            0x10
#define SECBIT_KEEP_CAPS_LOCKED     0x20
#define SECBIT_NO_CAP_AMBIENT_RAISE 0x40
#define SECURE_ALL_BITS             0x55
#define SECURE_ALL_LOCKS            0xAA

#define INVALID_ID  ((u32)-1)
#define OVERFLOW_ID 65534u

struct task_struct;
struct inode;
struct seq_file;

// The ids of the kernel are those of the first namespace. The maps of the others tell what they
// are called there.
struct id_extent {
    u32 first;          // in the namespace
    u32 lower;          // in the kernel
    u32 count;
};

struct id_map {
    u32 count;
    struct id_extent* extents;
};

struct user_namespace {
    struct ns_common ns;
    struct user_namespace* parent;
    int level;
    uid_t owner;        // who created it has all capabilities in it
    gid_t group;
    bool setgroups_denied;
    struct id_map uid_map, gid_map;
    u32 inner;          // user namespaces in it, at all levels, and how many there can be:
    u32 max_inner;      // /proc/sys/user/max_user_namespaces
};

extern struct user_namespace init_user_ns;

// The ids are those of the kernel. Copies made for a moment do not count as users of the namespace.
struct cred {
    uid_t uid, suid, euid, fsuid;
    gid_t gid, sgid, egid, fsgid;
    u32 ngroups;
    gid_t groups[NGROUPS_MAX];
    u32 securebits;
    u64 cap_effective, cap_permitted, cap_inheritable, cap_bset, cap_ambient;
    struct user_namespace* user_ns;
};

// Between the ids of a namespace and those of the kernel. INVALID_ID if there is none; the munged
// ones return OVERFLOW_ID, for programs.
uid_t make_kuid(const struct user_namespace* ns, uid_t uid);
gid_t make_kgid(const struct user_namespace* ns, gid_t gid);
uid_t from_kuid(const struct user_namespace* ns, uid_t uid);
gid_t from_kgid(const struct user_namespace* ns, gid_t gid);
uid_t from_kuid_munged(const struct user_namespace* ns, uid_t uid);
gid_t from_kgid_munged(const struct user_namespace* ns, gid_t gid);

struct user_namespace* get_user_ns(struct user_namespace* ns);
void put_user_ns(struct user_namespace* ns);
struct user_namespace* create_user_ns(const struct cred* creator);

// Gives credentials all rights in a namespace, as its creator and who enters it get them
void cred_enter_user_ns(struct cred* cred, struct user_namespace* ns);

// Whether the current task has a right over everything, over what belongs to a namespace, or over
// a file, whose owner has to exist in the namespace of the task
bool capable(int cap);
bool ns_capable(const struct user_namespace* ns, int cap);
bool capable_wrt_inode(const struct inode* inode, int cap);
bool cred_capable(const struct cred* cred, const struct user_namespace* ns, int cap);

// Whether it may act as the owner of a file
bool inode_owner_or_capable(const struct inode* inode);

// What execve() does to the capabilities. `old` are the credentials before, `set_id` tells that
// the file gave a user or group.
void cred_exec(struct cred* cred, const struct cred* old, bool set_id);

// Changes the credentials of the current task
void commit_creds(const struct cred* new);

// /proc/PID/uid_map, gid_map and setgroups
void show_max_user_namespaces(struct seq_file* m);
int write_max_user_namespaces(struct task_struct* task, char* text, usize size);
void show_id_map(struct seq_file* m, struct task_struct* task, bool group);
int write_id_map(struct task_struct* task, char* text, bool group);
int write_setgroups(struct task_struct* task, const char* text);

#endif // _CRED_H
