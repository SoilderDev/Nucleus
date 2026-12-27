#include "internal.h"

#define KEEP ((u32)-1)

SYSCALL_DEFINE0(getuid) {
    return current->cred.uid;
}

SYSCALL_DEFINE0(geteuid) {
    return current->cred.euid;
}

SYSCALL_DEFINE0(getgid) {
    return current->cred.gid;
}

SYSCALL_DEFINE0(getegid) {
    return current->cred.egid;
}

static bool one_of(u32 id, u32 a, u32 b, u32 c) {
    return id == a || id == b || id == c;
}

// Others must not look into a process that has, or had, more rights than they do
static i64 commit(const struct cred* new) {
    if (new->euid != current->cred.euid || new->egid != current->cred.egid)
        current->mm->dumpable = false;

    current->cred = *new;

    return 0;
}

// root sets all three, others can only switch the effective id
SYSCALL_DEFINE1(setuid, uid_t, uid) {
    struct cred new = current->cred;
    struct cred* cred = &new;

    if (uid == KEEP) return -EINVAL;

    if (capable())
        cred->uid = cred->suid = uid;
    else if (uid != cred->uid && uid != cred->suid)
        return -EPERM;

    cred->euid = uid;

    return commit(&new);
}

SYSCALL_DEFINE1(setgid, gid_t, gid) {
    struct cred new = current->cred;
    struct cred* cred = &new;

    if (gid == KEEP) return -EINVAL;

    if (capable())
        cred->gid = cred->sgid = gid;
    else if (gid != cred->gid && gid != cred->sgid)
        return -EPERM;

    cred->egid = gid;

    return commit(&new);
}

SYSCALL_DEFINE2(setreuid, uid_t, ruid, uid_t, euid) {
    struct cred new = current->cred;
    struct cred* old = &current->cred;

    if (ruid != KEEP) {
        if (!capable() && ruid != old->uid && ruid != old->euid) return -EPERM;
        new.uid = ruid;
    }

    if (euid != KEEP) {
        if (!capable() && !one_of(euid, old->uid, old->euid, old->suid)) return -EPERM;
        new.euid = euid;
    }

    if (ruid != KEEP || (euid != KEEP && euid != old->uid))
        new.suid = new.euid;

    return commit(&new);
}

SYSCALL_DEFINE2(setregid, gid_t, rgid, gid_t, egid) {
    struct cred new = current->cred;
    struct cred* old = &current->cred;

    if (rgid != KEEP) {
        if (!capable() && rgid != old->gid && rgid != old->egid) return -EPERM;
        new.gid = rgid;
    }

    if (egid != KEEP) {
        if (!capable() && !one_of(egid, old->gid, old->egid, old->sgid)) return -EPERM;
        new.egid = egid;
    }

    if (rgid != KEEP || (egid != KEEP && egid != old->gid))
        new.sgid = new.egid;

    return commit(&new);
}

SYSCALL_DEFINE3(setresuid, uid_t, ruid, uid_t, euid, uid_t, suid) {
    struct cred new = current->cred;
    struct cred* c = &new;

    if (!capable()) {
        if ((ruid != KEEP && !one_of(ruid, c->uid, c->euid, c->suid)) ||
            (euid != KEEP && !one_of(euid, c->uid, c->euid, c->suid)) ||
            (suid != KEEP && !one_of(suid, c->uid, c->euid, c->suid)))
            return -EPERM;
    }

    c->uid = ruid == KEEP ? c->uid : ruid;
    c->euid = euid == KEEP ? c->euid : euid;
    c->suid = suid == KEEP ? c->suid : suid;

    return commit(&new);
}

SYSCALL_DEFINE3(setresgid, gid_t, rgid, gid_t, egid, gid_t, sgid) {
    struct cred new = current->cred;
    struct cred* c = &new;

    if (!capable()) {
        if ((rgid != KEEP && !one_of(rgid, c->gid, c->egid, c->sgid)) ||
            (egid != KEEP && !one_of(egid, c->gid, c->egid, c->sgid)) ||
            (sgid != KEEP && !one_of(sgid, c->gid, c->egid, c->sgid)))
            return -EPERM;
    }

    c->gid = rgid == KEEP ? c->gid : rgid;
    c->egid = egid == KEEP ? c->egid : egid;
    c->sgid = sgid == KEEP ? c->sgid : sgid;

    return commit(&new);
}

SYSCALL_DEFINE3(getresuid, uid_t*, ruid, uid_t*, euid, uid_t*, suid) {
    struct cred* c = &current->cred;

    return put_user(c->uid, ruid) || put_user(c->euid, euid) || put_user(c->suid, suid) ? -EFAULT : 0;
}

SYSCALL_DEFINE3(getresgid, gid_t*, rgid, gid_t*, egid, gid_t*, sgid) {
    struct cred* c = &current->cred;

    return put_user(c->gid, rgid) || put_user(c->egid, egid) || put_user(c->sgid, sgid) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(getgroups, int, size, gid_t*, list) {
    struct cred* c = &current->cred;

    if (size < 0) return -EINVAL;

    if (size) {
        if ((u32)size < c->ngroups) return -EINVAL;
        if (copy_to_user(list, c->groups, c->ngroups * sizeof(gid_t))) return -EFAULT;
    }

    return c->ngroups;
}

SYSCALL_DEFINE2(setgroups, int, size, const gid_t*, list) {
    gid_t groups[NGROUPS_MAX];

    if (!capable()) return -EPERM;
    if (size < 0 || size > NGROUPS_MAX) return -EINVAL;
    if (copy_from_user(groups, list, size * sizeof(gid_t))) return -EFAULT;

    memcpy(current->cred.groups, groups, size * sizeof(gid_t));
    current->cred.ngroups = size;

    return 0;
}
