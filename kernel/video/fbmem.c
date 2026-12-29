#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/vmm.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/uaccess.h>
#include <nucleus/video/fb.h>

static mutex_t fb_lock = MUTEX_INIT;    // the table and the clients; taken before info->lock
static struct fb_info* framebuffers[FB_MAX];
static LIST_HEAD(clients);
static LIST_HEAD(apertures);

// Files in /sys. Without fb_lock, as that is held while they are removed.

#define FB_ATTR(name, format, ...)                                                              \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct fb_info* info = dev_get_drvdata(dev);                                            \
        (void)attr;                                                                             \
        mutex_lock(&info->lock);                                                                \
        ssize_t length = sysfs_emit(buf, format "\n", __VA_ARGS__);                             \
        mutex_unlock(&info->lock);                                                              \
        return length;                                                                          \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

FB_ATTR(name, "%s", info->fix.id);
FB_ATTR(bits_per_pixel, "%u", info->var.bits_per_pixel);
FB_ATTR(virtual_size, "%u,%u", info->var.xres_virtual, info->var.yres_virtual);
FB_ATTR(stride, "%u", info->fix.line_length);
FB_ATTR(pan, "%u,%u", info->var.xoffset, info->var.yoffset);
FB_ATTR(rotate, "%u", info->var.rotate);
FB_ATTR(mode, "U:%ux%up-0", info->var.xres, info->var.yres);

static ssize_t blank_store(struct device* dev, const struct device_attribute* attr, const char* buf, usize count) {
    (void)attr;

    if (buf[0] < '0' || buf[0] > '4' || (buf[1] && buf[1] != '\n')) return -EINVAL;

    int result = fb_blank(dev_get_drvdata(dev), buf[0] - '0');

    return result < 0 ? result : (ssize_t)count;
}

DEVICE_ATTR_WO(blank);

static const struct attribute* const fb_attrs[] = {
    &dev_attr_name.attr, &dev_attr_bits_per_pixel.attr, &dev_attr_virtual_size.attr, &dev_attr_stride.attr,
    &dev_attr_pan.attr, &dev_attr_rotate.attr, &dev_attr_mode.attr, &dev_attr_blank.attr, NULL
};
ATTRIBUTE_GROUPS(fb);

static struct device_class fb_class = { .name = "graphics", .mode = 0660, .dev_groups = fb_groups };

int fb_set_rgb_layout(struct fb_var_screeninfo* var) {
    memset(&var->transp, 0, sizeof(var->transp));

    switch (var->bits_per_pixel) {
    case 32:
        var->transp = (struct fb_bitfield) { 24, 8, 0 };
        // fall through
    case 24:
        var->red = (struct fb_bitfield) { 16, 8, 0 };
        var->green = (struct fb_bitfield) { 8, 8, 0 };
        var->blue = (struct fb_bitfield) { 0, 8, 0 };
        return 0;
    case 16:
        var->red = (struct fb_bitfield) { 11, 5, 0 };
        var->green = (struct fb_bitfield) { 5, 6, 0 };
        var->blue = (struct fb_bitfield) { 0, 5, 0 };
        return 0;
    default:
        return -EINVAL;
    }
}

struct fb_info* fb_get(int node) {
    if (node < 0 || node >= FB_MAX) return NULL;

    mutex_lock(&fb_lock);

    struct fb_info* info = framebuffers[node];

    if (info)
        __atomic_add_fetch(&info->count, 1, __ATOMIC_RELAXED);

    mutex_unlock(&fb_lock);

    return info;
}

void fb_put(struct fb_info* info) {
    if (!info || __atomic_sub_fetch(&info->count, 1, __ATOMIC_ACQ_REL)) return;

    if (info->ops && info->ops->destroy)
        info->ops->destroy(info);
}

