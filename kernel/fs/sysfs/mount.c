#include <nucleus/init.h>
#include "sysfs.h"

// Shows the tree of nodes as a file system. There is one superblock, as all mounts
// show the same.

#define SYSFS_MAGIC 0x62656572

static struct super_block* sysfs_sb;

// An open attribute. The text is made when it is read from the start.
struct open_file {
    mutex_t lock;
    char* page;
    usize length;
    bool filled;
    u32 events;                     // when it was read
};

static struct sysfs_node* NODE(struct inode* inode) {
    return inode->private_data;
}

// Files ---------------------------------------------------------------------------

static int sysfs_open(struct inode* inode, struct file* file) {
    struct sysfs_node* node = NODE(inode);

    if (!node_activate(node)) return -ENODEV;

    bool can_read, can_write;

    if (node->type == NODE_BIN) {
        can_read = node->bin->read;
        can_write = node->bin->write;
    } else {
        const struct sysfs_ops* ops = node->kobj->ktype->sysfs_ops;

        can_read = ops && ops->show;
        can_write = ops && ops->store;
    }

    node_deactivate(node);

    // Also for user 0, whom the mode does not stop
    if ((file->mode & FMODE_READ) && (!can_read || !(node->mode & 0444))) return -EACCES;
    if ((file->mode & FMODE_WRITE) && (!can_write || !(node->mode & 0222))) return -EACCES;

    struct open_file* of = kzalloc(sizeof(*of));
    if (!of) return -ENOMEM;

    mutex_init(&of->lock);
    of->events = __atomic_load_n(&node->events, __ATOMIC_ACQUIRE);
    file->private_data = of;

    return 0;
}

static void sysfs_release(struct inode* inode, struct file* file) {
    struct open_file* of = file->private_data;

    (void)inode;
    kfree(of->page);
    kfree(of);
}

static int fill_page(struct sysfs_node* node, struct open_file* of) {
    if (!of->page)
        of->page = kmalloc(PAGE_SIZE);

    if (!of->page) return -ENOMEM;
    if (!node_activate(node)) return -ENODEV;

    // What changes from now on is an event
    of->events = __atomic_load_n(&node->events, __ATOMIC_ACQUIRE);
    memset(of->page, 0, PAGE_SIZE);

    ssize_t length = node->kobj->ktype->sysfs_ops->show(node->kobj, node->attr, of->page);

    node_deactivate(node);

    if (length < 0) return length;

    of->length = (usize)length < PAGE_SIZE ? (usize)length : PAGE_SIZE - 1;
    of->filled = true;

    return 0;
}

static ssize_t sysfs_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct sysfs_node* node = NODE(file->inode);
    struct open_file* of = file->private_data;

    if (node->type == NODE_BIN) {
        const struct bin_attribute* bin = node->bin;

        if (!count) return 0;
        if (!node_activate(node)) return -ENODEV;

        if (bin->size && (u64)*pos >= bin->size)
            count = 0;
        else if (bin->size && count > bin->size - *pos)
            count = bin->size - *pos;

        ssize_t done = count ? bin->read(file, node->kobj, bin, buf, *pos, count) : 0;

        node_deactivate(node);

        if (done > 0)
            *pos += done;

        return done;
    }

    mutex_lock(&of->lock);

    ssize_t result = !*pos || !of->filled ? fill_page(node, of) : 0;

    if (!result && (u64)*pos < of->length) {
        result = of->length - *pos < count ? of->length - *pos : count;
        memcpy(buf, of->page + *pos, result);
        *pos += result;
    }

    mutex_unlock(&of->lock);

    return result;
}

static ssize_t sysfs_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct sysfs_node* node = NODE(file->inode);
    bool bin = node->type == NODE_BIN;

    if (count > PAGE_SIZE - 1)
        count = PAGE_SIZE - 1;

    char* text = kmalloc(count + 1);
    if (!text) return -ENOMEM;

    memcpy(text, buf, count);
    text[count] = '\0';

    ssize_t result = -ENODEV;

    if (node_activate(node)) {
        if (!bin)
            result = node->kobj->ktype->sysfs_ops->store(node->kobj, node->attr, text, count);
        else if (node->bin->size && (u64)*pos >= node->bin->size)
            result = count ? -EFBIG : 0;
        else
            result = node->bin->write(file, node->kobj, node->bin, text, *pos, count);

        node_deactivate(node);
    }

    kfree(text);

    if (result > 0)
        *pos += result;

    return result;
}

