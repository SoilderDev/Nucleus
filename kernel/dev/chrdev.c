#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include <nucleus/dev/device.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/proc/cred.h>
#include <nucleus/random.h>
#include <nucleus/uaccess.h>

#define DYNAMIC_MAJOR_FIRST 254
#define DYNAMIC_MAJOR_LAST  234
#define REGION_MINORS 256
#define DYNAMIC_MISC_FIRST 64
#define MISC_MINORS 256

#define RNDGETENTCNT   0x80045200
#define RNDADDTOENTCNT 0x40045201
#define RNDADDENTROPY  0x40085203
#define RNDZAPENTCNT   0x5204
#define RNDCLEARPOOL   0x5206
#define RNDRESEEDCRNG  0x5207

static mutex_t chrdev_lock = MUTEX_INIT;
static LIST_HEAD(cdevs);
struct device_class mem_class = { .name = "mem", .mode = 0666 };
static struct device_class misc_class = { .name = "misc", .mode = 0600 };

static struct cdev* cdev_find(dev_t devt) {
    struct cdev* cdev;

    list_for_each_entry(cdev, &cdevs, node) {
        if (MAJOR(devt) == MAJOR(cdev->devt) &&
            MINOR(devt) >= MINOR(cdev->devt) &&
            MINOR(devt) - MINOR(cdev->devt) < cdev->count)
            return cdev;
    }

    return NULL;
}

static int cdev_add_locked(struct cdev* cdev) {
    for (u32 i = 0; i < cdev->count; i++) {
        if (cdev_find(cdev->devt + i)) return -EBUSY;
    }

    list_add_tail(&cdev->node, &cdevs);

    return 0;
}

int cdev_add(struct cdev* cdev) {
    if (!cdev || !cdev->fops || !cdev->count) return -EINVAL;

    mutex_lock(&chrdev_lock);
    int result = cdev_add_locked(cdev);
    mutex_unlock(&chrdev_lock);

    return result;
}

void cdev_del(struct cdev* cdev) {
    mutex_lock(&chrdev_lock);
    list_del(&cdev->node);
    mutex_unlock(&chrdev_lock);
}

int register_chrdev(u32 major, cstr name, const struct file_operations* fops, void* private_data) {
    if (!fops) return -EINVAL;

    struct cdev* cdev = kzalloc(sizeof(*cdev));
    if (!cdev) return -ENOMEM;

    cdev->name = name;
    cdev->count = REGION_MINORS;
    cdev->fops = fops;
    cdev->private_data = private_data;

    mutex_lock(&chrdev_lock);

    u32 chosen = major;

    if (!chosen) {
        for (u32 m = DYNAMIC_MAJOR_FIRST; m >= DYNAMIC_MAJOR_LAST && !chosen; m--) {
            if (!cdev_find(MKDEV(m, 0)))
                chosen = m;
        }
    }

    int result = -EBUSY;

    if (chosen) {
        cdev->devt = MKDEV(chosen, 0);
        result = cdev_add_locked(cdev);
    }

    mutex_unlock(&chrdev_lock);

    if (result < 0) {
        kfree(cdev);
        return result;
    }

    return chosen;
}

void unregister_chrdev(u32 major) {
    mutex_lock(&chrdev_lock);

    struct cdev* cdev = cdev_find(MKDEV(major, 0));

    if (cdev && cdev->count == REGION_MINORS)
        list_del(&cdev->node);
    else
        cdev = NULL;

    mutex_unlock(&chrdev_lock);

    kfree(cdev);
}

static int chrdev_open(struct inode* inode, struct file* file) {
    mutex_lock(&chrdev_lock);
    struct cdev* cdev = cdev_find(inode->rdev);
    mutex_unlock(&chrdev_lock);

    if (!cdev) return -ENXIO;

    file->f_op = cdev->fops;
    file->private_data = cdev->private_data;

    return file->f_op->open ? file->f_op->open(inode, file) : 0;
}

const struct file_operations def_chr_fops = {
    .open = chrdev_open,
};

int misc_register(struct miscdevice* misc) {
    if (!misc || !misc->name || !misc->fops) return -EINVAL;

    misc->cdev.count = 1;
    misc->cdev.fops = misc->fops;
    misc->cdev.private_data = misc->private_data;

    mutex_lock(&chrdev_lock);

    u32 minor = misc->minor;

    if (!minor) {
        for (u32 m = DYNAMIC_MISC_FIRST; m < MISC_MINORS && !minor; m++) {
            if (!cdev_find(MKDEV(MISC_MAJOR, m)))
                minor = m;
        }
    }

    int result = -EBUSY;

    if (minor) {
        misc->cdev.name = "misc";
        misc->cdev.devt = MKDEV(MISC_MAJOR, minor);
        result = cdev_add_locked(&misc->cdev);
    }

    mutex_unlock(&chrdev_lock);

    if (result < 0) return result;

    misc->minor = minor;
    misc_class.mode = 0600;
    misc->device = device_create(&misc_class, NULL, misc->cdev.devt, misc->private_data, "%s", misc->name);

    if (!misc->device) {
        cdev_del(&misc->cdev);
        return -ENOMEM;
    }

    if (misc->mode) {
        char path[DEVICE_NAME_MAX + 8];

        snprintf(path, sizeof(path), "/dev/%s", misc->name);
        vfs_chmod(path, misc->mode);
    }

    return 0;
}

