#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/ipc.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/proc/nsproxy.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define NSFS_MAGIC 0x6E736673

#define NS_GET_USERNS    0xB701
#define NS_GET_PARENT    0xB702
#define NS_GET_NSTYPE    0xB703
#define NS_GET_OWNER_UID 0xB704
#ifdef CONFIG_SYSVIPC
#define IPC_FLAG CLONE_NEWIPC
#else
#define IPC_FLAG 0
#endif


#define SUPPORTED (CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWPID | CLONE_NEWNET | IPC_FLAG)

struct uts_namespace init_uts_ns = {
    .ns = { 1, CLONE_NEWUTS, PROC_UTS_INIT_INO },
    .user_ns = &init_user_ns,
    .nodename = "(none)",
    .domainname = "(none)",
};

struct nsproxy init_nsproxy = {
    .count = 1,
    .mnt_ns = &init_mnt_ns,
    .uts_ns = &init_uts_ns,
    .net_ns = &init_net,
#ifdef CONFIG_SYSVIPC
    .ipc_ns = &init_ipc_ns,
#endif
    .pid_ns = &init_pid_ns,
};

u64 alloc_ns_id(void) {
    static u32 next = PROC_FIRST_FREE_INO;

    return __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
}

// UTS

static struct uts_namespace* copy_uts_ns(struct uts_namespace* old, struct user_namespace* user_ns) {
    struct uts_namespace* ns = kzalloc(sizeof(*ns));
    if (!ns) return NULL;

    ns->ns = (struct ns_common) { 1, CLONE_NEWUTS, alloc_ns_id() };
    ns->user_ns = get_user_ns(user_ns);
    uts_copy_names(old, ns);

    return ns;
}

// What the types have in common

static void ns_get(struct ns_common* ns) {
    __atomic_add_fetch(&ns->count, 1, __ATOMIC_RELAXED);
}

static void ns_put(struct ns_common* ns) {
    if (!ns) return;

    if (ns->type == CLONE_NEWUSER) {
        put_user_ns((struct user_namespace*)ns);
        return;
    }

    if (ns->type == CLONE_NEWNS) {
        put_mnt_ns((struct mnt_namespace*)ns);
        return;
    }

    if (ns->type == CLONE_NEWPID) {
        put_pid_ns((struct pid_namespace*)ns);
        return;
    }

    if (ns->type == CLONE_NEWNET) {
        put_net((struct net*)ns);
        return;
    }

#ifdef CONFIG_SYSVIPC
    if (ns->type == CLONE_NEWIPC) {
        put_ipc_ns((struct ipc_namespace*)ns);
        return;
    }
#endif

    if (__atomic_sub_fetch(&ns->count, 1, __ATOMIC_ACQ_REL)) return;

    switch (ns->type) {
    case CLONE_NEWUTS:
        put_user_ns(((struct uts_namespace*)ns)->user_ns);
        kfree(ns);
        break;
    }
}

static struct user_namespace* ns_owner(struct ns_common* ns) {
    switch (ns->type) {
    case CLONE_NEWUSER:
        return ((struct user_namespace*)ns)->parent;
    case CLONE_NEWNS:
        return ((struct mnt_namespace*)ns)->user_ns;
    case CLONE_NEWUTS:
        return ((struct uts_namespace*)ns)->user_ns;
    case CLONE_NEWPID:
        return ((struct pid_namespace*)ns)->user_ns;
    case CLONE_NEWNET:
        return ((struct net*)ns)->user_ns;
#ifdef CONFIG_SYSVIPC
    case CLONE_NEWIPC:
        return ((struct ipc_namespace*)ns)->user_ns;
#endif
    default:
        return NULL;
    }
}

// With a reference, or NULL. tasklist_lock keeps the task from changing it.
static struct ns_common* task_ns(struct task_struct* task, u32 type) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct nsproxy* proxy = task->nsproxy;
    struct ns_common* ns = NULL;

    if (proxy) {
        switch (type) {
        case CLONE_NEWUSER:
            ns = &task->cred.user_ns->ns;
            break;
        case CLONE_NEWNS:
            ns = &proxy->mnt_ns->ns;
            break;
        case CLONE_NEWUTS:
            ns = &proxy->uts_ns->ns;
            break;
        case CLONE_NEWPID:
            ns = &task->pid_ns->ns;
            break;
        case CLONE_NEWNET:
            ns = &proxy->net_ns->ns;
            break;
#ifdef CONFIG_SYSVIPC
        case CLONE_NEWIPC:
            ns = &proxy->ipc_ns->ns;
            break;
#endif
        }
    }

    if (ns)
        ns_get(ns);

    lock_release_irqrestore(&tasklist_lock, flags);

    return ns;
}

// The namespaces of a task

