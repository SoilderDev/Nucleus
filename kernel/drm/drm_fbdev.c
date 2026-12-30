#include "internal.h"
#include <nucleus/boot/limine_req.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/mm.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/proc/sched.h>
#include <nucleus/video/fb.h>

// The console and /dev/fbN on a card: a framebuffer that is shown while no program is the
// master. What is drawn into it is brought to the screen a moment later, by a thread.
//
// Programs that have mapped it do not say when they draw. So their pages are not there at
// first, and the access to them is noticed. Now and then they are taken away again.

#define MAP_TICKS ns_to_ticks(30000000ULL)      // from the first access until it is shown
#define NOTHING ((struct drm_rect) { INT32_MAX, INT32_MAX, 0, 0 })

struct drm_fbdev {
    u32 count;                      // the card, the fb_info, and the file that is mapped
    struct drm_device* dev;
    mutex_t lock;                   // setting up
    bool removed;
    struct drm_file* file;
    struct drm_framebuffer* fb;
    u32 width, height;              // the part that is used: monitors can have different sizes
    struct fb_info info;
    bool registered;

    struct workqueue_struct* wq;
    struct work_struct work;

    spinlock_t damage_lock;
    struct drm_rect damage;

    struct file* map_file;
    u8* touched;                    // a bit for each page
    bool any_touched;
    struct timer_list map_timer;
};

static void fbdev_put(struct drm_fbdev* fbdev) {
    if (__atomic_sub_fetch(&fbdev->count, 1, __ATOMIC_ACQ_REL)) return;

    struct drm_device* dev = fbdev->dev;

    del_timer_sync(&fbdev->map_timer);
    destroy_workqueue(fbdev->wq);
    drm_framebuffer_put(fbdev->fb);

    if (fbdev->file)
        drm_file_free(fbdev->file);

    kfree(fbdev->touched);
    kfree(fbdev);
    drm_dev_put(dev);
}

static void fbdev_get(struct drm_fbdev* fbdev) {
    __atomic_add_fetch(&fbdev->count, 1, __ATOMIC_RELAXED);
}

// Which picture is on the screen ---------------------------------------------------------------

// "video=1024x768" on the command line, also with the name of a connector before it
static bool size_from_command_line(const struct drm_connector* connector, u32* width, u32* height) {
    char text[64];

    for (int i = 0; cmdline_get_nth("video", i, text, sizeof(text)) >= 0; i++) {
        const char* c = strchr(text, ':');
        u32 size[2] = { 0, 0 };

        if (c && (strncmp(text, connector->name, c - text) || connector->name[c - text])) continue;

        c = c ? c + 1 : text;

        for (int j = 0; j < 2; j++) {
            while (*c >= '0' && *c <= '9' && size[j] < 100000)
                size[j] = size[j] * 10 + (*c++ - '0');

            if (!j && *c++ != 'x') break;
        }

        if (size[0] >= 64 && size[1] >= 64) {
            *width = size[0];
            *height = size[1];
            return true;
        }
    }

    return false;
}

// What a connector would show if it was the only one
static bool wanted_size(const struct drm_connector* connector, u32* width, u32* height) {
    const struct drm_mode_config* config = connector->dev->mode_config;

    if (size_from_command_line(connector, width, height) && *width <= config->max_width &&
        *height <= config->max_height)
        return true;

    if (list_empty(&connector->modes)) return false;

    const struct drm_mode_modeinfo* mode = &list_entry(connector->modes.next, struct drm_display_mode, node)->info;

    *width = mode->hdisplay;
    *height = mode->vdisplay;

    return true;
}

static struct drm_display_mode* copy_mode(const struct drm_display_mode* mode) {
    struct drm_display_mode* copy = kmalloc(sizeof(*copy));

    if (copy)
        *copy = *mode;

    return copy;
}

// A mode of this size, also one that the monitor does not list. The caller frees it.
static struct drm_display_mode* mode_of_size(struct drm_connector* connector, u32 width, u32 height) {
    struct drm_display_mode* mode;

    list_for_each_entry(mode, &connector->modes, node) {
        if (mode->info.hdisplay == width && mode->info.vdisplay == height) return copy_mode(mode);
    }

