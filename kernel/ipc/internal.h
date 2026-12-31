#ifndef _IPC_INTERNAL_H
#define _IPC_INTERNAL_H

#include <nucleus/errno.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/ipc.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/util/wait.h>

#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_NOWAIT 04000

#define IPC_RMID 0
#define IPC_SET  1
#define IPC_STAT 2
#define IPC_INFO 3
#define IPC_64   0x100              // some programs still add it

enum ipc_type { IPC_SHM, IPC_SEM, IPC_MSG };

// Begins all three kinds of objects. Everything is protected by ipc_mutex.
struct ipc_object {
    struct list_head node;
    enum ipc_type type;
    int id;                         // index in the namespace + 32768 * seq
    int key;
    uid_t uid, cuid;
    gid_t gid, cgid;
    u32 mode;
    u32 refs;                       // the namespace, and tasks that wait
    bool removed;
    u32 changes;                    // counts what others may wait for
    wait_queue_head_t wait;
    i64 ctime;
    void (*free)(struct ipc_object* object);
};

struct ipc64_perm {
    int key;
    u32 uid, gid, cuid, cgid, mode;
    u16 seq, pad;
    u64 unused[2];
};

extern mutex_t ipc_mutex;

i64 ipc_now(void);

int ipc_add(struct ipc_object* object, enum ipc_type type, int key, int flags, u32 limit);
void ipc_remove(struct ipc_namespace* ns, struct ipc_object* object);
void ipc_put(struct ipc_object* object);
struct ipc_object* ipc_find_key(enum ipc_type type, int key);
// By number, or by index for the *_STAT commands. Also checks for the rights in `access`, such as 0400.
struct ipc_object* ipc_get(enum ipc_type type, int id, bool by_index, u32 access, int* error);
bool ipc_allowed(const struct ipc_object* object, u32 access);
bool ipc_owner(const struct ipc_object* object);        // may change or remove it
int ipc_max_index(enum ipc_type type);

void ipc_fill_perm(const struct ipc_object* object, struct ipc64_perm* out);
int ipc_set_perm(struct ipc_object* object, const struct ipc64_perm* in);

void ipc_changed(struct ipc_object* object);
// Gives ipc_mutex away until something has changed. Takes a reference, so look at `removed` after it.
int ipc_wait(struct ipc_object* object, u64 deadline);

#endif // _IPC_INTERNAL_H