void get_nsproxy(struct nsproxy* ns) {
    __atomic_add_fetch(&ns->count, 1, __ATOMIC_RELAXED);
}

void put_nsproxy(struct nsproxy* ns) {
    if (!ns || __atomic_sub_fetch(&ns->count, 1, __ATOMIC_ACQ_REL)) return;

    if (ns->mnt_ns)
        ns_put(&ns->mnt_ns->ns);

    if (ns->uts_ns)
        ns_put(&ns->uts_ns->ns);

    if (ns->pid_ns)
        ns_put(&ns->pid_ns->ns);

    put_net(ns->net_ns);
#ifdef CONFIG_SYSVIPC
    put_ipc_ns(ns->ipc_ns);
#endif

    kfree(ns);
}

void switch_task_namespaces(struct nsproxy* ns) {
    u64 flags = lock_acquire_irqsave(&tasklist_lock);
    struct nsproxy* old = current->nsproxy;

    current->nsproxy = ns;
    lock_release_irqrestore(&tasklist_lock, flags);
    put_nsproxy(old);
}

// A copy that shares everything
static struct nsproxy* clone_nsproxy(const struct nsproxy* old) {
    struct nsproxy* ns = kmalloc(sizeof(*ns));
    if (!ns) return NULL;

    *ns = *old;
    ns->count = 1;
    ns_get(&ns->mnt_ns->ns);
    ns_get(&ns->uts_ns->ns);
    ns_get(&ns->pid_ns->ns);
    get_net(ns->net_ns);
#ifdef CONFIG_SYSVIPC
    ns_get(&ns->ipc_ns->ns);
#endif

    return ns;
}

// New namespaces of the types in `flags`, which belong to `user_ns`. `fs` are the directories of
// the task that will be in them.
static struct nsproxy* create_namespaces(u64 flags, const struct nsproxy* old, struct user_namespace* user_ns,
                                         struct fs_struct* fs) {
    struct nsproxy* ns = clone_nsproxy(old);
    int error = -ENOMEM;

    if (!ns) return ERR_PTR(error);

    if (flags & CLONE_NEWUTS) {
        ns_put(&ns->uts_ns->ns);
        ns->uts_ns = copy_uts_ns(old->uts_ns, user_ns);
        if (!ns->uts_ns) goto fail;
    }

    if (flags & CLONE_NEWPID) {
        struct pid_namespace* pid_ns = create_pid_ns(old->pid_ns, user_ns);

        if (IS_ERR(pid_ns)) {
            error = PTR_ERR(pid_ns);
            goto fail;
        }

        ns_put(&ns->pid_ns->ns);
        ns->pid_ns = pid_ns;
    }

    if (flags & CLONE_NEWNET) {
        struct net* net = create_net_ns(user_ns);

        if (IS_ERR(net)) {
            error = PTR_ERR(net);
            goto fail;
        }

        put_net(ns->net_ns);
        ns->net_ns = net;
    }

#ifdef CONFIG_SYSVIPC
    if (flags & CLONE_NEWIPC) {
        put_ipc_ns(ns->ipc_ns);
        ns->ipc_ns = create_ipc_ns(user_ns);
        if (!ns->ipc_ns) goto fail;
    }
#endif

    // The last one, as it also changes the directories
    if (flags & CLONE_NEWNS) {
        ns_put(&ns->mnt_ns->ns);
        ns->mnt_ns = copy_mnt_ns(old->mnt_ns, user_ns, fs);
        if (!ns->mnt_ns) goto fail;
    }

    return ns;

fail:
    put_nsproxy(ns);

    return ERR_PTR(error);
}

int copy_namespaces(u64 flags, struct task_struct* task) {
    struct nsproxy* old = task->nsproxy;

    flags &= CLONE_NAMESPACES & ~CLONE_NEWUSER;

    if (!flags) {
        get_nsproxy(old);
        return 0;
    }

    task->nsproxy = NULL;

    if (!cred_capable(&task->cred, task->cred.user_ns, CAP_SYS_ADMIN)) return -EPERM;

    struct nsproxy* ns = create_namespaces(flags, old, task->cred.user_ns, task->fs);
    if (IS_ERR(ns)) return PTR_ERR(ns);

    task->nsproxy = ns;

    return 0;
}

// Leaves what the task shares with others

static int unshare_fs(void) {
    if (__atomic_load_n(&current->fs->count, __ATOMIC_ACQUIRE) == 1) return 0;

    struct fs_struct* fs = dup_fs(current->fs);
    if (!fs) return -ENOMEM;

    task_set_fs(fs);

    return 0;
}