static short sysfs_poll(struct file* file, poll_table_t* table) {
    struct sysfs_node* node = NODE(file->inode);
    struct open_file* of = file->private_data;

    poll_wait(file, &node->wait, table);

    bool changed = __atomic_load_n(&node->events, __ATOMIC_ACQUIRE) != of->events ||
                   __atomic_load_n(&node->dead, __ATOMIC_ACQUIRE);

    return POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | (changed ? POLLERR | POLLPRI : 0);
}

static const struct file_operations sysfs_file_fops = {
    .open = sysfs_open,
    .release = sysfs_release,
    .read = sysfs_read,
    .write = sysfs_write,
    .poll = sysfs_poll,
};

// Inodes ----------------------------------------------------------------------

static int sysfs_setattr(struct inode* inode, mode_t mode, uid_t uid, gid_t gid) {
    struct sysfs_node* node = NODE(inode);

    // The inode can be thrown away
    mutex_lock(&sysfs_lock);
    node->mode = mode;
    node->uid = uid;
    node->gid = gid;
    mutex_unlock(&sysfs_lock);

    return 0;
}

static int sysfs_truncate(struct inode* inode, off_t size) {
    (void)inode;
    (void)size;

    return 0;       // for programs that open files with O_TRUNC
}

static ssize_t sysfs_readlink(struct inode* inode, char* buf, usize size) {
    struct sysfs_node* link = NODE(inode);
    char* text = kmalloc(VFS_PATH_MAX);
    if (!text) return -ENOMEM;

    usize at = VFS_PATH_MAX, start = 0;

    mutex_lock(&sysfs_lock);

    // Up to the first directory that both are in, and down again. The name of the
    // target is always the last part, also if the link is inside of it.
    struct sysfs_node* common = link->parent;
    bool fits = true;

    for (;; common = common->parent) {
        struct sysfs_node* node = link->target->parent;

        while (node && node != common)
            node = node->parent;

        if (node) break;

        fits = fits && start + 3 < VFS_PATH_MAX;

        if (fits) {
            memcpy(text + start, "../", 3);
            start += 3;
        }
    }

    for (struct sysfs_node* node = link->target; node != common; node = node->parent) {
        usize length = strlen(node->name);

        fits = fits && at >= start + length + 1;

        if (!fits) break;

        text[--at] = '/';
        at -= length;
        memcpy(text + at, node->name, length);
    }

    mutex_unlock(&sysfs_lock);

    // Without the slash at the end
    usize rest = at < VFS_PATH_MAX ? VFS_PATH_MAX - 1 - at : 0;
    ssize_t result = fits ? (ssize_t)(start + rest) : -ENAMETOOLONG;

    if (fits) {
        memmove(text + start, text + at, rest);

        if ((usize)result > size)
            result = size;

        memcpy(buf, text, result);
    }

    kfree(text);

    return result;
}

static const struct inode_operations sysfs_dir_iops;
static const struct file_operations sysfs_dir_fops;
static const struct inode_operations sysfs_file_iops = { .setattr = sysfs_setattr, .truncate = sysfs_truncate };
static const struct inode_operations sysfs_link_iops = { .setattr = sysfs_setattr, .readlink = sysfs_readlink };

// With sysfs_lock
static struct inode* make_inode(struct super_block* sb, struct sysfs_node* node) {
    struct inode* inode = new_inode(sb, node->mode);
    if (!inode) return NULL;

    inode->private_data = node_get(node);
    inode->ino = node->ino;
    inode->uid = node->uid;
    inode->gid = node->gid;
    inode->atime = inode->mtime = inode->ctime = node->time;