    mode = drm_cvt_mode(width, height, 60);

    if (!mode || !connector->funcs->mode_valid || connector->funcs->mode_valid(connector, &mode->info)) return mode;

    kfree(mode);

    return NULL;
}

// The best mode that our buffer is large enough for. NULL if there is none; the caller frees it.
static struct drm_display_mode* find_mode(struct drm_fbdev* fbdev, struct drm_connector* connector) {
    u32 max_width = fbdev->fb->width, max_height = fbdev->fb->height, width, height;
    struct drm_display_mode *mode, *best = NULL;

    // The one that it wants, if all of the console can be seen
    if (wanted_size(connector, &width, &height) && width <= max_width && height <= max_height &&
        width >= fbdev->width && height >= fbdev->height && (mode = mode_of_size(connector, width, height)))
        return mode;

    if ((mode = mode_of_size(connector, fbdev->width, fbdev->height))) return mode;

    list_for_each_entry(mode, &connector->modes, node) {
        const struct drm_mode_modeinfo* info = &mode->info;

        if (info->hdisplay <= max_width && info->vdisplay <= max_height &&
            (!best || info->hdisplay * info->vdisplay > best->info.hdisplay * best->info.vdisplay))
            best = mode;
    }

    return best ? copy_mode(best) : NULL;
}

// Every display that is there gets a CRTC and the same picture. Everything else is off.
static int show(struct drm_fbdev* fbdev, bool on) {
    struct drm_device* dev = fbdev->dev;
    struct drm_mode_config* config = dev->mode_config;
    struct drm_atomic_state* state = drm_atomic_state_alloc(dev);
    u32 used = 0;
    int error = 0;

    if (!state) return -ENOMEM;

    mutex_lock(&config->mutex);

    for (u32 i = 0; !error && i < config->num_plane; i++)
        error = drm_atomic_disable_plane(state, config->planes[i]);

    for (u32 i = 0; !error && i < config->num_connector; i++) {
        struct drm_connector* connector = config->connectors[i];

        if (connector->status != connector_status_connected) continue;

        for (u32 j = 0; j < config->num_crtc; j++) {
            struct drm_crtc* crtc = config->crtcs[j];

            if ((used & 1U << j) || !drm_connector_can_use_crtc(connector, crtc)) continue;

            struct drm_display_mode* mode = find_mode(fbdev, connector);

            // This one stays dark, but the others do not
            if (!mode) break;

            error = drm_atomic_set_config(state, crtc, &mode->info, fbdev->fb, 0, 0, 1U << i);
            kfree(mode);
            used |= 1U << j;

            if (!error && !on)
                state->crtcs[j].new_state->active = false;
            break;
        }
    }

    for (u32 j = 0; !error && j < config->num_crtc; j++) {
        if (!(used & 1U << j))
            error = drm_atomic_disable_crtc(state, config->crtcs[j]);
    }

    if (error)
        mutex_unlock(&config->mutex);
    else
        error = drm_atomic_commit(state, false);

    drm_atomic_state_put(state);

    return error;
}

// Only if nobody else decides. The lock keeps new masters away in the meantime.
static int show_if_free(struct drm_fbdev* fbdev, bool on) {
    struct drm_device* dev = fbdev->dev;
    int error = -EBUSY;

    mutex_lock(&dev->master_mutex);

    if (!dev->master)
        error = show(fbdev, on);

    mutex_unlock(&dev->master_mutex);

    return error;
}

static bool is_shown(struct drm_fbdev* fbdev) {
    struct drm_mode_config* config = fbdev->dev->mode_config;
    bool found = false;

    mutex_lock(&config->mutex);

    for (u32 i = 0; i < config->num_plane; i++)
        found |= config->planes[i]->state->fb == fbdev->fb;

    mutex_unlock(&config->mutex);

    return found;
}

// Damage -------------------------------------------------------------------------------------------

