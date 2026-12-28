#include <nucleus/time/timer.h>
#include <nucleus/util/rcu.h>
#include "sysfs.h"

mutex_t sysfs_lock = MUTEX_INIT;
struct sysfs_node sysfs_root = {
    .type = NODE_DIR, .name = "", .ino = 1, .mode = S_IFDIR | 0555, .children = LIST_HEAD_INIT(sysfs_root.children),
    .sibling = LIST_HEAD_INIT(sysfs_root.sibling), .count = 1,
};

static u64 last_ino = 1;
static DECLARE_WAIT_QUEUE_HEAD(node_idle);

struct sysfs_node* node_get(struct sysfs_node* node) {
    __atomic_add_fetch(&node->count, 1, __ATOMIC_RELAXED);
    return node;
}

void node_put(struct sysfs_node* node) {
    while (node && !__atomic_sub_fetch(&node->count, 1, __ATOMIC_ACQ_REL)) {
        struct sysfs_node* parent = node->parent;

        if (node->type == NODE_LINK)
            node_put(node->target);

        kfree(node->name);
        kfree(node);
        node = parent;
    }
}

bool node_activate(struct sysfs_node* node) {
    mutex_lock(&sysfs_lock);

    bool alive = !node->dead;

    if (alive)
        __atomic_add_fetch(&node->active, 1, __ATOMIC_RELAXED);

    mutex_unlock(&sysfs_lock);

    return alive;
}

void node_deactivate(struct sysfs_node* node) {
    if (!__atomic_sub_fetch(&node->active, 1, __ATOMIC_SEQ_CST))
        wake_up_all(&node_idle);
}

struct sysfs_node* node_find(struct sysfs_node* dir, cstr name) {
    struct sysfs_node* node;

    list_for_each_entry(node, &dir->children, sibling) {
        if (!strcmp(node->name, name)) return node;
    }

    return NULL;
}

// Returns the node with the reference that the tree has, or an error in *error
static struct sysfs_node* add_node(struct sysfs_node* dir, enum node_type type, cstr name, mode_t mode,
                                   struct kobject* kobj, const void* data, int* error) {
    struct sysfs_node* node = kzalloc(sizeof(*node));
    char* copy = kstrdup(name);

    *error = -ENOMEM;

    if (!node || !copy) {
        kfree(node);
        kfree(copy);
        return NULL;
    }

    node->type = type;
    node->name = copy;
    node->mode = mode;
    node->kobj = kobj;
    node->time = ktime_get_real_ns();
    node->count = 1;
    INIT_LIST_HEAD(&node->children);
    init_waitqueue_head(&node->wait);

    if (type == NODE_LINK)
        node->target = node_get((struct sysfs_node*)data);
    else
        node->attr = data;

    mutex_lock(&sysfs_lock);
    *error = dir->dead ? -ENOENT : node_find(dir, name) ? -EEXIST : 0;

    if (!*error) {
        node->parent = node_get(dir);
        node->ino = ++last_ino;
        list_add_tail(&node->sibling, &dir->children);
        dir->subdirs += type == NODE_DIR;
    }

    mutex_unlock(&sysfs_lock);

    if (*error) {
        node_put(node);
        return NULL;
    }

    return node;
}

// Takes a node and all below it out of the tree, and puts them on a list. A loop, as
// the stack of the kernel is small.
static void unlink_tree(struct sysfs_node* top, struct list_head* removed) {
    struct sysfs_node* node = top;

    while (!top->dead) {
        while (!list_empty(&node->children))
            node = list_entry(node->children.next, struct sysfs_node, sibling);

        struct sysfs_node* parent = node->parent;

        node->dead = true;
        list_del(&node->sibling);
        list_add_tail(&node->sibling, removed);
        parent->subdirs -= node->type == NODE_DIR;
        node = parent;
    }
}

static void remove_node(struct sysfs_node* node) {
    LIST_HEAD(removed);

    mutex_lock(&sysfs_lock);

    if (node && !node->dead)
        unlink_tree(node, &removed);

    mutex_unlock(&sysfs_lock);

    while (!list_empty(&removed)) {
        struct sysfs_node* next = list_entry(removed.next, struct sysfs_node, sibling);

        list_del(&next->sibling);
        wait_event(node_idle, !__atomic_load_n(&next->active, __ATOMIC_SEQ_CST));
        wake_up_poll(&next->wait, POLLHUP | POLLERR);
        node_put(next);
    }
}

static struct sysfs_node* find_get(struct sysfs_node* dir, cstr name) {
    mutex_lock(&sysfs_lock);

    struct sysfs_node* node = dir ? node_find(dir, name) : NULL;

    if (node)
        node_get(node);

    mutex_unlock(&sysfs_lock);

    return node;
}

static void remove_name(struct kobject* kobj, cstr name) {
    struct sysfs_node* node = find_get(kobj->sd, name);

    remove_node(node);
    node_put(node);
}

