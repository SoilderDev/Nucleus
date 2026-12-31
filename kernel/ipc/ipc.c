#include <nucleus/fs/seq_file.h>
#include <nucleus/time/timer.h>
#include "internal.h"

// What shared memory, semaphores and message queues have in common, and their namespaces

#define MAX_INDEX 32768

mutex_t ipc_mutex = MUTEX_INIT;

struct ipc_namespace init_ipc_ns = {
    .ns = { 1, CLONE_NEWIPC, PROC_IPC_INIT_INO },
    .user_ns = &init_user_ns,
    .objects = { LIST_HEAD_INIT(init_ipc_ns.objects[0]), LIST_HEAD_INIT(init_ipc_ns.objects[1]),
                 LIST_HEAD_INIT(init_ipc_ns.objects[2]) },
};

i64 ipc_now(void) {
    return ktime_get_real_ns() / 1000000000;
}

static struct ipc_namespace* current_ns(void) {
    return current->nsproxy->ipc_ns;
}

// Rights

bool ipc_allowed(const struct ipc_object* object, u32 access) {
    u32 wanted = access >> 6 | access >> 3 | access;
    u32 granted = object->mode;
    uid_t uid = current->cred.euid;

    if (uid == object->cuid || uid == object->uid)
        granted >>= 6;
    else if (in_group(object->cgid) || in_group(object->gid))
        granted >>= 3;

    return !(wanted & ~granted & 7) || ns_capable(current_ns()->user_ns, CAP_IPC_OWNER);
}

bool ipc_owner(const struct ipc_object* object) {
    uid_t uid = current->cred.euid;

    return uid == object->cuid || uid == object->uid || ns_capable(current_ns()->user_ns, CAP_SYS_ADMIN);
}

void ipc_fill_perm(const struct ipc_object* object, struct ipc64_perm* out) {
    struct user_namespace* ns = current->cred.user_ns;

    *out = (struct ipc64_perm) {
        .key = object->key, .uid = from_kuid_munged(ns, object->uid), .gid = from_kgid_munged(ns, object->gid),
        .cuid = from_kuid_munged(ns, object->cuid), .cgid = from_kgid_munged(ns, object->cgid), .mode = object->mode,
        .seq = object->id / MAX_INDEX,
    };
}

int ipc_set_perm(struct ipc_object* object, const struct ipc64_perm* in) {
    uid_t uid = make_kuid(current->cred.user_ns, in->uid);
    gid_t gid = make_kgid(current->cred.user_ns, in->gid);

    if (uid == INVALID_ID || gid == INVALID_ID) return -EINVAL;

    object->uid = uid;
    object->gid = gid;
    object->mode = (object->mode & ~0777U) | (in->mode & 0777);
    object->ctime = ipc_now();

    return 0;
}

// Finding them

struct ipc_object* ipc_find_key(enum ipc_type type, int key) {
    struct ipc_object* object;

    list_for_each_entry(object, &current_ns()->objects[type], node) {
        if (object->key == key && key) return object;
    }

    return NULL;
}

struct ipc_object* ipc_get(enum ipc_type type, int id, bool by_index, u32 access, int* error) {
    struct ipc_object* object;

    list_for_each_entry(object, &current_ns()->objects[type], node) {
        if ((by_index ? object->id % MAX_INDEX : object->id) != id) continue;

        *error = access && !ipc_allowed(object, access) ? -EACCES : 0;

        return *error ? NULL : object;
    }

    *error = -EINVAL;

    return NULL;
}

int ipc_max_index(enum ipc_type type) {
    struct list_head* list = &current_ns()->objects[type];

    return list_empty(list) ? 0 : list_entry(list->prev, struct ipc_object, node)->id % MAX_INDEX;
}

// Their life

int ipc_add(struct ipc_object* object, enum ipc_type type, int key, int flags, u32 limit) {
    struct ipc_namespace* ns = current_ns();
    struct ipc_object* next;
    int index = 0;

    if (ns->count[type] >= limit) return -ENOSPC;

    // The first gap
    list_for_each_entry(next, &ns->objects[type], node) {
        if (next->id % MAX_INDEX != index) break;

        index++;
    }

    object->type = type;
    object->key = key;
    object->id = (ns->seq++ & 0x7FFF) * MAX_INDEX + index;
    object->uid = object->cuid = current->cred.euid;
    object->gid = object->cgid = current->cred.egid;
    object->mode = flags & 0777;
    object->refs = 1;
    object->ctime = ipc_now();
    init_waitqueue_head(&object->wait);
    list_add_tail(&object->node, &next->node);
    ns->count[type]++;

    return object->id;
}

void ipc_put(struct ipc_object* object) {
    if (!--object->refs)
        object->free(object);
}

void ipc_changed(struct ipc_object* object) {
    __atomic_add_fetch(&object->changes, 1, __ATOMIC_ACQ_REL);
    wake_up_all(&object->wait);
}

void ipc_remove(struct ipc_namespace* ns, struct ipc_object* object) {
    list_del(&object->node);
    ns->count[object->type]--;
    object->removed = true;
    ipc_changed(object);
    ipc_put(object);
}

int ipc_wait(struct ipc_object* object, u64 deadline) {
    u32 seen = object->changes;

    object->refs++;
    mutex_unlock(&ipc_mutex);

    int result = wait_event_interruptible_deadline(object->wait,
                                                   __atomic_load_n(&object->changes, __ATOMIC_ACQUIRE) != seen, deadline);

    mutex_lock(&ipc_mutex);

    return result == -ETIME ? -EAGAIN : result ? -ERESTARTNOHAND : 0;
}

// Namespaces

struct ipc_namespace* create_ipc_ns(struct user_namespace* user_ns) {
    struct ipc_namespace* ns = kzalloc(sizeof(*ns));
    if (!ns) return NULL;

    ns->ns = (struct ns_common) { 1, CLONE_NEWIPC, alloc_ns_id() };
    ns->user_ns = get_user_ns(user_ns);

    for (int type = 0; type < 3; type++)
        INIT_LIST_HEAD(&ns->objects[type]);

    return ns;
}

void put_ipc_ns(struct ipc_namespace* ns) {
    if (!ns || __atomic_sub_fetch(&ns->ns.count, 1, __ATOMIC_ACQ_REL)) return;

    mutex_lock(&ipc_mutex);

    for (int type = 0; type < 3; type++) {
        while (!list_empty(&ns->objects[type]))
            ipc_remove(ns, list_entry(ns->objects[type].next, struct ipc_object, node));
    }

    mutex_unlock(&ipc_mutex);
    put_user_ns(ns->user_ns);
    kfree(ns);
}
