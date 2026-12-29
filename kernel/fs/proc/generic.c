#include <nucleus/fs/proc_fs.h>
#include "internal.h"

// Entries that are made and removed while the system runs. An inode has a reference to its
// entry, which stays in memory for that long, but is marked as removed.

struct proc_dir_entry {
    char* name;
    char* target;                   // of a link
    struct proc_entry entry;        // what the rest of /proc sees
    struct proc_dir_entry* parent;
    struct list_head children, sibling;
    proc_show_t show;
    void* data;
    mutex_t lock;                   // held while show() runs
    bool removed;
    u32 count;
};

static mutex_t tree_lock = MUTEX_INIT;      // the lists. Comes after vfs_lock.
static struct proc_dir_entry root = { .children = LIST_HEAD_INIT(root.children), .count = 1 };

void pde_put(struct proc_dir_entry* pde) {
    if (!pde || __atomic_sub_fetch(&pde->count, 1, __ATOMIC_ACQ_REL)) return;

    kfree(pde->name);
    kfree(pde->target);
    kfree(pde);
}

bool pde_removed(struct proc_dir_entry* pde) {
    return __atomic_load_n(&pde->removed, __ATOMIC_ACQUIRE);
}

int pde_show(struct proc_dir_entry* pde, struct seq_file* m) {
    int result = 0;

    mutex_lock(&pde->lock);

    if (pde->removed)
        result = -ENOENT;
    else
        pde->show(m, pde->data);

    mutex_unlock(&pde->lock);

    return result;
}

int pde_lookup(struct inode* dir, cstr name, struct inode** out) {
    struct proc_dir_entry* parent = PROC_I(dir)->pde ? PROC_I(dir)->pde : &root;
    struct proc_dir_entry* pde;
    int result = -ENOENT;

    mutex_lock(&tree_lock);

    list_for_each_entry(pde, &parent->children, sibling) {
        if (strcmp(pde->name, name)) continue;

        *out = proc_new_inode(dir->sb, &pde->entry, NULL, FD_NONE);
        result = *out ? 0 : -ENOMEM;

        if (*out) {
            __atomic_add_fetch(&pde->count, 1, __ATOMIC_RELAXED);
            PROC_I(*out)->pde = pde;
        }

        break;
    }

    mutex_unlock(&tree_lock);

    return result;
}

// The entry number `index`. Returns 1, or 0 behind the last one.
int pde_dirent(struct file* file, struct dirent* out, u32 index) {
    struct proc_dir_entry* parent = PROC_I(file->inode)->pde ? PROC_I(file->inode)->pde : &root;
    struct proc_dir_entry* pde;
    int result = 0;

    mutex_lock(&tree_lock);

    list_for_each_entry(pde, &parent->children, sibling) {
        if (index--) continue;

        result = proc_dirent(file, out, pde->name, pde->entry.mode, file->pos + 1);
        break;
    }

    mutex_unlock(&tree_lock);

    return result;
}

static int pde_iterate(struct file* file, struct dirent* out) {
    if (proc_dot_entries(file, out)) return 1;

    return pde_dirent(file, out, file->pos - 2);
}

static bool pde_revalidate(struct inode* dir, cstr name, struct inode* inode) {
    (void)dir;
    (void)name;

    return !pde_removed(PROC_I(inode)->pde);
}

static const struct inode_operations pde_dir_iops = { .lookup = pde_lookup, .revalidate = pde_revalidate };
static const struct file_operations pde_dir_fops = { .iterate = pde_iterate };

static struct proc_dir_entry* create(cstr name, struct proc_dir_entry* parent) {
    struct proc_dir_entry* pde = kzalloc(sizeof(*pde));

    if (!pde) return NULL;

    pde->name = kstrdup(name);

    if (!pde->name) {
        kfree(pde);
        return NULL;
    }

    pde->entry.name = pde->name;
    pde->parent = parent ? parent : &root;
    pde->count = 1;
    mutex_init(&pde->lock);
    INIT_LIST_HEAD(&pde->children);

    return pde;
}

static struct proc_dir_entry* add(struct proc_dir_entry* pde) {
    struct proc_dir_entry* other;
    bool exists = false;

    mutex_lock(&tree_lock);

    list_for_each_entry(other, &pde->parent->children, sibling) {
        if (!strcmp(other->name, pde->name))
            exists = true;
    }

    if (!exists)
        list_add_tail(&pde->sibling, &pde->parent->children);

    mutex_unlock(&tree_lock);

    if (exists) {
        pr_err("proc: there is a %s already\n", pde->name);
        pde_put(pde);
        return NULL;
    }

    return pde;
}

struct proc_dir_entry* proc_mkdir(cstr name, struct proc_dir_entry* parent) {
    struct proc_dir_entry* pde = create(name, parent);

    if (!pde) return NULL;

    pde->entry.mode = S_IFDIR | 0555;
    pde->entry.iops = &pde_dir_iops;
    pde->entry.fops = &pde_dir_fops;

    return add(pde);
}

struct proc_dir_entry* proc_create_single_data(cstr name, mode_t mode, struct proc_dir_entry* parent,
                                               proc_show_t show, void* data) {
    struct proc_dir_entry* pde = create(name, parent);

    if (!pde) return NULL;

    pde->entry.mode = S_IFREG | (mode ? mode : 0444);
    pde->show = show;
    pde->data = data;

    return add(pde);
}

struct proc_dir_entry* proc_symlink(cstr name, struct proc_dir_entry* parent, cstr target) {
    struct proc_dir_entry* pde = create(name, parent);

    if (!pde) return NULL;

    pde->target = kstrdup(target);

    if (!pde->target) {
        pde_put(pde);
        return NULL;
    }

    pde->entry.mode = S_IFLNK | 0777;
    pde->entry.text = pde->target;

    return add(pde);
}

void proc_remove(struct proc_dir_entry* pde) {
    if (!pde) return;

    while (!list_empty(&pde->children))
        proc_remove(list_entry(pde->children.next, struct proc_dir_entry, sibling));

    mutex_lock(&tree_lock);
    list_del(&pde->sibling);
    mutex_unlock(&tree_lock);

    // Waits for show()
    mutex_lock(&pde->lock);
    __atomic_store_n(&pde->removed, true, __ATOMIC_RELEASE);
    mutex_unlock(&pde->lock);
    pde_put(pde);
}
