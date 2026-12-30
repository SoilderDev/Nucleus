# Graphics cards

`kernel/drm/`, `kernel/dma-buf/`, `drivers/gpu/`, `<nucleus/drm/>`

Graphics cards work like the DRM and KMS of Linux: the same files, structures and `ioctl` numbers for programs, and nearly the same functions for drivers. Xorg, the Wayland compositor weston, Mesa and `modetest` run unmodified.

| File | Contents |
|---|---|
| `drm_drv.c` | Cards, their files, the master, events |
| `drm_ioctl.c` | The table of ioctls, and who may call them |
| `drm_gem.c` | Buffers (GEM): handles, names, mappings, sharing |
| `drm_syncobj.c` | Objects for synchronisation, and timelines |
| `drm_mode_config.c`, `drm_mode_object.c` | What a card has: CRTCs, planes and so on, and their properties |
| `drm_connector.c`, `drm_modes.c` | What is plugged in, its EDID and its modes |
| `drm_framebuffer.c` | Buffers with a size and a format |
| `drm_atomic.c`, `drm_atomic_uapi.c` | Changes of what the screens show |
| `drm_legacy.c` | The older ioctls, on top of that |
| `drm_vblank.c` | The time between two pictures |
| `drm_fbdev.c` | The console and `/dev/fbN` on a card |
| `kernel/dma-buf/` | Buffers that are shared as files, fences, `sync_file` |

`CONFIG_DRM` turns all of it off, and `CONFIG_DRM_FBDEV_EMULATION` only the console on cards. Drivers have their own options.

| Driver | Option | Cards |
|---|---|---|
| `drivers/gpu/virtgpu_*.c` | `DRM_VIRTIO_GPU` | Virtual machines (`virtio-gpu-pci`, `virtio-vga` and their `-gl` variants in QEMU) |
| `drivers/gpu/nvidia/` | `DRM_NVIDIA` | [NVIDIA GeForce GTX 16xx, RTX 20xx, 30xx and 40xx](nvidia.md), with their firmware |
| `drivers/gpu/simpledrm.c` | `DRM_SIMPLE` | All others, by any vendor, in the mode that the firmware has set |
| `drivers/gpu/bochs.c` | `DRM_BOCHS` | QEMU's standard card, Bochs, and `VBoxVGA` and `VBoxSVGA` of VirtualBox |
| `drivers/gpu/vmsvga.c` | `DRM_VMSVGA` | VMware, and `VMSVGA` of VirtualBox |

## Trying it

`make test` uses `virtio-vga`. For other QEMU commands:

| Options | Card |
|---|---|
| `-vga none -device virtio-vga` | Also works before the driver starts, and with other systems |
| `-vga none -device virtio-gpu-pci,max_outputs=2` | Without VGA, with two screens |
| `-vga none -device virtio-vga-gl -display gtk,gl=on` | OpenGL with the card of your computer |

| File | Purpose |
|---|---|
| `/dev/dri/card0` | Everything, for the program that has the screen |
| `/dev/dri/renderD128` | Only drawing into buffers, for everybody |
| `/sys/class/drm/card0-Virtual-1/` | A connector: `status`, `enabled`, `dpms`, `modes`, `edid` |

Writing `on`, `off` or `detect` to `status` pretends that something is connected or not.

