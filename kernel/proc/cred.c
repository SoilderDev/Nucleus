#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/mutex.h>
#include "internal.h"

#define MAX_EXTENTS 340
#define MAX_LEVEL   32
#define MAX_USER_NAMESPACES 32768

// Users, their capabilities, and namespaces of them

static struct id_extent identity = { 0, 0, INVALID_ID };

struct user_namespace init_user_ns = {
    .ns = { 1, CLONE_NEWUSER, PROC_USER_INIT_INO },
    .uid_map = { 1, &identity },
    .gid_map = { 1, &identity },
    .max_inner = MAX_USER_NAMESPACES,
};

// Writing a map, and denying setgroups() before that
static mutex_t map_mutex = MUTEX_INIT;

// Ids

static u32 map_down(const struct id_map* map, u32 id) {
    u32 count = __atomic_load_n(&map->count, __ATOMIC_ACQUIRE);

    for (u32 i = 0; i < count; i++) {
        const struct id_extent* e = &map->extents[i];

        if (id >= e->first && id - e->first < e->count) return e->lower + (id - e->first);
    }

    return INVALID_ID;
}

static u32 map_up(const struct id_map* map, u32 id) {
    u32 count = __atomic_load_n(&map->count, __ATOMIC_ACQUIRE);

    for (u32 i = 0; i < count; i++) {
        const struct id_extent* e = &map->extents[i];

        if (id >= e->lower && id - e->lower < e->count) return e->first + (id - e->lower);
    }

    return INVALID_ID;
}

static u32 munge(u32 id) {
    return id == INVALID_ID ? OVERFLOW_ID : id;
}

uid_t make_kuid(const struct user_namespace* ns, uid_t uid) {
    return map_down(&ns->uid_map, uid);
}

gid_t make_kgid(const struct user_namespace* ns, gid_t gid) {
    return map_down(&ns->gid_map, gid);
}

uid_t from_kuid(const struct user_namespace* ns, uid_t uid) {
    return map_up(&ns->uid_map, uid);
}

gid_t from_kgid(const struct user_namespace* ns, gid_t gid) {
    return map_up(&ns->gid_map, gid);
}

uid_t from_kuid_munged(const struct user_namespace* ns, uid_t uid) {
    return munge(from_kuid(ns, uid));
}

gid_t from_kgid_munged(const struct user_namespace* ns, gid_t gid) {
    return munge(from_kgid(ns, gid));
}

// Capabilities

// The creator of a namespace has every right in it and in those below
bool cred_capable(const struct cred* cred, const struct user_namespace* target, int cap) {
    for (const struct user_namespace* ns = target; ; ns = ns->parent) {
        if (ns == cred->user_ns) return cred->cap_effective & CAP_BIT(cap);
        if (ns->level <= cred->user_ns->level) return false;
        if (ns->parent == cred->user_ns && ns->owner == cred->euid) return true;
    }
}

bool ns_capable(const struct user_namespace* ns, int cap) {
    return cred_capable(&current->cred, ns, cap);
}

bool capable(int cap) {
    return ns_capable(&init_user_ns, cap);
}

bool capable_wrt_inode(const struct inode* inode, int cap) {
    const struct user_namespace* ns = current->cred.user_ns;

    return from_kuid(ns, inode->uid) != INVALID_ID && from_kgid(ns, inode->gid) != INVALID_ID && ns_capable(ns, cap);
}

bool inode_owner_or_capable(const struct inode* inode) {
    return current->cred.fsuid == inode->uid || capable_wrt_inode(inode, CAP_FOWNER);
}

void cred_exec(struct cred* cred, const struct cred* old, bool set_id) {
    uid_t root = make_kuid(cred->user_ns, 0);
    u64 file_permitted = 0, file_inheritable = 0;
    bool file_effective = false;

    // Files have no capabilities of their own, but all belong to the ones user 0 runs
    if (!(cred->securebits & SECBIT_NOROOT) && root != INVALID_ID) {
        if (cred->euid == root || cred->uid == root)
            file_permitted = file_inheritable = CAP_FULL;

        file_effective = cred->euid == root;
    }

    if (set_id)
        cred->cap_ambient = 0;

    cred->cap_permitted = (old->cap_inheritable & file_inheritable) | (old->cap_bset & file_permitted) |
                          cred->cap_ambient;
    cred->cap_effective = file_effective ? cred->cap_permitted : cred->cap_ambient;
    cred->securebits &= ~SECBIT_KEEP_CAPS;
}

