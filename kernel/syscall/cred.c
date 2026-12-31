#include "internal.h"

#define KEEP ((u32)-1)

#define CAPABILITY_VERSION_1 0x19980330
#define CAPABILITY_VERSION_2 0x20071026
#define CAPABILITY_VERSION_3 0x20080522

// Programs see the ids of their user namespace

#define USER_NS (current->cred.user_ns)

SYSCALL_DEFINE0(getuid) {
    return from_kuid_munged(USER_NS, current->cred.uid);
}

SYSCALL_DEFINE0(geteuid) {
    return from_kuid_munged(USER_NS, current->cred.euid);
}

SYSCALL_DEFINE0(getgid) {
    return from_kgid_munged(USER_NS, current->cred.gid);
}

SYSCALL_DEFINE0(getegid) {
    return from_kgid_munged(USER_NS, current->cred.egid);
}

// Changing them

static bool one_of(u32 id, u32 a, u32 b, u32 c) {
    return id == a || id == b || id == c;
}

// Turns an id of a program into one of the kernel. KEEP stays; false if it does not exist.
static bool map_uid(uid_t* uid) {
    if (*uid == KEEP) return true;

    *uid = make_kuid(USER_NS, *uid);

    return *uid != INVALID_ID;
}

static bool map_gid(gid_t* gid) {
    if (*gid == KEEP) return true;

    *gid = make_kgid(USER_NS, *gid);

    return *gid != INVALID_ID;
}

// Who stops being user 0 loses the capabilities, and who becomes it can use them again
static i64 commit_uid(struct cred* new) {
    const struct cred* old = &current->cred;
    uid_t root = make_kuid(USER_NS, 0);

    new->fsuid = new->euid;

    if (!(old->securebits & SECBIT_NO_SETUID_FIXUP) && root != INVALID_ID) {
        if (one_of(root, old->uid, old->euid, old->suid) && !one_of(root, new->uid, new->euid, new->suid)) {
            if (!(old->securebits & SECBIT_KEEP_CAPS))
                new->cap_permitted = new->cap_effective = 0;

            new->cap_ambient = 0;
        }

        if (old->euid == root && new->euid != root)
            new->cap_effective = 0;
        else if (old->euid != root && new->euid == root)
            new->cap_effective = new->cap_permitted;
    }

    commit_creds(new);

    return 0;
}

static i64 commit_gid(struct cred* new) {
    new->fsgid = new->egid;
    commit_creds(new);

    return 0;
}

// root sets all three, others can only switch the effective id
SYSCALL_DEFINE1(setuid, uid_t, uid) {
    struct cred new = current->cred;

    if (uid == KEEP || !map_uid(&uid)) return -EINVAL;

    if (ns_capable(USER_NS, CAP_SETUID))
        new.uid = new.suid = uid;
    else if (uid != new.uid && uid != new.suid)
        return -EPERM;

    new.euid = uid;

    return commit_uid(&new);
}

SYSCALL_DEFINE1(setgid, gid_t, gid) {
    struct cred new = current->cred;

    if (gid == KEEP || !map_gid(&gid)) return -EINVAL;

    if (ns_capable(USER_NS, CAP_SETGID))
        new.gid = new.sgid = gid;
    else if (gid != new.gid && gid != new.sgid)
        return -EPERM;

    new.egid = gid;

    return commit_gid(&new);
}

SYSCALL_DEFINE2(setreuid, uid_t, ruid, uid_t, euid) {
    struct cred new = current->cred;
    struct cred* old = &current->cred;
    bool privileged = ns_capable(USER_NS, CAP_SETUID);

    if (!map_uid(&ruid) || !map_uid(&euid)) return -EINVAL;

    if (ruid != KEEP) {
        if (!privileged && ruid != old->uid && ruid != old->euid) return -EPERM;
        new.uid = ruid;
    }

    if (euid != KEEP) {
        if (!privileged && !one_of(euid, old->uid, old->euid, old->suid)) return -EPERM;
        new.euid = euid;
    }

    if (ruid != KEEP || (euid != KEEP && euid != old->uid))
        new.suid = new.euid;

    return commit_uid(&new);
}