static void add_damage(struct drm_fbdev* fbdev, int x1, int y1, int x2, int y2) {
    struct drm_rect* rect = &fbdev->damage;
    u64 flags = lock_acquire_irqsave(&fbdev->damage_lock);

    if (x1 < rect->x1) rect->x1 = x1;
    if (y1 < rect->y1) rect->y1 = y1;
    if (x2 > rect->x2) rect->x2 = x2;
    if (y2 > rect->y2) rect->y2 = y2;

    lock_release_irqrestore(&fbdev->damage_lock, flags);
}

static void collect_touched(struct drm_fbdev* fbdev) {
    if (!__atomic_exchange_n(&fbdev->any_touched, false, __ATOMIC_ACQ_REL)) return;

    // The next access is noticed again from here on, so first this, and then the bits
    unmap_mapping_range(fbdev->map_file->inode, 0);

    u32 pitch = fbdev->fb->pitches[0], height = fbdev->fb->height;
    usize pages = drm_gem_page_count(fbdev->fb->obj[0]);
    usize first = pages, last = 0;

    for (usize i = 0; i < (pages + 7) / 8; i++) {
        u8 bits = __atomic_exchange_n(&fbdev->touched[i], 0, __ATOMIC_ACQ_REL);

        if (!bits) continue;
        if (first == pages)
            first = i * 8 + __builtin_ctz(bits);

        last = i * 8 + 31 - __builtin_clz(bits);
    }

    if (first == pages) return;

    u32 bottom = ((last + 1) * PAGE_SIZE + pitch - 1) / pitch;

    add_damage(fbdev, 0, first * PAGE_SIZE / pitch, fbdev->fb->width, bottom > height ? height : bottom);
}

static void flush_damage(struct work_struct* work) {
    struct drm_fbdev* fbdev = container_of(work, struct drm_fbdev, work);

    if (__atomic_load_n(&fbdev->removed, __ATOMIC_ACQUIRE)) return;

    collect_touched(fbdev);

    u64 flags = lock_acquire_irqsave(&fbdev->damage_lock);
    struct drm_rect rect = fbdev->damage;

    fbdev->damage = NOTHING;
    lock_release_irqrestore(&fbdev->damage_lock, flags);

    // A new picture is shown as a whole, so nothing is lost while there is a master
    if (!drm_rect_visible(&rect) || drm_master_is_set(fbdev->dev)) return;

    if (!is_shown(fbdev)) {
        show_if_free(fbdev, true);
        return;
    }

    struct drm_mode_rect clip = { rect.x1, rect.y1, rect.x2, rect.y2 };

    drm_atomic_dirty_fb(fbdev->fb, &clip, 1);
}

static void fbdev_damage(struct fb_info* info, int x, int y, int width, int height) {
    struct drm_fbdev* fbdev = info->par;

    // Nobody would run the thread
    if (panic_in_progress) return;

    add_damage(fbdev, x, y, x + width, y + height);
    queue_work(fbdev->wq, &fbdev->work);
}

static void fbdev_panic_flush(struct fb_info* info) {
    struct drm_fbdev* fbdev = info->par;

    if (fbdev->dev->driver->panic_flush)
        fbdev->dev->driver->panic_flush(fbdev->dev, fbdev->fb);
}

// Mapping by programs --------------------------------------------------------------------------------

static int map_get_page(struct file* file, u64 index, u64* phys) {
    struct drm_fbdev* fbdev = file->private_data;
    struct drm_gem_object* obj = fbdev->fb->obj[0];

    if (index >= drm_gem_page_count(obj)) return -EIO;

    __atomic_or_fetch(&fbdev->touched[index / 8], 1 << index % 8, __ATOMIC_ACQ_REL);

    if (!__atomic_exchange_n(&fbdev->any_touched, true, __ATOMIC_ACQ_REL) &&
        !__atomic_load_n(&fbdev->removed, __ATOMIC_ACQUIRE))
        mod_timer(&fbdev->map_timer, timer_ticks() + MAP_TICKS);

    *phys = obj->pages[index];
    pmm_get_page((void*)*phys);

    return 0;
}

static void map_release(struct inode* inode, struct file* file) {
    (void)inode;
    fbdev_put(file->private_data);
}

static const struct file_operations map_fops = { .release = map_release, .get_page = map_get_page };