// Others must not look into a process that has, or had, more rights than they do
void commit_creds(const struct cred* new) {
    struct cred* old = &current->cred;
    bool more = new->user_ns == old->user_ns && (new->cap_permitted & ~old->cap_permitted);

    if (current->mm && (more || new->euid != old->euid || new->egid != old->egid || new->fsuid != old->fsuid ||
                        new->fsgid != old->fsgid))
        current->mm->dumpable = false;

    // Others look at them with this lock
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    *old = *new;
    lock_release_irqrestore(&tasklist_lock, flags);
}

// Namespaces

struct user_namespace* get_user_ns(struct user_namespace* ns) {
    __atomic_add_fetch(&ns->ns.count, 1, __ATOMIC_RELAXED);

    return ns;
}

static void uncount_user_ns(struct user_namespace* ns, struct user_namespace* end) {
    for (; ns != end; ns = ns->parent)
        __atomic_sub_fetch(&ns->inner, 1, __ATOMIC_RELAXED);
}

// Counts a new one in all that it is inside of, if each still allows one
static bool count_user_ns(struct user_namespace* parent) {
    for (struct user_namespace* ns = parent; ns; ns = ns->parent) {
        u32 max = __atomic_load_n(&ns->max_inner, __ATOMIC_RELAXED);

        if (__atomic_add_fetch(&ns->inner, 1, __ATOMIC_RELAXED) > max) {
            uncount_user_ns(parent, ns->parent);
            return false;
        }
    }

    return true;
}

void put_user_ns(struct user_namespace* ns) {
    while (ns && ns != &init_user_ns && !__atomic_sub_fetch(&ns->ns.count, 1, __ATOMIC_ACQ_REL)) {
        struct user_namespace* parent = ns->parent;

        uncount_user_ns(parent, NULL);
        kfree(ns->uid_map.extents);
        kfree(ns->gid_map.extents);
        kfree(ns);
        ns = parent;
    }
}

struct user_namespace* create_user_ns(const struct cred* creator) {
    struct user_namespace* parent = creator->user_ns;

    if (parent->level >= MAX_LEVEL) return ERR_PTR(-ENOSPC);

    if (!count_user_ns(parent)) return ERR_PTR(-ENOSPC);

    // Who creates it has to exist, or it could never be mapped
    bool exists = from_kuid(parent, creator->euid) != INVALID_ID && from_kgid(parent, creator->egid) != INVALID_ID;
    struct user_namespace* ns = exists ? kzalloc(sizeof(*ns)) : NULL;

    if (!ns) {
        uncount_user_ns(parent, NULL);
        return ERR_PTR(exists ? -ENOMEM : -EPERM);
    }

    ns->max_inner = MAX_USER_NAMESPACES;
    ns->ns = (struct ns_common) { 1, CLONE_NEWUSER, alloc_ns_id() };
    ns->parent = get_user_ns(parent);
    ns->level = parent->level + 1;
    ns->owner = creator->euid;
    ns->group = creator->egid;
    ns->setgroups_denied = parent->setgroups_denied;

    return ns;
}

void cred_enter_user_ns(struct cred* cred, struct user_namespace* ns) {
    cred->user_ns = ns;
    cred->securebits = 0;
    cred->cap_inheritable = cred->cap_ambient = 0;
    cred->cap_permitted = cred->cap_effective = cred->cap_bset = CAP_FULL;
}

// The files in /proc

void show_max_user_namespaces(struct seq_file* m) {
    seq_printf(m, "%u\n", current->cred.user_ns->max_inner);
}

void show_id_map(struct seq_file* m, struct task_struct* task, bool group) {
    struct user_namespace* ns = task->cred.user_ns;
    struct user_namespace* reader = current->cred.user_ns;
    struct id_map* map = group ? &ns->gid_map : &ns->uid_map;
    u32 count = __atomic_load_n(&map->count, __ATOMIC_ACQUIRE);

    // Inside of the namespace its parent is what the numbers are for
    if (reader == ns && ns->parent)
        reader = ns->parent;

    for (u32 i = 0; i < count; i++) {
        struct id_extent* e = &map->extents[i];
        u32 lower = map_up(group ? &reader->gid_map : &reader->uid_map, e->lower);

        seq_printf(m, "%10u %10u %10u\n", e->first, lower, e->count);
    }
}

static bool parse_number(char** text, u32* out) {
    u64 value = 0;
    char* p = *text;

    while (*p == ' ' || *p == '\t')
        p++;

    if (*p < '0' || *p > '9') return false;

    for (; *p >= '0' && *p <= '9'; p++) {
        value = value * 10 + (*p - '0');
        if (value > INVALID_ID) return false;
    }

    *text = p;
    *out = value;

    return true;
}