int register_framebuffer(struct fb_info* info) {
    if (!info || !info->screen || !info->var.xres || !info->var.yres || !info->fix.line_length) return -EINVAL;

    int bits = info->var.bits_per_pixel;

    if (bits != 16 && bits != 24 && bits != 32) return -EINVAL;

    mutex_lock(&fb_lock);

    int node = 0;

    while (node < FB_MAX && framebuffers[node])
        node++;

    if (node == FB_MAX) {
        mutex_unlock(&fb_lock);
        return -ENXIO;
    }

    info->node = node;
    info->count = 1;
    info->registered = true;
    mutex_init(&info->lock);
    framebuffers[node] = info;
    info->device = device_create(&fb_class, info->parent, MKDEV(FB_MAJOR, node), info, "fb%d", node);

    pr_info("fb%d: %s, %ux%u, %d bits\n", node, info->fix.id, info->var.xres, info->var.yres, bits);

    struct fb_client* client;

    list_for_each_entry(client, &clients, node)
        client->added(info);

    mutex_unlock(&fb_lock);

    return 0;
}

static void unregister_locked(struct fb_info* info) {
    struct fb_client* client;

    list_for_each_entry(client, &clients, node)
        client->removed(info);

    framebuffers[info->node] = NULL;
    info->registered = false;
    device_unregister(info->device);
    info->device = NULL;
}

void unregister_framebuffer(struct fb_info* info) {
    mutex_lock(&fb_lock);

    bool registered = info->registered;

    if (registered)
        unregister_locked(info);

    mutex_unlock(&fb_lock);

    if (registered)
        fb_put(info);
}

void fb_aperture_add(struct fb_aperture* aperture) {
    mutex_lock(&fb_lock);
    list_add_tail(&aperture->node, &apertures);
    mutex_unlock(&fb_lock);
}

static struct fb_aperture* take_aperture(u64 start, u64 size) {
    struct fb_aperture* aperture;

    mutex_lock(&fb_lock);

    list_for_each_entry(aperture, &apertures, node) {
        if (aperture->start >= start + size || start >= aperture->start + aperture->size) continue;

        list_del(&aperture->node);
        mutex_unlock(&fb_lock);
        return aperture;
    }

    mutex_unlock(&fb_lock);

    return NULL;
}

bool fb_remove_conflicting(u64 start, u64 size) {
    struct fb_aperture* aperture;
    bool found = false;

    // Without the lock, because they remove their framebuffers, too
    while ((aperture = take_aperture(start, size))) {
        found = true;
        aperture->remove(aperture);
    }

    for (int i = 0; i < FB_MAX; i++) {
        mutex_lock(&fb_lock);

        struct fb_info* info = framebuffers[i];
        bool conflict = info && info->firmware && info->fix.smem_start < start + size &&
                        start < info->fix.smem_start + info->fix.smem_len;

        if (conflict) {
            pr_info("fb%d: %s makes room for a driver\n", i, info->fix.id);
            unregister_locked(info);
        }

        mutex_unlock(&fb_lock);

        if (conflict) {
            fb_put(info);
            found = true;
        }
    }

    return found;
}

void fb_register_client(struct fb_client* client) {
    mutex_lock(&fb_lock);
    list_add_tail(&client->node, &clients);

    for (int i = 0; i < FB_MAX; i++) {
        if (framebuffers[i])
            client->added(framebuffers[i]);
    }

    mutex_unlock(&fb_lock);
}

static int pan(struct fb_info* info, const struct fb_var_screeninfo* var) {
    if (var->xoffset + (u64)info->var.xres > info->var.xres_virtual ||
        var->yoffset + (u64)info->var.yres > info->var.yres_virtual) return -EINVAL;

    if (var->xoffset == info->var.xoffset && var->yoffset == info->var.yoffset) return 0;
    if (!info->ops || !info->ops->pan_display) return -EINVAL;

    int result = info->ops->pan_display(info, var->xoffset, var->yoffset);

    if (!result) {
        info->var.xoffset = var->xoffset;
        info->var.yoffset = var->yoffset;
    }

    return result;
}