    switch (node->type) {
    case NODE_DIR:
        inode->nlink = 2 + node->subdirs;
        inode->i_op = &sysfs_dir_iops;
        inode->i_fop = &sysfs_dir_fops;
        break;
    case NODE_LINK:
        inode->i_op = &sysfs_link_iops;
        break;
    default:
        inode->size = node->type == NODE_BIN ? node->bin->size : PAGE_SIZE;
        inode->i_op = &sysfs_file_iops;
        inode->i_fop = &sysfs_file_fops;
    }

    return inode;
}

static int sysfs_lookup(struct inode* dir, cstr name, struct inode** out) {
    mutex_lock(&sysfs_lock);

    struct sysfs_node* node = node_find(NODE(dir), name);

    *out = node ? make_inode(dir->sb, node) : NULL;
    mutex_unlock(&sysfs_lock);

    return *out ? 0 : node ? -ENOMEM : -ENOENT;
}

static bool sysfs_revalidate(struct inode* dir, cstr name, struct inode* inode) {
    struct sysfs_node* node = NODE(inode);

    (void)dir;
    (void)name;

    // Nodes never move, so it is enough that this one still exists
    mutex_lock(&sysfs_lock);

    bool alive = !node->dead;

    if (node->type == NODE_DIR)
        inode->nlink = 2 + node->subdirs;

    mutex_unlock(&sysfs_lock);

    return alive;
}

static int sysfs_iterate(struct file* file, struct dirent* out) {
    struct sysfs_node* dir = NODE(file->inode);
    struct sysfs_node* node;
    int result = 0;

    memset(out, 0, sizeof(*out));

    if (file->pos < 2) {
        struct sysfs_node* which = file->pos && dir->parent ? dir->parent : dir;

        strcpy(out->d_name, file->pos ? ".." : ".");
        out->d_ino = which->ino;
        out->d_type = S_IFDIR >> 12;
        file->pos++;

        return 1;
    }

    mutex_lock(&sysfs_lock);

    // The numbers rise, so a position stays valid whatever happens
    list_for_each_entry(node, &dir->children, sibling) {
        if (dir->dead || (off_t)node->ino < file->pos) continue;

        strncpy(out->d_name, node->name, VFS_NAME_MAX);
        out->d_ino = node->ino;
        out->d_type = (node->mode & S_IFMT) >> 12;
        file->pos = node->ino + 1;
        result = 1;
        break;
    }

    mutex_unlock(&sysfs_lock);

    return result;
}

static const struct inode_operations sysfs_dir_iops = {
    .lookup = sysfs_lookup,
    .revalidate = sysfs_revalidate,
    .setattr = sysfs_setattr,
};

static const struct file_operations sysfs_dir_fops = { .iterate = sysfs_iterate };

static void sysfs_evict(struct inode* inode) {
    node_put(NODE(inode));
}

static const struct super_operations sysfs_sops = { .evict_inode = sysfs_evict };

static int sysfs_mount(struct file_system_type* type, u32 flags, cstr source, void* data, struct super_block** out) {
    (void)type;
    (void)flags;
    (void)source;
    (void)data;

    *out = sysfs_sb;

    return 0;
}

static struct file_system_type sysfs_type = { .name = "sysfs", .mount = sysfs_mount, .nodev = true, .userns_mount = true };

static int sysfs_init(void) {
    sysfs_sb = sb_alloc(&sysfs_type, &sysfs_sops);
    if (!sysfs_sb) return -ENOMEM;

    mutex_lock(&sysfs_lock);

    struct inode* root = make_inode(sysfs_sb, &sysfs_root);

    mutex_unlock(&sysfs_lock);

    if (root)
        sysfs_sb->root = d_make_root(root);

    if (!sysfs_sb->root) return -ENOMEM;

    sysfs_sb->magic = SYSFS_MAGIC;
    sysfs_sb->flags = SB_PRUNE;
    sysfs_sb->count = 1;            // stays when nobody has it mounted

    return register_filesystem(&sysfs_type);
}

fs_initcall(sysfs_init);
