#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/proc/sched.h>
#include "internal.h"

#define RAMFS_MAX_SIZE (1ULL << 30)
#define RAMFS_MAGIC    0x858458F6
#define TMPFS_MAGIC    0x01021994

#define PHYS_TO_VIRT(addr) ((u8*)((u64)(addr) + hhdm_offset))

extern u64 hhdm_offset;

// The contents are a table of pages, so that mappings can share them. Pages
// that were never written are missing and read as zeros.
typedef struct {
    u64* pages;
    u64 capacity;   // entries in the table
    u32 seals;
} ramfs_data_t;

static const struct inode_operations ramfs_dir_iops;
static const struct inode_operations ramfs_file_iops;
static const struct inode_operations ramfs_link_iops;
static const struct file_operations ramfs_dir_fops;
static const struct file_operations ramfs_file_fops;

static struct inode* ramfs_inode(struct super_block* sb, mode_t mode, dev_t rdev) {
    struct inode* inode = new_inode(sb, mode);
    if (!inode) return NULL;

    inode->rdev = rdev;

    if (S_ISDIR(mode)) {
        inode->i_op = &ramfs_dir_iops;
        inode->i_fop = &ramfs_dir_fops;
    } else if (S_ISLNK(mode)) {
        inode->i_op = &ramfs_link_iops;
    } else if (S_ISREG(mode)) {
        inode->private_data = kzalloc(sizeof(ramfs_data_t));

        if (!inode->private_data) {
            iput(inode);
            return NULL;
        }

        inode->i_op = &ramfs_file_iops;
        inode->i_fop = &ramfs_file_fops;
    }

    return inode;
}

static int ramfs_mknod(struct inode* dir, cstr name, mode_t mode, dev_t rdev, struct inode** out) {
    (void)name;

    struct inode* inode = ramfs_inode(dir->sb, mode, rdev);
    if (!inode) return -ENOMEM;

    if (S_ISDIR(mode))
        dir->nlink++;

    *out = inode;
    return 0;
}

static int ramfs_create(struct inode* dir, cstr name, mode_t mode, struct inode** out) {
    return ramfs_mknod(dir, name, mode, 0, out);
}

static int ramfs_symlink(struct inode* dir, cstr name, cstr target, struct inode** out) {
    int result = ramfs_mknod(dir, name, S_IFLNK | 0777, 0, out);
    if (result < 0) return result;

    (*out)->private_data = kstrdup(target);

    if (!(*out)->private_data) {
        iput(*out);
        return -ENOMEM;
    }

    (*out)->size = strlen(target);

    return 0;
}

static int ramfs_link(struct inode* dir, cstr name, struct inode* target) {
    (void)dir;
    (void)name;

    target->nlink++;
    return 0;
}

static int ramfs_unlink(struct inode* dir, cstr name, struct inode* inode) {
    (void)dir;
    (void)name;

    inode->nlink--;
    return 0;
}

static int ramfs_rmdir(struct inode* dir, cstr name, struct inode* inode) {
    (void)name;

    inode->nlink = 0;
    dir->nlink--;
    return 0;
}

static int ramfs_rename(struct inode* old_dir, cstr old_name, struct inode* new_dir,
                        cstr new_name, struct inode* inode, struct inode* replaced) {
    (void)old_name;
    (void)new_name;

    if (replaced) {
        if (S_ISDIR(replaced->mode)) {
            replaced->nlink = 0;
            new_dir->nlink--;
        } else {
            replaced->nlink--;
        }
    }

    if (S_ISDIR(inode->mode)) {
        old_dir->nlink--;
        new_dir->nlink++;
    }

    return 0;
}

static ssize_t ramfs_readlink(struct inode* inode, char* buf, usize size) {
    usize length = inode->size < size ? inode->size : size;

    memcpy(buf, inode->private_data, length);

    return length;
}

// Makes the table large enough for `size` bytes
u64 ramfs_page_count = 0;

static int ramfs_reserve(ramfs_data_t* data, u64 size) {
    u64 needed = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    if (size > RAMFS_MAX_SIZE) return -EFBIG;
    if (needed <= data->capacity) return 0;

    u64 capacity = data->capacity ? data->capacity * 2 : 8;

    if (capacity < needed)
        capacity = needed;

    u64* pages = kvzalloc(capacity * sizeof(u64));
    if (!pages) return -ENOSPC;

    if (data->capacity)
        memcpy(pages, data->pages, data->capacity * sizeof(u64));

    kvfree(data->pages);
    data->pages = pages;
    data->capacity = capacity;

    return 0;
}