int fb_set_var(struct fb_info* info, struct fb_var_screeninfo* var) {
    int result = 0;

    mutex_lock(&fb_lock);
    mutex_lock(&info->lock);

    // Drivers with a fixed mode answer every request with it, as in Linux
    if (!info->registered)
        result = -ENODEV;
    else if (!info->ops || !info->ops->check_var || !info->ops->set_par)
        *var = info->var;
    else
        result = info->ops->check_var(info, var);

    bool change = !result && info->ops && info->ops->set_par && (var->activate & FB_ACTIVATE_MASK) == FB_ACTIVATE_NOW;

    if (change) {
        struct fb_var_screeninfo old = info->var;

        info->var = *var;
        result = info->ops->set_par(info);

        if (result < 0) {
            info->var = old;
            info->ops->set_par(info);
        }

        *var = info->var;
    }

    mutex_unlock(&info->lock);

    if (change && !result) {
        struct fb_client* client;

        list_for_each_entry(client, &clients, node)
            client->mode_changed(info);
    }

    mutex_unlock(&fb_lock);

    return result;
}

int fb_blank(struct fb_info* info, int mode) {
    if (!info->ops || !info->ops->blank) return -EINVAL;

    if (mode > FB_BLANK_POWERDOWN)
        mode = FB_BLANK_POWERDOWN;

    mutex_lock(&info->lock);
    int result = info->ops->blank(info, mode);
    mutex_unlock(&info->lock);

    return result;
}

// /dev/fbN

static int fb_open(struct inode* inode, struct file* file) {
    struct fb_info* info = fb_get(MINOR(inode->rdev));
    if (!info) return -ENODEV;

    file->private_data = info;

    return 0;
}

static void fb_release(struct inode* inode, struct file* file) {
    (void)inode;

    fb_put(file->private_data);
}

static ssize_t fb_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct fb_info* info = file->private_data;
    u64 size = info->fix.smem_len;

    if (!info->registered) return -ENODEV;
    if (*pos < 0) return -EINVAL;
    if ((u64)*pos >= size) return 0;

    if (count > size - *pos)
        count = size - *pos;

    memcpy(buf, info->screen + *pos, count);
    *pos += count;

    return count;
}

static ssize_t fb_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct fb_info* info = file->private_data;
    u64 size = info->fix.smem_len;

    if (!info->registered) return -ENODEV;
    if (*pos < 0) return -EINVAL;
    if ((u64)*pos > size) return -EFBIG;
    if (count && (u64)*pos == size) return -ENOSPC;

    if (count > size - *pos)
        count = size - *pos;

    memcpy(info->screen + *pos, buf, count);

    if (count && info->ops && info->ops->damage) {
        u32 first = *pos / info->fix.line_length, last = (*pos + count - 1) / info->fix.line_length;

        info->ops->damage(info, 0, first, info->var.xres, last - first + 1);
    }

    *pos += count;

    return count;
}

static off_t fb_llseek(struct file* file, off_t offset, int whence) {
    struct fb_info* info = file->private_data;
    off_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? file->pos : (off_t)info->fix.smem_len;

    if (whence < SEEK_SET || whence > SEEK_END || base + offset < 0) return -EINVAL;

    return file->pos = base + offset;
}

// Entries that the palette does not have are ignored, as in Linux
static int copy_cmap(struct fb_info* info, void* arg, bool put) {
    struct fb_cmap_user cmap;
    int result = 0;

    if (copy_from_user(&cmap, arg, sizeof(cmap))) return -EFAULT;
    if (cmap.len > 0x7FFFFFFF / sizeof(u16)) return -E2BIG;
    if (cmap.start > 0x7FFFFFFF || (!put && cmap.start >= FB_CMAP_SIZE)) return -EINVAL;
    if (cmap.start >= FB_CMAP_SIZE) return 0;

    u16* colors[4] = { cmap.red, cmap.green, cmap.blue, cmap.transp };
    u32 count = cmap.len < FB_CMAP_SIZE - cmap.start ? cmap.len : FB_CMAP_SIZE - cmap.start;
    usize size = count * sizeof(u16);

    mutex_lock(&info->lock);

    for (int i = 0; i < 4 && !result; i++) {
        u16* own = &info->cmap[i][cmap.start];

        if (i == 3 && !colors[i]) break;
        if (put ? copy_from_user(own, colors[i], size) : copy_to_user(colors[i], own, size))
            result = -EFAULT;
    }

    mutex_unlock(&info->lock);

    return result;
}