`video=1280x720` on the [kernel command line](building.md#kernel-command-line) sets the mode of the console, and `video=Virtual-1:1280x720` that of one connector.

With several monitors, each one has its own best mode, and the console is as large as the smallest of them. On the others, it is in the upper left corner.

## How a picture gets on the screen

```text
framebuffer → plane → CRTC → encoder → connector → monitor
```

A plane shows a part of a framebuffer. The primary one is the background, and the mouse pointer has one of its own. A CRTC puts its planes together, with the timing of a mode.

All of it has a state, which is made of properties such as `FB_ID` or `CRTC_X`. A change is a set of new states, a `struct drm_atomic_state`:

1. The program, one of the older ioctls or the console fills in what is new.
2. `drm_atomic_check_only` finds out whether it makes sense, and asks the driver. Nothing has happened until then, so a change is either done completely or not at all.
3. `drm_atomic_commit` makes the new states the current ones.
4. The change waits for the fences of its buffers and for the change before it. Then the driver programs the hardware.
5. With the next vertical blank, the picture is on the screen. The program gets its event, and buffers that are not shown any more are released.

If the program does not want to wait, a thread of the CRTC does the last two steps.

The first program that opens the card is its **master**, and the only one that can change something. Another one can take over after `DRM_IOCTL_DROP_MASTER`, or when the first one closes its files. Mappings of buffers count as well. If there is no master, the console comes back.

## Buffers and fences

`struct drm_gem_object` is a buffer in normal memory. Programs have handles for it, which mean something only for one open file. To share it, a program makes it a file (`DRM_IOCTL_PRIME_HANDLE_TO_FD`) and sends that over a [UNIX socket](sockets.md). The buffer is freed when there is no handle, file, framebuffer or mapping any more.

A `struct dma_fence` tells when something is done, such as drawing. The buffer remembers the fences of those who use it, in its `struct dma_resv`, so that a compositor does not show a picture that is not finished. Programs can also handle fences themselves, as files (`IN_FENCE_FD`, `OUT_FENCE_PTR`) or with syncobjs.

A driver has to signal each of its fences sooner or later, even if the hardware is gone. Nobody may wait for a fence with a lock that is needed until it is signaled.

## Writing a driver

This is a complete driver for a screen that shows memory and has one mode. `struct my_card` has the parts of the card. `show_pages`, `set_mode` and `switch_off` are up to you:

```c
#include <nucleus/drm/kms.h>

struct my_card {
    struct drm_device drm;
    struct drm_plane plane;
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
};

static int plane_check(struct drm_plane* plane, struct drm_atomic_state* state) {
    struct drm_plane_state* new = state->planes[plane->index].new_state;

    if (!new->crtc) return 0;

    return drm_atomic_helper_check_plane_state(new, state->crtcs[new->crtc->index].new_state, false, true);
}

static void plane_update(struct drm_plane* plane, struct drm_atomic_state* state) {
    const struct drm_plane_state* new = state->planes[plane->index].new_state;
    struct my_card* card = container_of(plane, struct my_card, plane);

    if (new->visible)
        show_pages(card, new->fb->obj[0]->pages, new->fb->pitches[0]);
}

static void crtc_enable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    set_mode(container_of(crtc, struct my_card, crtc), &state->crtcs[crtc->index].new_state->mode);
    drm_crtc_vblank_on(crtc);
}

static void crtc_disable(struct drm_crtc* crtc, struct drm_atomic_state* state) {
    drm_crtc_vblank_off(crtc);
    switch_off(container_of(crtc, struct my_card, crtc));
}

static enum drm_connector_status detect(struct drm_connector* connector) {
    return connector_status_connected;
}

static int get_modes(struct drm_connector* connector) {
    struct drm_display_mode* mode = drm_cvt_mode(1024, 768, 60);

    if (!mode) return 0;

    mode->info.type |= DRM_MODE_TYPE_PREFERRED;
    drm_mode_probed_add(connector, mode);

    return 1;
}

static const struct drm_plane_funcs plane_funcs = { .atomic_check = plane_check, .atomic_update = plane_update };
static const struct drm_crtc_funcs crtc_funcs = {
    .atomic_enable = crtc_enable, .atomic_disable = crtc_disable,
    .enable_vblank = drm_crtc_vblank_start_timer, .disable_vblank = drm_crtc_vblank_cancel_timer,
};
static const struct drm_connector_funcs connector_funcs = { .detect = detect, .get_modes = get_modes };
static const u32 formats[] = { DRM_FORMAT_XRGB8888 };
```

In `probe`, with a `card` of zeros, and with the errors checked:

```c
drm_dev_init(&card->drm, &my_driver, &pdev->dev);
drm_mode_config_init(&card->drm);
card->drm.mode_config->max_width = card->drm.mode_config->max_height = 4096;

drm_plane_init(&card->drm, &card->plane, DRM_PLANE_TYPE_PRIMARY, 1, &plane_funcs, formats, 1, NULL, 0);
drm_crtc_init(&card->drm, &card->crtc, &card->plane, NULL, &crtc_funcs);
drm_encoder_init(&card->drm, &card->encoder, DRM_MODE_ENCODER_DAC, 1, NULL);
drm_connector_init(&card->drm, &card->connector, DRM_MODE_CONNECTOR_VGA, &connector_funcs);
drm_connector_attach_encoder(&card->connector, &card->encoder);
drm_vblank_init(&card->drm, 1);

drm_dev_register(&card->drm);
drm_fbdev_setup(&card->drm);
```

- `struct drm_driver` has the name, the features (`DRIVER_GEM | DRIVER_MODESET` here), `dumb_create`, which makes buffers for programs without a driver of their own, and `release`. The latter calls `drm_mode_config_cleanup` and frees the card.
- A driver for a card that the firmware has used calls [`fb_remove_conflicting`](graphics.md#framebuffers) first.
- Hardware with an interrupt for vertical blanks switches it on and off in `enable_vblank` and `disable_vblank`, and calls `drm_crtc_handle_vblank` in it. The functions above use a timer instead.
- If monitors have an EDID, give it to `drm_connector_update_edid` in `get_modes`, which takes the modes from there. When something is plugged in, call `drm_helper_hpd_irq_event`.
- If the hardware needs to know what has changed in a picture, call `drm_plane_enable_fb_damage_clips` and ask `drm_atomic_helper_damage_merged`.
- If the driver needs [firmware](devices.md#firmware) and takes long to start, `simpledrm_pause` in `shadow.h` keeps the picture until then.
- To remove the card, call `drm_dev_unplug`, `drm_atomic_helper_shutdown` and `drm_dev_put`. Programs can still have its files, and get `ENODEV`. Nothing calls the hardware any more after the first one.
- `panic_flush` makes the last messages of a [panic](library.md#panic) visible. It may not wait, allocate memory or take locks.
- Own ioctls for drawing are in a table made with `DRM_IOCTL_DEF_DRV`. `DRM_RENDER_ALLOW` allows them on the render node.

Many cards only show a part of their own memory. `drivers/gpu/shadow.h` is for them: programs draw into normal memory, and what has changed is copied. A driver only has to set modes, as `bochs.c` does in about 200 lines. If a card can do more, these functions are for it:

| Function | Purpose |
|---|---|
| `check_fb`, `scan_out` | Buffers that are already in the memory of the card are shown without a copy. `DRM_IOCTL_MODE_DIRTYFB` answers `ENOSYS` for them, as there is nothing to do |
| `vblank_time` | When the last vertical blank was. The timer follows it |
| `flip_done` | Whether the new picture is on the screen. Programs only get their event after that, or after ten pictures |
| `set_cursor`, `move_cursor` | Mouse pointers |

`drivers/gpu/virtgpu_display.c` is a complete example with several screens and mouse pointers.

## The virtio card

| File | Contents |
|---|---|
| `virtgpu.h` | The commands of the card |
| `virtgpu_drv.c` | Finding and removing it, changes of the window |
| `virtgpu_vq.c` | Sending commands and signaling fences |
| `virtgpu_object.c` | Buffers, which have a copy on the host |
| `virtgpu_display.c` | Screens and mouse pointers |
| `virtgpu_3d.c` | Passing on the commands of Mesa |

The host does not see what programs write into a buffer. They have to say what they have changed, with `DRM_IOCTL_MODE_DIRTYFB`, `FB_DAMAGE_CLIPS` or by showing another buffer, and the driver has that part copied. The [console](graphics.md) does so by itself. If the window on the host changes its size, that size becomes the preferred mode, and programs get a message.

## Testing

`tests/drm.c` makes the calls of libdrm on a virtio card and never touches a real one. It is a part of `tests/run.sh`, which skips it on your own system. To compare with Linux, run it in a virtual machine there, with `DRM_ON_LINUX=1`. `drm --show 10` shows a picture with four colors for ten seconds. With `DRM_ANY=1` that works on any card, and so does `drm --modes`, which tries all modes.

## Limitations

- Real cards of AMD and Intel, and those of NVIDIA that `nvkms` is not for, only have `simpledrm`.
- `simpledrm` cannot change the mode, or tell what is plugged in.
- Mouse pointers in hardware are only for virtio and NVIDIA. Pictures can tear if `shadow.c` copies them.
- Planes cannot be scaled or rotated, and are linear unless a driver has other modifiers.
- No leases, writeback connectors, connectors that come and go (DisplayPort MST), content protection, variable refresh rates or tiled monitors.
- Of the modes in an EDID, interlaced ones, those with 59.94 instead of 60 Hz that are not listed themselves, and established timings of the third kind above 60 Hz are left out.
- There is no framework for moving buffers between a card and normal memory (TTM), and no scheduler for drawing. The NVIDIA driver has [its own way](nvidia.md#3d).
- The virtio driver takes no buffers of other cards, and has no blob resources or context types, so there is OpenGL (virgl), but no Vulkan (venus).
- The console keeps its size when the window on the host changes.