void misc_deregister(struct miscdevice* misc) {
    if (!misc) return;

    device_unregister(misc->device);
    misc->device = NULL;
    cdev_del(&misc->cdev);
}

static ssize_t null_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)file;
    (void)buf;
    (void)count;
    (void)pos;

    return 0;
}

static ssize_t null_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)file;
    (void)buf;
    (void)pos;

    return count;
}

static ssize_t zero_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)file;
    (void)pos;

    memset(buf, 0, count);

    return count;
}

static ssize_t full_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)file;
    (void)buf;
    (void)count;
    (void)pos;

    return -ENOSPC;
}

static ssize_t random_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)file;
    (void)pos;

    get_random_bytes(buf, count);

    return count;
}

static ssize_t random_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)file;
    (void)pos;

    add_entropy(buf, count);

    return count;
}

static const struct file_operations null_fops = { .read = null_read, .write = null_write };
static const struct file_operations zero_fops = { .read = zero_read, .write = null_write };

bool is_dev_zero(struct file* file) {
    return file->f_op == &zero_fops;
}

static const struct file_operations full_fops = { .read = zero_read, .write = full_write };

// There is always enough randomness, so counting it means nothing
static int random_ioctl(struct file* file, u64 cmd, void* arg) {
    int bits = 256, size;
    u8 data[64];

    (void)file;

    switch (cmd) {
    case RNDGETENTCNT:
        return put_user(bits, (int*)arg);
    case RNDADDTOENTCNT:
    case RNDZAPENTCNT:
    case RNDCLEARPOOL:
    case RNDRESEEDCRNG:
        return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
    case RNDADDENTROPY: {
        // How many bits it is worth, the size in bytes, and the data
        const u8* user = (const u8*)arg + 2 * sizeof(int);

        if (!capable(CAP_SYS_ADMIN)) return -EPERM;
        if (get_user(bits, (int*)arg) || get_user(size, (int*)arg + 1)) return -EFAULT;
        if (bits < 0 || size < 0) return -EINVAL;

        while (size > 0) {
            int count = size < (int)sizeof(data) ? size : (int)sizeof(data);

            if (copy_from_user(data, user, count)) return -EFAULT;

            add_entropy(data, count);
            user += count;
            size -= count;
        }

        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations random_fops = {
    .read = random_read, .write = random_write, .ioctl = random_ioctl,
};

static struct cdev mem_cdevs[5];

int chrdev_init(void) {
    static const struct {
        cstr name;
        dev_t devt;
        const struct file_operations* fops;
        struct device_class* cls;
    } mem_devices[5] = {
        { "null", MKDEV(MEM_MAJOR, 3), &null_fops, &mem_class },
        { "zero", MKDEV(MEM_MAJOR, 5), &zero_fops, &mem_class },
        { "full", MKDEV(MEM_MAJOR, 7), &full_fops, &mem_class },
        { "random", MKDEV(MEM_MAJOR, 8), &random_fops, &mem_class },
        { "urandom", MKDEV(MEM_MAJOR, 9), &random_fops, &mem_class },
    };

    for (int i = 0; i < 5; i++) {
        mem_cdevs[i].name = "mem";
        mem_cdevs[i].devt = mem_devices[i].devt;
        mem_cdevs[i].count = 1;
        mem_cdevs[i].fops = mem_devices[i].fops;

        int result = cdev_add(&mem_cdevs[i]);
        if (result < 0) return result;

        if (!device_create(mem_devices[i].cls, NULL, mem_cdevs[i].devt, NULL, "%s", mem_devices[i].name))
            return -ENOMEM;
    }

    return 0;
}

void char_devices_show(struct seq_file* m) {
    struct cdev* cdev;
    struct cdev* earlier;

    seq_puts(m, "Character devices:\n");
    mutex_lock(&chrdev_lock);

    for (u32 major = 0; major <= DYNAMIC_MAJOR_FIRST; major++) {
        list_for_each_entry(cdev, &cdevs, node) {
            if (MAJOR(cdev->devt) != major) continue;

            // One line for each name
            list_for_each_entry(earlier, &cdevs, node) {
                if (earlier == cdev || (MAJOR(earlier->devt) == major && !strcmp(earlier->name, cdev->name))) break;
            }

            if (earlier == cdev)
                seq_printf(m, "%3u %s\n", major, cdev->name);
        }
    }

    mutex_unlock(&chrdev_lock);
}

void misc_show(struct seq_file* m) {
    struct cdev* cdev;

    mutex_lock(&chrdev_lock);

    list_for_each_entry(cdev, &cdevs, node) {
        if (MAJOR(cdev->devt) == MISC_MAJOR)
            seq_printf(m, "%3u %s\n", MINOR(cdev->devt), container_of(cdev, struct miscdevice, cdev)->name);
    }

    mutex_unlock(&chrdev_lock);
}