SYSCALL_DEFINE2(setregid, gid_t, rgid, gid_t, egid) {
    struct cred new = current->cred;
    struct cred* old = &current->cred;
    bool privileged = ns_capable(USER_NS, CAP_SETGID);

    if (!map_gid(&rgid) || !map_gid(&egid)) return -EINVAL;

    if (rgid != KEEP) {
        if (!privileged && rgid != old->gid && rgid != old->egid) return -EPERM;
        new.gid = rgid;
    }

    if (egid != KEEP) {
        if (!privileged && !one_of(egid, old->gid, old->egid, old->sgid)) return -EPERM;
        new.egid = egid;
    }

    if (rgid != KEEP || (egid != KEEP && egid != old->gid))
        new.sgid = new.egid;

    return commit_gid(&new);
}

SYSCALL_DEFINE3(setresuid, uid_t, ruid, uid_t, euid, uid_t, suid) {
    struct cred new = current->cred;
    struct cred* c = &new;

    if (!map_uid(&ruid) || !map_uid(&euid) || !map_uid(&suid)) return -EINVAL;

    if (!ns_capable(USER_NS, CAP_SETUID)) {
        if ((ruid != KEEP && !one_of(ruid, c->uid, c->euid, c->suid)) ||
            (euid != KEEP && !one_of(euid, c->uid, c->euid, c->suid)) ||
            (suid != KEEP && !one_of(suid, c->uid, c->euid, c->suid)))
            return -EPERM;
    }

    c->uid = ruid == KEEP ? c->uid : ruid;
    c->euid = euid == KEEP ? c->euid : euid;
    c->suid = suid == KEEP ? c->suid : suid;

    return commit_uid(&new);
}

SYSCALL_DEFINE3(setresgid, gid_t, rgid, gid_t, egid, gid_t, sgid) {
    struct cred new = current->cred;
    struct cred* c = &new;

    if (!map_gid(&rgid) || !map_gid(&egid) || !map_gid(&sgid)) return -EINVAL;

    if (!ns_capable(USER_NS, CAP_SETGID)) {
        if ((rgid != KEEP && !one_of(rgid, c->gid, c->egid, c->sgid)) ||
            (egid != KEEP && !one_of(egid, c->gid, c->egid, c->sgid)) ||
            (sgid != KEEP && !one_of(sgid, c->gid, c->egid, c->sgid)))
            return -EPERM;
    }

    c->gid = rgid == KEEP ? c->gid : rgid;
    c->egid = egid == KEEP ? c->egid : egid;
    c->sgid = sgid == KEEP ? c->sgid : sgid;

    return commit_gid(&new);
}

// These two return the old id, whether it worked or not

SYSCALL_DEFINE1(setfsuid, uid_t, uid) {
    struct cred new = current->cred;
    uid_t old = new.fsuid, root = make_kuid(USER_NS, 0);
    uid_t kuid = make_kuid(USER_NS, uid);

    if (kuid != INVALID_ID && kuid != old &&
        (one_of(kuid, new.uid, new.euid, new.suid) || ns_capable(USER_NS, CAP_SETUID))) {
        new.fsuid = kuid;

        if (!(new.securebits & SECBIT_NO_SETUID_FIXUP)) {
            if (old == root)
                new.cap_effective &= ~CAP_FS_MASK;
            else if (kuid == root)
                new.cap_effective |= new.cap_permitted & CAP_FS_MASK;
        }

        commit_creds(&new);
    }

    return from_kuid_munged(USER_NS, old);
}

SYSCALL_DEFINE1(setfsgid, gid_t, gid) {
    struct cred new = current->cred;
    gid_t old = new.fsgid;
    gid_t kgid = make_kgid(USER_NS, gid);

    if (kgid != INVALID_ID && kgid != old &&
        (one_of(kgid, new.gid, new.egid, new.sgid) || ns_capable(USER_NS, CAP_SETGID))) {
        new.fsgid = kgid;
        commit_creds(&new);
    }

    return from_kgid_munged(USER_NS, old);
}