int sysfs_rename_dir(struct kobject* kobj, cstr name) {
    struct sysfs_node* node = kobj->sd;
    char* copy = kstrdup(name);
    int error = 0;

    if (!copy) return -ENOMEM;

    mutex_lock(&sysfs_lock);

    if (!node || node->dead)
        error = -ENOENT;
    else if (node_find(node->parent, name))
        error = -EEXIST;

    if (!error) {
        char* old = node->name;

        node->name = copy;
        copy = old;
    }

    mutex_unlock(&sysfs_lock);
    synchronize_rcu();
    kfree(copy);

    return error;
}

int sysfs_create_dir(struct kobject* kobj) {
    struct sysfs_node* parent = kobj->parent ? kobj->parent->sd : &sysfs_root;
    int error;

    if (!parent) return -ENOENT;

    struct sysfs_node* node = add_node(parent, NODE_DIR, kobj->name, S_IFDIR | 0755, kobj, NULL, &error);

    if (node)
        kobj->sd = node_get(node);

    return error;
}

void sysfs_remove_dir(struct kobject* kobj) {
    struct sysfs_node* node = kobj->sd;

    if (!node) return;

    remove_node(node);
    kobj->sd = NULL;
    node_put(node);
}

static int add_file(struct sysfs_node* dir, struct kobject* kobj, const struct attribute* attr, mode_t mode) {
    int error;

    add_node(dir, NODE_FILE, attr->name, S_IFREG | mode, kobj, attr, &error);

    return error;
}

int sysfs_create_file(struct kobject* kobj, const struct attribute* attr) {
    return kobj->sd ? add_file(kobj->sd, kobj, attr, attr->mode) : -ENOENT;
}

void sysfs_remove_file(struct kobject* kobj, const struct attribute* attr) {
    remove_name(kobj, attr->name);
}

int sysfs_create_bin_file(struct kobject* kobj, const struct bin_attribute* attr) {
    int error;

    if (!kobj->sd) return -ENOENT;

    add_node(kobj->sd, NODE_BIN, attr->attr.name, S_IFREG | attr->attr.mode, kobj, attr, &error);

    return error;
}

void sysfs_remove_bin_file(struct kobject* kobj, const struct bin_attribute* attr) {
    remove_name(kobj, attr->attr.name);
}

int sysfs_create_group(struct kobject* kobj, const struct attribute_group* group) {
    struct sysfs_node* dir = kobj->sd;
    int error = 0;

    if (!dir) return -ENOENT;

    if (group->name) {
        dir = add_node(dir, NODE_DIR, group->name, S_IFDIR | 0755, kobj, NULL, &error);
        if (!dir) return error;
    }

    for (int i = 0; !error && group->attrs && group->attrs[i]; i++) {
        const struct attribute* attr = group->attrs[i];
        mode_t mode = group->is_visible ? group->is_visible(kobj, attr, i) : attr->mode;

        if (mode)
            error = add_file(dir, kobj, attr, mode);
    }

    for (int i = 0; !error && group->bin_attrs && group->bin_attrs[i]; i++) {
        const struct bin_attribute* attr = group->bin_attrs[i];

        add_node(dir, NODE_BIN, attr->attr.name, S_IFREG | attr->attr.mode, kobj, attr, &error);
    }

    if (error)
        sysfs_remove_group(kobj, group);

    return error;
}

void sysfs_remove_group(struct kobject* kobj, const struct attribute_group* group) {
    if (group->name) {
        remove_name(kobj, group->name);
        return;
    }

    for (int i = 0; group->attrs && group->attrs[i]; i++)
        remove_name(kobj, group->attrs[i]->name);

    for (int i = 0; group->bin_attrs && group->bin_attrs[i]; i++)
        remove_name(kobj, group->bin_attrs[i]->attr.name);
}

int sysfs_create_groups(struct kobject* kobj, const struct attribute_group* const* groups) {
    int error = 0;

    for (int i = 0; !error && groups && groups[i]; i++)
        error = sysfs_create_group(kobj, groups[i]);

    return error;
}

int sysfs_create_link(struct kobject* kobj, struct kobject* target, cstr name) {
    int error;

    if (!kobj->sd || !target->sd) return -ENOENT;

    add_node(kobj->sd, NODE_LINK, name, S_IFLNK | 0777, NULL, target->sd, &error);

    return error;
}

void sysfs_remove_link(struct kobject* kobj, cstr name) {
    remove_name(kobj, name);
}

void sysfs_notify(struct kobject* kobj, cstr dir, cstr attr) {
    struct sysfs_node* parent = dir ? find_get(kobj->sd, dir) : kobj->sd ? node_get(kobj->sd) : NULL;
    struct sysfs_node* node = find_get(parent, attr);

    if (node) {
        __atomic_add_fetch(&node->events, 1, __ATOMIC_RELEASE);
        wake_up_poll(&node->wait, POLLERR | POLLPRI);
    }

    node_put(node);
    node_put(parent);
}

struct sysfs_node* sysfs_break_active_protection(struct kobject* kobj, const struct attribute* attr) {
    struct sysfs_node* node = find_get(kobj->sd, attr->name);

    if (node)
        node_deactivate(node);

    return node;
}

void sysfs_unbreak_active_protection(struct sysfs_node* node) {
    if (!node) return;

    // The one who called store() will take it back
    __atomic_add_fetch(&node->active, 1, __ATOMIC_RELAXED);
    node_put(node);
}