static int unshare_files(void) {
    if (__atomic_load_n(&current->files->count, __ATOMIC_ACQUIRE) == 1) return 0;

    struct files_struct* files = dup_files(current->files);
    if (!files) return -ENOMEM;

    task_set_files(files);

    return 0;
}

SYSCALL_DEFINE1(unshare, u64, flags) {
    const u64 shared = CLONE_THREAD | CLONE_FS | CLONE_SIGHAND | CLONE_VM | CLONE_FILES | CLONE_SYSVSEM;

    if (flags & ~(shared | SUPPORTED)) return -EINVAL;

    // Threads share their credentials' namespace, and directories depend on that of the mounts
    if (flags & CLONE_NEWUSER)
        flags |= CLONE_THREAD | CLONE_FS;

    if (flags & CLONE_NEWNS)
        flags |= CLONE_FS;

    // These cannot be taken apart
    if ((flags & (CLONE_THREAD | CLONE_SIGHAND | CLONE_VM)) && current->signal->nr_threads > 1) return -EINVAL;

    struct cred cred = current->cred;
    struct user_namespace* user_ns = NULL;
    struct nsproxy* ns = NULL;
    int result = 0;

    if (flags & CLONE_NEWUSER) {
        user_ns = create_user_ns(&cred);
        if (IS_ERR(user_ns)) return PTR_ERR(user_ns);

        cred_enter_user_ns(&cred, user_ns);
    }

    if (flags & CLONE_FS)
        result = unshare_fs();

    if (!result && (flags & CLONE_FILES))
        result = unshare_files();

    if (!result && (flags & CLONE_NAMESPACES & ~CLONE_NEWUSER)) {
        ns = cred_capable(&cred, cred.user_ns, CAP_SYS_ADMIN)
            ? create_namespaces(flags, current->nsproxy, cred.user_ns, current->fs) : ERR_PTR(-EPERM);

        if (IS_ERR(ns)) {
            result = PTR_ERR(ns);
            ns = NULL;
        }
    }

    if (result) {
        put_user_ns(user_ns);
        return result;
    }

    if (user_ns) {
        // The new one keeps its parent, so others can still look at the old credentials
        struct user_namespace* old = current->cred.user_ns;

        commit_creds(&cred);
        put_user_ns(old);
    }

#ifdef CONFIG_SYSVIPC
    if (flags & (CLONE_SYSVSEM | CLONE_NEWIPC))
        exit_sem(current);
#endif

    if (ns)
        switch_task_namespaces(ns);

    return 0;
}

// Files that stand for a namespace

static void nsfs_evict(struct inode* inode) {
    ns_put(inode->private_data);
}

static const struct super_operations nsfs_ops = { .evict_inode = nsfs_evict };
static struct file_system_type nsfs_type = { .name = "nsfs" };
static struct super_block nsfs_sb = {
    .type = &nsfs_type, .s_op = &nsfs_ops, .count = 1, .next_ino = 1, .magic = NSFS_MAGIC, .dev = MKDEV(0, 0xFFFF2),
};

static const struct file_operations ns_fops;

static cstr type_name(u32 type) {
    switch (type) {
    case CLONE_NEWUSER: return "user";
    case CLONE_NEWNS:   return "mnt";
    case CLONE_NEWUTS:  return "uts";
    case CLONE_NEWPID:  return "pid";
    case CLONE_NEWNET:  return "net";
    case CLONE_NEWIPC:  return "ipc";
    default:            return "?";
    }
}

// Takes over a reference to the namespace
static struct inode* ns_inode(struct ns_common* ns) {
    struct inode* inode = new_inode(&nsfs_sb, S_IFREG | 0444);

    if (!inode) {
        ns_put(ns);
        return NULL;
    }

    inode->ino = ns->id;
    inode->private_data = ns;
    inode->i_fop = &ns_fops;

    return inode;
}

int ns_get_path(struct task_struct* task, u32 type, struct path* out) {
    struct ns_common* ns = task_ns(task, type);
    if (!ns) return -ENOENT;

    struct inode* inode = ns_inode(ns);

    return inode ? pseudo_path(inode, type_name(type), out) : -ENOMEM;
}

// Whether it can be mounted, which keeps the namespace. One of mounts must be older than that
// which it gets into, as the two could otherwise keep each other forever.
bool ns_can_mount(const struct inode* inode) {
    if (inode->sb != &nsfs_sb) return false;

    const struct ns_common* ns = inode->private_data;

    return ns->type != CLONE_NEWNS || ns->id < current->nsproxy->mnt_ns->ns.id;
}

static int open_ns(struct ns_common* ns) {
    struct inode* inode = ns_inode(ns);
    if (!inode) return -ENOMEM;

    struct file* file = alloc_file_pseudo(inode, &ns_fops, O_RDONLY, type_name(ns->type));

    iput(inode);

    if (!file) return -ENOMEM;

    int fd = fd_install(file, 0, true);

    if (fd < 0)
        fput(file);

    return fd;
}

