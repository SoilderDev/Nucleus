#ifndef _SYSFS_INTERNAL_H
#define _SYSFS_INTERNAL_H

#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/dev/kobject.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/util/mutex.h>
#include <nucleus/util/wait.h>

enum node_type { NODE_DIR, NODE_FILE, NODE_BIN, NODE_LINK };

// A name in /sys. It exists whether /sys is mounted or not.
struct sysfs_node {
    enum node_type type;
    char* name;
    struct sysfs_node* parent;      // with a reference, also after it was removed
    struct kobject* kobj;           // only valid while the node is active
    union {
        const struct attribute* attr;
        const struct bin_attribute* bin;
        struct sysfs_node* target;  // of a link, with a reference
    };

    u64 ino;                        // rises in the order of the children
    mode_t mode;
    uid_t uid;
    gid_t gid;
    i64 time;

    struct list_head children;      // protected by sysfs_lock, like the next lines
    struct list_head sibling;
    u32 subdirs;
    bool dead;

    u32 count;                      // references to the memory
    u32 active;                     // calls to functions of the attribute
    u32 events;                     // from sysfs_notify()
    wait_queue_head_t wait;
};

extern mutex_t sysfs_lock;
extern struct sysfs_node sysfs_root;

struct sysfs_node* node_get(struct sysfs_node* node);
void node_put(struct sysfs_node* node);
struct sysfs_node* node_find(struct sysfs_node* dir, cstr name);        // with sysfs_lock

// Between these, the object of the node cannot go away. False if it has already.
bool node_activate(struct sysfs_node* node);
void node_deactivate(struct sysfs_node* node);

#endif // _SYSFS_INTERNAL_H