static void map_timeout(struct timer_list* timer) {
    struct drm_fbdev* fbdev = container_of(timer, struct drm_fbdev, map_timer);

    queue_work(fbdev->wq, &fbdev->work);
}

static int fbdev_mmap_file(struct fb_info* info, struct file** out) {
    struct drm_fbdev* fbdev = info->par;

    struct file* file = __atomic_load_n(&fbdev->map_file, __ATOMIC_ACQUIRE);

    if (!file) return -ENODEV;

    get_file(file);
    *out = file;

    return 0;
}

static int fbdev_blank(struct fb_info* info, int mode) {
    return show_if_free(info->par, mode == FB_BLANK_UNBLANK);
}

static void fbdev_destroy(struct fb_info* info) {
    fbdev_put(info->par);
}

static const struct fb_ops fbdev_ops = {
    .damage = fbdev_damage, .mmap_file = fbdev_mmap_file, .panic_flush = fbdev_panic_flush,
    .blank = fbdev_blank, .destroy = fbdev_destroy,
};

// Setting up ----------------------------------------------------------------------------------------------

// The buffer has room for every monitor, and what programs use of it can be seen on all of them
static const struct drm_connector* choose_size(struct drm_fbdev* fbdev, u32* width, u32* height) {
    struct drm_mode_config* config = fbdev->dev->mode_config;
    const struct drm_connector* first = NULL;
    u32 smallest[2] = { UINT32_MAX, UINT32_MAX };

    for (u32 i = 0; i < config->num_connector; i++) {
        const struct drm_connector* connector = config->connectors[i];
        u32 size[2];

        if (connector->status != connector_status_connected || !wanted_size(connector, &size[0], &size[1])) continue;

        if (!first)
            first = connector;

        *width = size[0] > *width ? size[0] : *width;
        *height = size[1] > *height ? size[1] : *height;
        smallest[0] = size[0] < smallest[0] ? size[0] : smallest[0];
        smallest[1] = size[1] < smallest[1] ? size[1] : smallest[1];
    }

    if (first && !fbdev->fb) {
        fbdev->width = smallest[0];
        fbdev->height = smallest[1];
    }

    return first;
}

static int create_buffer(struct drm_fbdev* fbdev, u32 width, u32 height) {
    struct drm_device* dev = fbdev->dev;
    struct drm_mode_create_dumb dumb = { .width = width, .height = height, .bpp = 32 };
    int error = dev->driver->dumb_create(fbdev->file, dev, &dumb);

    if (error) return error;

    struct drm_mode_fb_cmd2 cmd = {
        .width = width, .height = height, .pixel_format = DRM_FORMAT_XRGB8888,
        .handles = { dumb.handle }, .pitches = { dumb.pitch },
    };

    error = drm_framebuffer_create(dev, fbdev->file, &cmd, &fbdev->fb);
    drm_gem_handle_delete(fbdev->file, dumb.handle);

    if (error) return error;

    usize pages = drm_gem_page_count(fbdev->fb->obj[0]);

    fbdev->touched = kzalloc((pages + 7) / 8);

    if (fbdev->touched && drm_gem_vmap(fbdev->fb->obj[0])) return 0;

    kfree(fbdev->touched);
    fbdev->touched = NULL;
    drm_framebuffer_put(fbdev->fb);
    fbdev->fb = NULL;

    return -ENOMEM;
}