static int ns_ioctl(struct file* file, u64 cmd, void* arg) {
    struct ns_common* ns = file->inode->private_data;

    switch (cmd) {
    case NS_GET_USERNS:
    case NS_GET_PARENT: {
        struct user_namespace* owner = ns_owner(ns);

        if (cmd == NS_GET_PARENT && ns->type == CLONE_NEWPID) {
            struct pid_namespace* parent = ((struct pid_namespace*)ns)->parent;

            return ns == &current->pid_ns->ns || !parent ? -EPERM : open_ns(&get_pid_ns(parent)->ns);
        }

        if (cmd == NS_GET_PARENT && ns->type != CLONE_NEWUSER) return -EINVAL;

        // Only what is inside of the namespace of the caller can be seen
        for (struct user_namespace* at = owner; at != current->cred.user_ns; at = at->parent) {
            if (!at) return -EPERM;
        }

        return open_ns(&get_user_ns(owner)->ns);
    }
    case NS_GET_NSTYPE:
        return ns->type;
    case NS_GET_OWNER_UID:
        if (ns->type != CLONE_NEWUSER) return -EINVAL;

        return put_user(from_kuid_munged(current->cred.user_ns, ((struct user_namespace*)ns)->owner), (uid_t*)arg)
            ? -EFAULT : 0;
    default:
        return -ENOTTY;
    }
}

static const struct file_operations ns_fops = { .ioctl = ns_ioctl };

// Entering them

static int enter_user_ns(struct user_namespace* ns) {
    if (ns == current->cred.user_ns) return -EINVAL;
    if (current->signal->nr_threads > 1 || __atomic_load_n(&current->fs->count, __ATOMIC_ACQUIRE) != 1) return -EINVAL;
    if (!ns_capable(ns, CAP_SYS_ADMIN)) return -EPERM;

    struct cred cred = current->cred;
    struct user_namespace* old = cred.user_ns;

    // Having rights in it means that it is below the old one, which it therefore keeps
    cred_enter_user_ns(&cred, get_user_ns(ns));
    commit_creds(&cred);
    put_user_ns(old);

    return 0;
}

static int enter_ns(struct ns_common* ns) {
    if (ns->type == CLONE_NEWUSER) return enter_user_ns((struct user_namespace*)ns);

    if (!ns_capable(ns_owner(ns), CAP_SYS_ADMIN) || !ns_capable(current->cred.user_ns, CAP_SYS_ADMIN)) return -EPERM;

    if (ns->type == CLONE_NEWNS) {
        if (!ns_capable(current->cred.user_ns, CAP_SYS_CHROOT)) return -EPERM;
        if (__atomic_load_n(&current->fs->count, __ATOMIC_ACQUIRE) != 1) return -EINVAL;
    }

    // Only down, or a task could leave the namespace it is in
    if (ns->type == CLONE_NEWPID) {
        struct pid_namespace* at = (struct pid_namespace*)ns;

        while (at && at != current->pid_ns)
            at = at->parent;

        if (!at) return -EINVAL;
    }

    struct nsproxy* proxy = clone_nsproxy(current->nsproxy);
    if (!proxy) return -ENOMEM;

    ns_get(ns);

    switch (ns->type) {
    case CLONE_NEWNS:
        ns_put(&proxy->mnt_ns->ns);
        proxy->mnt_ns = (struct mnt_namespace*)ns;
        enter_mnt_ns(proxy->mnt_ns);
        break;
    case CLONE_NEWUTS:
        ns_put(&proxy->uts_ns->ns);
        proxy->uts_ns = (struct uts_namespace*)ns;
        break;
    case CLONE_NEWPID:
        ns_put(&proxy->pid_ns->ns);
        proxy->pid_ns = (struct pid_namespace*)ns;
        break;
    case CLONE_NEWNET:
        put_net(proxy->net_ns);
        proxy->net_ns = (struct net*)ns;
        break;
#ifdef CONFIG_SYSVIPC
    case CLONE_NEWIPC:
        exit_sem(current);
        put_ipc_ns(proxy->ipc_ns);
        proxy->ipc_ns = (struct ipc_namespace*)ns;
        break;
#endif
    }

    switch_task_namespaces(proxy);

    return 0;
}

SYSCALL_DEFINE2(setns, int, fd, int, type) {
    struct file* file = fget(fd);
    if (!file) return -EBADF;

    int result = -EINVAL;

    if (file->f_op == &ns_fops) {
        struct ns_common* ns = file->inode->private_data;

        if (!type || (u32)type == ns->type)
            result = enter_ns(ns);
    }

    fput(file);

    return result;
}