static void ramfs_free_page(ramfs_data_t* data, u64 index) {
    if (!data->pages[index]) return;

    pmm_free((void*)data->pages[index]);
    data->pages[index] = 0;
    __atomic_sub_fetch(&ramfs_page_count, 1, __ATOMIC_RELAXED);
}

// The caller has reserved the entry. Returns NULL if out of memory.
static u8* ramfs_page(ramfs_data_t* data, u64 index) {
    if (!data->pages[index]) {
        data->pages[index] = (u64)pmm_alloc();

        if (data->pages[index])
            __atomic_add_fetch(&ramfs_page_count, 1, __ATOMIC_RELAXED);
    }

    return data->pages[index] ? PHYS_TO_VIRT(data->pages[index]) : NULL;
}

static int ramfs_resize(struct inode* inode, off_t size) {
    ramfs_data_t* data = inode->private_data;
    int result = ramfs_reserve(data, size);
    if (result < 0) return result;

    if ((u64)size < inode->size) {
        u64 index = size / PAGE_SIZE;
        u64 offset = size % PAGE_SIZE;

        // Bytes behind the new end must be zero if the file grows again
        if (offset && data->pages[index])
            memset(PHYS_TO_VIRT(data->pages[index]) + offset, 0, PAGE_SIZE - offset);

        if (offset)
            index++;

        for (; index < data->capacity; index++)
            ramfs_free_page(data, index);
    }

    inode->size = size;

    return 0;
}

static int ramfs_truncate(struct inode* inode, off_t size) {
    mutex_lock(&inode->lock);

    u32 seals = ((ramfs_data_t*)inode->private_data)->seals;
    bool sealed = (u64)size < inode->size ? seals & F_SEAL_SHRINK : (u64)size > inode->size && (seals & F_SEAL_GROW);
    int result = sealed ? -EPERM : ramfs_resize(inode, size);

    if (!result)
        inode->mtime = inode->ctime = current_time();

    mutex_unlock(&inode->lock);

    return result;
}

static ssize_t ramfs_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct inode* inode = file->inode;
    ramfs_data_t* data = inode->private_data;
    usize done = 0;

    mutex_lock(&inode->lock);

    if ((u64)*pos < inode->size && count > inode->size - *pos)
        count = inode->size - *pos;
    else if ((u64)*pos >= inode->size)
        count = 0;

    while (done < count) {
        u64 index = *pos / PAGE_SIZE;
        u64 offset = *pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset;

        if (chunk > count - done)
            chunk = count - done;

        if (data->pages[index])
            memcpy((u8*)buf + done, PHYS_TO_VIRT(data->pages[index]) + offset, chunk);
        else
            memset((u8*)buf + done, 0, chunk);

        done += chunk;
        *pos += chunk;
    }

    if (done)
        inode->atime = current_time();

    mutex_unlock(&inode->lock);

    return done;
}

static ssize_t ramfs_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct inode* inode = file->inode;
    ramfs_data_t* data = inode->private_data;

    if (!count) return 0;

    mutex_lock(&inode->lock);

    if (file->flags & O_APPEND)
        *pos = inode->size;

    usize done = 0;
    int error = 0;

    if (data->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
        error = -EPERM;
    else if ((data->seals & F_SEAL_GROW) && *pos + count > inode->size)
        error = -EPERM;
    else if ((u64)*pos >= RAMFS_MAX_SIZE)
        error = -EFBIG;
    else if (count > RAMFS_MAX_SIZE - *pos)
        count = RAMFS_MAX_SIZE - *pos;

    if (!error)
        error = ramfs_reserve(data, *pos + count);

    while (!error && done < count) {
        u64 offset = *pos % PAGE_SIZE;
        usize chunk = PAGE_SIZE - offset;
        u8* page = ramfs_page(data, *pos / PAGE_SIZE);

        if (!page) {
            error = -ENOSPC;
            break;
        }

        if (chunk > count - done)
            chunk = count - done;

        memcpy(page + offset, (const u8*)buf + done, chunk);
        done += chunk;
        *pos += chunk;

        if ((u64)*pos > inode->size)
            inode->size = *pos;
    }

    if (done)
        inode->mtime = inode->ctime = current_time();

    mutex_unlock(&inode->lock);

    return done ? (ssize_t)done : error;
}

