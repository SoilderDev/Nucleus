#include <nucleus/uaccess.h>
#include "ext2.h"

// For lsattr and chattr
#define FS_IOC_GETFLAGS   0x80086601
#define FS_IOC_SETFLAGS   0x40086602
#define FS_IOC_GETVERSION 0x80087601
#define FS_IOC_SETVERSION 0x40087602

static int set_flags(struct inode* inode, u32 flags) {
    struct ext2_inode* ei = EXT2_I(inode);
    int error = 0;

    if (!S_ISDIR(inode->mode))
        flags &= ~EXT2_FL_REG_ONLY;

    mutex_lock(&inode->lock);

    if (((flags ^ ei->flags) & (EXT2_APPEND_FL | EXT2_IMMUTABLE_FL)) && !capable()) {
        error = -EPERM;
    } else {
        ei->flags = (ei->flags & ~EXT2_FL_MODIFIABLE) | (flags & EXT2_FL_MODIFIABLE);
        ext2_set_inode_flags(inode);
        inode->ctime = ktime_get_real_ns();
        mark_inode_dirty(inode);
    }

    mutex_unlock(&inode->lock);

    return error;
}

int ext2_ioctl(struct file* file, u64 cmd, void* arg) {
    struct inode* inode = file->inode;
    u32 value;

    switch (cmd) {
    case FS_IOC_GETFLAGS:
        return put_user(EXT2_I(inode)->flags & EXT2_FL_VISIBLE, (u32*)arg) ? -EFAULT : 0;
    case FS_IOC_GETVERSION:
        return put_user(inode->generation, (u32*)arg) ? -EFAULT : 0;
    case FS_IOC_SETFLAGS:
    case FS_IOC_SETVERSION:
        if (current->cred.euid && current->cred.euid != inode->uid) return -EPERM;
        if ((inode->sb->flags & SB_RDONLY) || (file->path.mnt->flags & MS_RDONLY)) return -EROFS;
        if (get_user(value, (u32*)arg)) return -EFAULT;
        if (cmd == FS_IOC_SETFLAGS) return set_flags(inode, value);

        inode->generation = value;
        mark_inode_dirty(inode);

        return 0;
    default:
        return -ENOTTY;
    }
}

const struct file_operations ext2_file_fops = {
    .read = generic_file_read,
    .write = generic_file_write,
    .get_page = generic_file_get_page,
    .fsync = generic_file_fsync,
    .ioctl = ext2_ioctl,
};