// Everybody can open it, as the owner of a namespace may write there, but not that of the file
int write_max_user_namespaces(struct task_struct* task, char* text, usize size) {
    struct user_namespace* ns = current->cred.user_ns;
    u32 value;

    (void)task;
    (void)size;

    if (!ns_capable(ns, CAP_SYS_RESOURCE)) return -EPERM;
    if (!parse_number(&text, &value) || value > 0x7FFFFFFF) return -EINVAL;

    __atomic_store_n(&ns->max_inner, value, __ATOMIC_RELAXED);

    return 0;
}

static bool overlaps(const struct id_extent* a, const struct id_extent* b) {
    return (a->first < b->first + b->count && b->first < a->first + a->count) ||
           (a->lower < b->lower + b->count && b->lower < a->lower + a->count);
}

static int parse_map(char* text, struct id_extent* extents) {
    int count = 0;

    while (*text) {
        struct id_extent e;

        if (count == MAX_EXTENTS) return -EINVAL;
        if (!parse_number(&text, &e.first) || !parse_number(&text, &e.lower) || !parse_number(&text, &e.count))
            return -EINVAL;

        while (*text == ' ' || *text == '\t')
            text++;

        if (*text == '\n')
            text++;
        else if (*text)
            return -EINVAL;

        if (!e.count || e.first + e.count <= e.first || e.lower + e.count <= e.lower) return -EINVAL;

        for (int i = 0; i < count; i++) {
            if (overlaps(&extents[i], &e)) return -EINVAL;
        }

        extents[count++] = e;
    }

    return count ? count : -EINVAL;
}

// Everybody may map themselves. For more it takes the right to become somebody else in the parent.
static bool may_map(struct user_namespace* ns, const struct id_extent* e, int count, bool group) {
    const struct cred* cred = &current->cred;

    if (count == 1 && e->count == 1 && ns->owner == cred->euid) {
        if (!group && make_kuid(ns->parent, e->lower) == cred->euid) return true;
        if (group && ns->setgroups_denied && make_kgid(ns->parent, e->lower) == cred->egid) return true;
    }

    return ns_capable(ns->parent, group ? CAP_SETGID : CAP_SETUID);
}

static int set_map(struct user_namespace* ns, char* text, bool group) {
    struct id_map* map = group ? &ns->gid_map : &ns->uid_map;

    // Only once, by somebody with rights in it who is in it or in its parent
    if (map->count || !ns->parent) return -EPERM;
    if (!ns_capable(ns, CAP_SYS_ADMIN)) return -EPERM;
    if (current->cred.user_ns != ns && current->cred.user_ns != ns->parent) return -EPERM;

    struct id_extent* extents = kmalloc(MAX_EXTENTS * sizeof(*extents));
    if (!extents) return -ENOMEM;

    int count = parse_map(text, extents);

    if (count > 0 && !may_map(ns, extents, count, group))
        count = -EPERM;

    for (int i = 0; i < count; i++) {
        struct id_extent* e = &extents[i];
        const struct id_map* above = group ? &ns->parent->gid_map : &ns->parent->uid_map;
        u32 first = map_down(above, e->lower);

        // All of it has to be in one piece above
        if (first == INVALID_ID || map_down(above, e->lower + e->count - 1) != first + e->count - 1) {
            count = -EPERM;
            break;
        }

        e->lower = first;
    }

    if (count < 0) {
        kfree(extents);
        return count;
    }

    map->extents = extents;
    __atomic_store_n(&map->count, count, __ATOMIC_RELEASE);

    return 0;
}

int write_id_map(struct task_struct* task, char* text, bool group) {
    mutex_lock(&map_mutex);
    int result = set_map(task->cred.user_ns, text, group);
    mutex_unlock(&map_mutex);

    return result;
}

int write_setgroups(struct task_struct* task, const char* text) {
    struct user_namespace* ns = task->cred.user_ns;
    usize length = strlen(text);
    int result = 0;

    while (length && (text[length - 1] == '\n' || text[length - 1] == ' '))
        length--;

    bool allow = length == 5 && !strncmp(text, "allow", 5);

    if (!allow && (length != 4 || strncmp(text, "deny", 4))) return -EINVAL;
    if (!ns_capable(ns, CAP_SYS_ADMIN)) return -EPERM;

    mutex_lock(&map_mutex);

    // Groups can also take rights away, so dropping them must not become possible later
    if (allow)
        result = ns->setgroups_denied ? -EPERM : 0;
    else if (ns->gid_map.count)
        result = -EPERM;
    else
        ns->setgroups_denied = true;

    mutex_unlock(&map_mutex);

    return result;
}