// Mappings can have the pages, so they are not taken away but cleared
static void punch_hole(struct inode* inode, u64 start, u64 end) {
    ramfs_data_t* data = inode->private_data;

    if (end > inode->size)
        end = inode->size;

    while (start < end) {
        u64 offset = start % PAGE_SIZE;
        u64 chunk = PAGE_SIZE - offset < end - start ? PAGE_SIZE - offset : end - start;

        if (data->pages[start / PAGE_SIZE])
            memset(PHYS_TO_VIRT(data->pages[start / PAGE_SIZE]) + offset, 0, chunk);

        start += chunk;
    }
}

static int ramfs_fallocate(struct file* file, int mode, off_t offset, off_t length) {
    struct inode* inode = file->inode;
    ramfs_data_t* data = inode->private_data;
    u64 end = offset + length;
    int error = 0;

    mutex_lock(&inode->lock);

    bool grows = !(mode & FALLOC_FL_KEEP_SIZE) && end > inode->size;

    if (mode & FALLOC_FL_PUNCH_HOLE) {
        if (data->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
            error = -EPERM;
        else
            punch_hole(inode, offset, end);
    } else if (grows && (data->seals & F_SEAL_GROW)) {
        error = -EPERM;
    } else {
        error = ramfs_reserve(data, end);

        for (u64 index = offset / PAGE_SIZE; !error && index < (end + PAGE_SIZE - 1) / PAGE_SIZE; index++)
            error = ramfs_page(data, index) ? 0 : -ENOSPC;

        if (!error && grows)
            inode->size = end;
    }

    if (!error)
        inode->mtime = inode->ctime = current_time();

    mutex_unlock(&inode->lock);

    return error;
}

static int ramfs_get_page(struct file* file, u64 index, u64* phys) {
    struct inode* inode = file->inode;
    ramfs_data_t* data = inode->private_data;
    int result = -EIO;

    mutex_lock(&inode->lock);

    if (index < (inode->size + PAGE_SIZE - 1) / PAGE_SIZE) {
        result = ramfs_reserve(data, inode->size);

        if (!result && !ramfs_page(data, index))
            result = -ENOMEM;

        if (!result) {
            *phys = data->pages[index];
            pmm_get_page((void*)*phys);
        }
    }

    mutex_unlock(&inode->lock);

    return result;
}

static void ramfs_evict(struct inode* inode) {
    if (S_ISREG(inode->mode) && inode->private_data) {
        ramfs_data_t* data = inode->private_data;

        for (u64 i = 0; i < data->capacity; i++)
            ramfs_free_page(data, i);

        kvfree(data->pages);
        kfree(data);
    } else if (S_ISLNK(inode->mode)) {
        kfree(inode->private_data);
    } else if (S_ISFIFO(inode->mode)) {
        pipe_free(inode);
    }
}

static const struct inode_operations ramfs_dir_iops = {
    .create = ramfs_create,
    .mkdir = ramfs_create,
    .mknod = ramfs_mknod,
    .symlink = ramfs_symlink,
    .link = ramfs_link,
    .unlink = ramfs_unlink,
    .rmdir = ramfs_rmdir,
    .rename = ramfs_rename,
};

static const struct inode_operations ramfs_file_iops = {
    .truncate = ramfs_truncate,
};

static const struct inode_operations ramfs_link_iops = {
    .readlink = ramfs_readlink,
};

static const struct file_operations ramfs_dir_fops = {
    .iterate = dcache_readdir,
};

static const struct file_operations ramfs_file_fops = {
    .read = ramfs_read,
    .write = ramfs_write,
    .fallocate = ramfs_fallocate,
    .get_page = ramfs_get_page,
};

static void ramfs_put_super(struct super_block* sb) {
    kfree(sb->private_data);
}

static const struct super_operations ramfs_sops = {
    .evict_inode = ramfs_evict,
    .put_super = ramfs_put_super,
};

static struct file_system_type tmpfs_type;

static int ramfs_mount(struct file_system_type* type, u32 flags, cstr source, void* data,
                       struct super_block** out) {
    (void)flags;
    (void)source;

    struct super_block* sb = sb_alloc(type, &ramfs_sops);
    if (!sb) return -ENOMEM;

    sb->magic = RAMFS_MAGIC;

    sb->root = ramfs_make_root(sb);

    if (!sb->root) {
        kfree(sb);
        return -ENOMEM;
    }

    // tmpfs is the same with a sticky root that everybody can use
    struct inode* inode = sb->root->inode;
    u32 mode = type == &tmpfs_type ? 01777 : 0755;

    if (type == &tmpfs_type)
        sb->magic = TMPFS_MAGIC;

    mount_option(data, "mode", 8, &mode);

    // The owner is a number of the namespace of the caller
    const struct user_namespace* ns = current->cred.user_ns;
    u32 uid = from_kuid(ns, current->cred.fsuid), gid = from_kgid(ns, current->cred.fsgid);

    mount_option(data, "uid", 10, &uid);
    mount_option(data, "gid", 10, &gid);
    uid = make_kuid(ns, uid);
    gid = make_kgid(ns, gid);
    inode->uid = uid != INVALID_ID ? uid : inode->uid;
    inode->gid = gid != INVALID_ID ? gid : inode->gid;
    inode->mode = S_IFDIR | (mode & 07777);
    *out = sb;

    return 0;
}

static struct file_system_type ramfs_type = { .name = "ramfs", .mount = ramfs_mount, .nodev = true };
static struct file_system_type tmpfs_type = { .name = "tmpfs", .mount = ramfs_mount, .nodev = true, .userns_mount = true };
static struct super_block* devtmpfs_sb = NULL;

static int devtmpfs_mount(struct file_system_type* type, u32 flags, cstr source, void* data,
                       struct super_block** out) {
    (void)flags;
    (void)type;
    (void)source;
    (void)data;

    *out = devtmpfs_sb;
    return 0;
}

static struct file_system_type devtmpfs_type = { .name = "devtmpfs", .mount = devtmpfs_mount, .nodev = true };

struct file* anon_shared_file(u64 size) {
    if (size > RAMFS_MAX_SIZE) return NULL;

    struct inode* inode = ramfs_inode(devtmpfs_sb, S_IFREG | 0600, 0);
    if (!inode) return NULL;

    inode->nlink = 0;
    inode->size = size;

    struct file* file = alloc_file_pseudo(inode, &ramfs_file_fops, O_RDWR, "/dev/zero (deleted)");

    iput(inode);

    return file;
}

struct file* memfd_file(cstr name, mode_t mode, u32 seals) {
    struct inode* inode = ramfs_inode(devtmpfs_sb, S_IFREG | mode, 0);
    char full[VFS_NAME_MAX];

    if (!inode) return NULL;

    inode->nlink = 0;
    inode->uid = current->cred.fsuid;
    inode->gid = current->cred.fsgid;
    ((ramfs_data_t*)inode->private_data)->seals = seals;
    snprintf(full, sizeof(full), "/memfd:%.200s (deleted)", name);

    struct file* file = alloc_file_pseudo(inode, &ramfs_file_fops, O_RDWR, full);

    iput(inode);

    return file;
}

static ramfs_data_t* sealable(struct file* file) {
    return file->f_op == &ramfs_file_fops ? file->inode->private_data : NULL;
}

int memfd_get_seals(struct file* file) {
    ramfs_data_t* data = sealable(file);

    return data ? (int)__atomic_load_n(&data->seals, __ATOMIC_SEQ_CST) : -EINVAL;
}

int memfd_add_seals(struct file* file, u32 seals) {
    ramfs_data_t* data = sealable(file);
    struct inode* inode = file->inode;
    int result = 0;

    if (!(file->mode & FMODE_WRITE)) return -EPERM;
    if (!data || (seals & ~0x3FU)) return -EINVAL;

    mutex_lock(&inode->lock);

    u32 old = data->seals;

    if (old & F_SEAL_SEAL) {
        result = -EPERM;
    } else {
        // A program that may not be made executable any more may not be changed, either
        if ((seals & F_SEAL_EXEC) && (inode->mode & 0111))
            seals |= F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE;

        // First the seal and then the look at the mappings, as mmap() does it the other way round
        __atomic_store_n(&data->seals, old | seals, __ATOMIC_SEQ_CST);

        if ((seals & ~old & F_SEAL_WRITE) && __atomic_load_n(&inode->writable, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&data->seals, old, __ATOMIC_SEQ_CST);
            result = -EBUSY;
        }
    }

    mutex_unlock(&inode->lock);

    return result;
}

bool memfd_can_map(struct file* file, bool write, bool* later) {
    ramfs_data_t* data = sealable(file);
    u32 seals = data ? __atomic_load_n(&data->seals, __ATOMIC_SEQ_CST) : 0;

    if (!(seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) return true;

    *later = false;

    return !write;
}

struct dentry* ramfs_make_root(struct super_block* sb) {
    struct inode* inode = ramfs_inode(sb, S_IFDIR | 0755, 0);
    struct dentry* root = inode ? d_make_root(inode) : NULL;

    if (!root)
        iput(inode);

    return root;
}

// A file system that the kernel fills, and that stays when it is unmounted
struct super_block* ramfs_alloc_super(struct file_system_type* type, u64 magic) {
    struct super_block* sb;

    if (ramfs_mount(type, 0, NULL, NULL, &sb) < 0) return NULL;

    sb->count = 1;
    sb->magic = magic;

    return sb;
}

// An entry of the root directory, or NULL. The caller holds vfs_lock.
struct inode* ramfs_find_node(struct super_block* sb, cstr name) {
    struct dentry* dentry = d_find(sb->root, name);

    return dentry ? dentry->inode : NULL;
}

struct inode* ramfs_get_node(struct super_block* sb, cstr name) {
    vfs_lock_acquire();

    struct inode* inode = ramfs_find_node(sb, name);

    if (inode)
        ihold(inode);

    vfs_lock_release();

    return inode;
}

int ramfs_add_node(struct super_block* sb, cstr name, mode_t mode, dev_t dev, uid_t uid, gid_t gid) {
    char component[VFS_NAME_MAX + 1];
    int result = 0;

    vfs_lock_acquire();

    struct dentry* dir = sb->root;

    while (*name && !result) {
        usize length = 0;

        while (name[length] && name[length] != '/')
            length++;

        if (!length || length > VFS_NAME_MAX) {
            result = -EINVAL;
            break;
        }

        memcpy(component, name, length);
        component[length] = '\0';

        bool last = !name[length];
        struct dentry* child = d_find(dir, component);

        if (child && last) {
            result = -EEXIST;
        } else if (child) {
            if (!S_ISDIR(child->inode->mode))
                result = -ENOTDIR;
        } else {
            struct inode* inode = NULL;

            result = ramfs_mknod(dir->inode, component, last ? mode : S_IFDIR | 0755,
                                 last ? dev : 0, &inode);

            if (!result) {
                inode->uid = last ? uid : 0;
                inode->gid = last ? gid : 0;
                child = d_alloc(dir, component, inode);

                if (!child) {
                    iput(inode);
                    result = -ENOMEM;
                }
            }
        }

        dir = child;
        name += length + (last ? 0 : 1);
    }

    vfs_lock_release();

    return result;
}

int devtmpfs_create(cstr name, mode_t mode, dev_t dev) {
    return devtmpfs_sb ? ramfs_add_node(devtmpfs_sb, name, mode, dev, 0, 0) : -ENODEV;
}

int ramfs_remove_node(struct super_block* sb, cstr name) {
    char component[VFS_NAME_MAX + 1];

    vfs_lock_acquire();

    struct dentry* entry = sb->root;

    while (*name && entry) {
        usize length = 0;

        while (name[length] && name[length] != '/')
            length++;

        if (length > VFS_NAME_MAX) {
            entry = NULL;
            break;
        }

        memcpy(component, name, length);
        component[length] = '\0';
        entry = d_find(entry, component);
        name += length;

        if (*name == '/')
            name++;
    }

    int result = -ENOENT;

    if (entry && entry != sb->root && !S_ISDIR(entry->inode->mode)) {
        entry->inode->nlink--;
        d_drop(entry);
        result = 0;
    }

    vfs_lock_release();

    return result;
}

int devtmpfs_delete(cstr name) {
    return devtmpfs_sb ? ramfs_remove_node(devtmpfs_sb, name) : -ENODEV;
}

int ramfs_init(void) {
    int result = register_filesystem(&ramfs_type);
    if (result < 0) return result;

    result = register_filesystem(&tmpfs_type);
    if (result < 0) return result;

    devtmpfs_sb = ramfs_alloc_super(&devtmpfs_type, TMPFS_MAGIC);
    if (!devtmpfs_sb) return -ENOMEM;

    return register_filesystem(&devtmpfs_type);
}
