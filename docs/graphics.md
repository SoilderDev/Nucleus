# Framebuffers and fonts

This is about simple framebuffers and the text on them. See [Graphics cards](drm.md) for the interface that Xorg, Wayland and Mesa use.

`kernel/video/`, `kernel/font/`, `drivers/video/`

## Framebuffers

`<nucleus/video/fb.h>`

A driver describes its screen with a `struct fb_info` and calls `register_framebuffer`. The core gives it a number and creates `/dev/fbN`, with the ioctls and `mmap` of Linux. Any number of providers can be registered, and their users work with all of them in the same way. The virtual terminals use the first one.

| Driver | Option | Provides |
|---|---|---|
| `limine_fb.c` | `FB_LIMINE` | The mode set by the bootloader; fixed. In `/sys`, it belongs to the platform device `simple-framebuffer.0` |
| `bochs_fb.c` | `FB_BOCHS` | QEMU's standard VGA, if the kernel has no [`DRM_BOCHS`](drm.md); any resolution, set by `video=1280x720` or `FBIOPUT_VSCREENINFO` |
| `virtual_fb.c` | `FB_VIRTUAL` | A screen in memory, for tests; off by default |
| `kernel/drm/drm_fbdev.c` | `DRM_FBDEV_EMULATION` | The screen of a [graphics card](drm.md), as long as no program uses the card itself |

A new provider needs at least this:

```c
info->ops = &my_ops;                     /* all operations are optional */
info->fix.smem_start = physical_address;
info->fix.smem_len = size;
info->fix.line_length = bytes_per_line;
info->var.xres = info->var.xres_virtual = 1024;
info->var.yres = info->var.yres_virtual = 768;
info->var.bits_per_pixel = 32;
fb_set_rgb_layout(&info->var);
info->screen = ioremap_wc(physical_address, size);

return register_framebuffer(info);
```

- Without `check_var`, the mode is fixed. With it, also provide `set_par`.
- `destroy` runs once nobody uses the framebuffer any more. Unmap and free there, not after `unregister_framebuffer`.
- If the screen does not show the memory by itself, provide `damage`, which is told what was drawn, in any context. `mmap_file` returns a file that is mapped for programs instead of the memory, and that can find out what they change. `panic_flush` shows everything after a panic.
- A driver for real hardware calls `fb_remove_conflicting(start, size)` first. It removes framebuffers marked `firmware` in that range, such as the one from Limine.

Kernel code that draws takes a reference with `fb_get(number)` and uses `fb_fill_rect` and `fb_draw_glyph`, which handle 16, 24 and 32 bits per pixel. To follow framebuffers as they appear, disappear or change mode, register a `struct fb_client`.

Programs that set a palette, such as Xorg, can do so with `FBIOPUTCMAP` and read it back, but it changes nothing: all colors are direct.

## Fonts

`<nucleus/font/font.h>`

All font formats have the same interface: load a font, then ask for glyphs. A glyph is a rectangle of coverage values from 0 to 255 with its position relative to the baseline, so bitmap and outline fonts are drawn by the same code.

```c
struct font* font = font_default();
const struct glyph* glyph = font_glyph(font, 'A', 32);

if (glyph)
    fb_draw_glyph(fb, x, y, cell_width, cell_height, glyph, ascent, 0xFFFFFF, 0x000000);

font_put(font);
```

| Format | File | Option |
|---|---|---|
| BDF bitmaps | `bdf.c` | `FONT_BDF` |
| PC Screen Font 1 and 2 | `psf.c` | `FONT_PSF` |
| TrueType outlines, in any size | `ttf.c` | `FONT_TTF` |

The format is recognised from the contents. The default font is the bootloader module `kfont.*`; `font=` names another module, and `fontsize=` sets the line height for TrueType. To use your own, copy it to `iso/` and change `module_path` in `iso/limine.conf`.

Characters that the font lacks share its replacement character, or a box. Glyphs are cached: ASCII for as long as the font exists, and the 2048 most recent others. A non-ASCII glyph is therefore only valid until the next `font_glyph` call for that font.

To add a format, pass a `struct font_format` with `open`, `metrics` and `render` to `font_register_format`. TrueType hinting and kerning are not implemented.