static int register_info(struct drm_fbdev* fbdev, const struct drm_connector* connector) {
    struct fb_info* info = &fbdev->info;
    const struct drm_framebuffer* fb = fbdev->fb;

    snprintf(info->fix.id, sizeof(info->fix.id), "%sdrmfb", fbdev->dev->driver->name);
    info->ops = &fbdev_ops;
    info->par = fbdev;
    info->parent = fbdev->dev->parent;
    info->screen = fb->obj[0]->vaddr;
    info->fix.smem_len = fb->pitches[0] * fb->height;
    info->fix.type = FB_TYPE_PACKED_PIXELS;
    info->fix.visual = FB_VISUAL_TRUECOLOR;
    info->fix.line_length = fb->pitches[0];
    info->fix.accel = FB_ACCEL_NONE;
    info->var.xres = info->var.xres_virtual = fbdev->width;
    info->var.yres = info->var.yres_virtual = fbdev->height;
    info->var.bits_per_pixel = 32;
    info->var.width = connector->width_mm;
    info->var.height = connector->height_mm;
    fb_set_rgb_layout(&info->var);
    info->var.transp = (struct fb_bitfield) { 0, 0, 0 };    // the format has none

    int error = register_framebuffer(info);

    if (error) return error;

    char name[16];

    fbdev_get(fbdev);
    fbdev->registered = true;
    snprintf(name, sizeof(name), "/dev/fb%d", info->node);

    struct file* file = anon_inode_getfile(name, &map_fops, fbdev, O_RDWR);

    if (file) {
        fbdev_get(fbdev);
        __atomic_store_n(&fbdev->map_file, file, __ATOMIC_RELEASE);
    }

    return 0;
}

void drm_fbdev_hotplug(struct drm_device* dev) {
    struct drm_fbdev* fbdev = dev->fbdev;
    struct drm_mode_config* config = dev->mode_config;
    u32 width = 0, height = 0;
    int error = 0;

    if (!fbdev) return;

    mutex_lock(&fbdev->lock);

    if (fbdev->removed) goto out;

    mutex_lock(&config->mutex);
    const struct drm_connector* connector = choose_size(fbdev, &width, &height);
    mutex_unlock(&config->mutex);

    // The size stays the same from then on, because programs cannot be told about a new one
    if (connector && !fbdev->fb)
        error = create_buffer(fbdev, width, height);
    if (connector && !error)
        error = show_if_free(fbdev, true);
    if (error == -EBUSY)
        error = 0;
    if (connector && !error && !fbdev->registered)
        error = register_info(fbdev, connector);
    if (error)
        pr_err("drm: card%d: no framebuffer for the console: %d\n", dev->index, error);

out:
    mutex_unlock(&fbdev->lock);
}

void drm_fbdev_restore(struct drm_device* dev) {
    struct drm_fbdev* fbdev = dev->fbdev;

    if (!fbdev || !__atomic_load_n(&fbdev->registered, __ATOMIC_ACQUIRE)) return;

    show_if_free(fbdev, true);
}

void drm_fbdev_setup(struct drm_device* dev) {
    struct drm_mode_config* config = dev->mode_config;

    if (!dev->driver->dumb_create) return;

    struct drm_fbdev* fbdev = kzalloc(sizeof(*fbdev));

    if (!fbdev) return;

    fbdev->count = 1;
    fbdev->dev = dev;
    fbdev->damage = NOTHING;
    fbdev->file = drm_file_alloc(dev, DRM_MINOR_PRIMARY);
    fbdev->wq = alloc_ordered_workqueue("drm-fbdev");
    mutex_init(&fbdev->lock);
    lock_init(&fbdev->damage_lock);
    init_work(&fbdev->work, flush_damage);
    timer_setup(&fbdev->map_timer, map_timeout);

    if (IS_ERR(fbdev->file) || !fbdev->wq) {
        if (!IS_ERR(fbdev->file))
            drm_file_free(fbdev->file);
        if (fbdev->wq)
            destroy_workqueue(fbdev->wq);

        kfree(fbdev);
        return;
    }

    drm_dev_get(dev);
    dev->fbdev = fbdev;
    mutex_lock(&config->mutex);

    for (u32 i = 0; i < config->num_connector; i++)
        drm_connector_probe(config->connectors[i]);

    mutex_unlock(&config->mutex);
    drm_fbdev_hotplug(dev);
}

void drm_fbdev_remove(struct drm_device* dev) {
    struct drm_fbdev* fbdev = dev->fbdev;

    if (!fbdev) return;

    mutex_lock(&fbdev->lock);
    __atomic_store_n(&fbdev->removed, true, __ATOMIC_RELEASE);
    dev->fbdev = NULL;
    mutex_unlock(&fbdev->lock);

    if (fbdev->registered)
        unregister_framebuffer(&fbdev->info);

    flush_workqueue(fbdev->wq);

    if (fbdev->map_file)
        fput(fbdev->map_file);

    fbdev_put(fbdev);
}