SYSCALL_DEFINE3(getresuid, uid_t*, ruid, uid_t*, euid, uid_t*, suid) {
    struct cred* c = &current->cred;

    return put_user(from_kuid_munged(USER_NS, c->uid), ruid) || put_user(from_kuid_munged(USER_NS, c->euid), euid) ||
           put_user(from_kuid_munged(USER_NS, c->suid), suid) ? -EFAULT : 0;
}

SYSCALL_DEFINE3(getresgid, gid_t*, rgid, gid_t*, egid, gid_t*, sgid) {
    struct cred* c = &current->cred;

    return put_user(from_kgid_munged(USER_NS, c->gid), rgid) || put_user(from_kgid_munged(USER_NS, c->egid), egid) ||
           put_user(from_kgid_munged(USER_NS, c->sgid), sgid) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(getgroups, int, size, gid_t*, list) {
    struct cred* c = &current->cred;
    gid_t groups[NGROUPS_MAX];

    if (size < 0) return -EINVAL;

    for (u32 i = 0; i < c->ngroups; i++)
        groups[i] = from_kgid_munged(USER_NS, c->groups[i]);

    if (size) {
        if ((u32)size < c->ngroups) return -EINVAL;
        if (copy_to_user(list, groups, c->ngroups * sizeof(gid_t))) return -EFAULT;
    }

    return c->ngroups;
}

SYSCALL_DEFINE2(setgroups, int, size, const gid_t*, list) {
    struct cred new = current->cred;

    // Without a map there are no groups yet
    if (!ns_capable(USER_NS, CAP_SETGID) || USER_NS->setgroups_denied || !USER_NS->gid_map.count) return -EPERM;
    if (size < 0 || size > NGROUPS_MAX) return -EINVAL;
    if (copy_from_user(new.groups, list, size * sizeof(gid_t))) return -EFAULT;

    for (int i = 0; i < size; i++) {
        new.groups[i] = make_kgid(USER_NS, new.groups[i]);
        if (new.groups[i] == INVALID_ID) return -EINVAL;
    }

    new.ngroups = size;
    commit_creds(&new);

    return 0;
}

// Capabilities

struct cap_header {
    u32 version;
    int pid;
};

struct cap_data {
    u32 effective, permitted, inheritable;
};

// How many 32-bit pieces the version of the program has, or an error
static int check_version(struct cap_header* header, struct cap_header* user) {
    if (get_user(header->version, &user->version) || get_user(header->pid, &user->pid)) return -EFAULT;

    switch (header->version) {
    case CAPABILITY_VERSION_1:
        return 1;
    case CAPABILITY_VERSION_2:
    case CAPABILITY_VERSION_3:
        return 2;
    default:
        return put_user(CAPABILITY_VERSION_3, &user->version) ? -EFAULT : -EINVAL;
    }
}

SYSCALL_DEFINE2(capget, struct cap_header*, user_header, struct cap_data*, user) {
    struct cap_header header;
    int pieces = check_version(&header, user_header);

    // Without a place for the result this asks for the version
    if (pieces < 0) return pieces == -EINVAL && !user ? 0 : pieces;
    if (header.pid < 0) return -EINVAL;

    struct task_struct* task = header.pid ? find_get_task_by_vpid(header.pid) : get_task_struct(current);
    if (!task) return -ESRCH;

    struct cap_data data[2];
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    for (int i = 0; i < 2; i++) {
        data[i].effective = task->cred.cap_effective >> (32 * i);
        data[i].permitted = task->cred.cap_permitted >> (32 * i);
        data[i].inheritable = task->cred.cap_inheritable >> (32 * i);
    }

    lock_release_irqrestore(&tasklist_lock, flags);
    put_task_struct(task);

    return copy_to_user(user, data, pieces * sizeof(*data)) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(capset, struct cap_header*, user_header, const struct cap_data*, user) {
    struct cap_header header;
    struct cap_data data[2] = { 0 };
    int pieces = check_version(&header, user_header);

    if (pieces < 0) return pieces;
    if (header.pid && header.pid != pid_vnr(current->pid)) return -EPERM;
    if (copy_from_user(data, user, pieces * sizeof(*data))) return -EFAULT;

    struct cred new = current->cred;
    u64 effective = (data[0].effective | (u64)data[1].effective << 32) & CAP_FULL;
    u64 permitted = (data[0].permitted | (u64)data[1].permitted << 32) & CAP_FULL;
    u64 inheritable = (data[0].inheritable | (u64)data[1].inheritable << 32) & CAP_FULL;
    u64 allowed = new.cap_inheritable | (ns_capable(USER_NS, CAP_SETPCAP) ? new.cap_bset : new.cap_permitted);

    if (inheritable & ~(allowed | (new.cap_inheritable | new.cap_permitted))) return -EPERM;
    if (inheritable & ~(new.cap_inheritable | new.cap_bset)) return -EPERM;
    if ((permitted & ~new.cap_permitted) || (effective & ~permitted)) return -EPERM;

    new.cap_effective = effective;
    new.cap_permitted = permitted;
    new.cap_inheritable = inheritable;
    new.cap_ambient &= permitted & inheritable;
    commit_creds(&new);

    return 0;
}

static i64 set_securebits(u64 bits) {
    struct cred new = current->cred;
    u32 old = new.securebits;

    if (bits & ~(u64)(SECURE_ALL_BITS | SECURE_ALL_LOCKS)) return -EPERM;

    // Locked bits stay, and locks cannot be taken away
    if ((((old & SECURE_ALL_LOCKS) >> 1) & (old ^ bits)) || (old & SECURE_ALL_LOCKS & ~bits)) return -EPERM;
    if (!ns_capable(USER_NS, CAP_SETPCAP)) return -EPERM;

    new.securebits = bits;
    commit_creds(&new);

    return 0;
}

static i64 change_ambient(u64 action, u64 cap) {
    struct cred new = current->cred;

    if (action == PR_CAP_AMBIENT_CLEAR_ALL) {
        if (cap) return -EINVAL;

        new.cap_ambient = 0;
        commit_creds(&new);

        return 0;
    }

    if (cap > CAP_LAST_CAP) return -EINVAL;

    u64 bit = CAP_BIT(cap);

    switch (action) {
    case PR_CAP_AMBIENT_IS_SET:
        return !!(new.cap_ambient & bit);
    case PR_CAP_AMBIENT_RAISE:
        if (!(new.cap_permitted & new.cap_inheritable & bit) || (new.securebits & SECBIT_NO_CAP_AMBIENT_RAISE))
            return -EPERM;

        new.cap_ambient |= bit;
        break;
    case PR_CAP_AMBIENT_LOWER:
        new.cap_ambient &= ~bit;
        break;
    default:
        return -EINVAL;
    }

    commit_creds(&new);

    return 0;
}

i64 cred_prctl(int option, u64 arg2, u64 arg3, u64 arg4, u64 arg5) {
    struct cred new = current->cred;

    switch (option) {
    case PR_CAPBSET_READ:
        return arg2 > CAP_LAST_CAP ? -EINVAL : !!(new.cap_bset & CAP_BIT(arg2));
    case PR_CAPBSET_DROP:
        if (!ns_capable(USER_NS, CAP_SETPCAP)) return -EPERM;
        if (arg2 > CAP_LAST_CAP) return -EINVAL;

        new.cap_bset &= ~CAP_BIT(arg2);
        commit_creds(&new);
        return 0;
    case PR_GET_SECUREBITS:
        return new.securebits;
    case PR_SET_SECUREBITS:
        return set_securebits(arg2);
    case PR_GET_KEEPCAPS:
        return !!(new.securebits & SECBIT_KEEP_CAPS);
    case PR_SET_KEEPCAPS:
        if (arg2 > 1) return -EINVAL;
        if (new.securebits & SECBIT_KEEP_CAPS_LOCKED) return -EPERM;

        new.securebits = arg2 ? new.securebits | SECBIT_KEEP_CAPS : new.securebits & ~SECBIT_KEEP_CAPS;
        commit_creds(&new);
        return 0;
    case PR_CAP_AMBIENT:
        return arg4 || arg5 ? -EINVAL : change_ambient(arg2, arg3);
    default:
        return -EINVAL;
    }
}