static int fb_ioctl(struct file* file, u64 cmd, void* arg) {
    struct fb_info* info = file->private_data;
    struct fb_var_screeninfo var;
    int result;

    if (!info->registered) return -ENODEV;

    switch (cmd) {
    case FBIOGET_VSCREENINFO:
        mutex_lock(&info->lock);
        var = info->var;
        mutex_unlock(&info->lock);

        return copy_to_user(arg, &var, sizeof(var)) ? -EFAULT : 0;
    case FBIOPUT_VSCREENINFO:
        if (copy_from_user(&var, arg, sizeof(var))) return -EFAULT;

        result = fb_set_var(info, &var);
        if (result < 0) return result;

        return copy_to_user(arg, &var, sizeof(var)) ? -EFAULT : 0;
    case FBIOGET_FSCREENINFO: {
        struct fb_fix_screeninfo fix;

        mutex_lock(&info->lock);
        fix = info->fix;
        mutex_unlock(&info->lock);

        return copy_to_user(arg, &fix, sizeof(fix)) ? -EFAULT : 0;
    }
    case FBIOPAN_DISPLAY:
        if (copy_from_user(&var, arg, sizeof(var))) return -EFAULT;

        mutex_lock(&info->lock);
        result = pan(info, &var);
        var = info->var;
        mutex_unlock(&info->lock);

        if (result < 0) return result;

        return copy_to_user(arg, &var, sizeof(var)) ? -EFAULT : 0;
    case FBIOBLANK:
        return (u64)arg > 0x7FFFFFFF ? -EINVAL : fb_blank(info, (int)(u64)arg);
    case FBIOGETCMAP:
    case FBIOPUTCMAP:
        return copy_cmap(info, arg, cmd == FBIOPUTCMAP);
    default:
        return -ENOTTY;
    }
}

static int fb_mmap(struct file* file, off_t offset, u64* phys) {
    struct fb_info* info = file->private_data;

    if (!info->registered) return -ENODEV;
    if (offset < 0 || (u64)offset >= info->fix.smem_len) return -EINVAL;

    if (info->fix.smem_start)
        *phys = (info->fix.smem_start + offset) | PAGE_WRITECOMBINE;
    else
        *phys = (u64)vmm_get_physical(NULL, info->screen + offset);

    return 0;
}

static int fb_mmap_file(struct file* file, off_t* offset, u64 length, u64 flags, struct file** out) {
    struct fb_info* info = file->private_data;

    (void)flags;

    if (!info->ops || !info->ops->mmap_file) return 0;
    if (!info->registered) return -ENODEV;
    if (*offset < 0 || *offset + length > ((info->fix.smem_len + PAGE_SIZE - 1) & PAGE_MASK)) return -EINVAL;

    return info->ops->mmap_file(info, out);
}

static const struct file_operations fb_fops = {
    .open = fb_open,
    .release = fb_release,
    .read = fb_read,
    .write = fb_write,
    .llseek = fb_llseek,
    .ioctl = fb_ioctl,
    .mmap = fb_mmap,
    .mmap_file = fb_mmap_file,
};

void fb_seq_show(struct seq_file* m) {
    mutex_lock(&fb_lock);

    for (int i = 0; i < FB_MAX; i++) {
        if (framebuffers[i])
            seq_printf(m, "%d %s\n", i, framebuffers[i]->fix.id);
    }

    mutex_unlock(&fb_lock);
}

static int fbmem_init(void) {
    int result = register_chrdev(FB_MAJOR, "fb", &fb_fops, NULL);

    return result < 0 ? result : 0;
}

subsys_initcall(fbmem_init);
