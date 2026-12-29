#ifndef _FB_H
#define _FB_H

#include <nucleus/dev/device.h>
#include <nucleus/font/font.h>

// Framebuffers. A driver describes its screen with a struct fb_info and
// registers it; everything else, such as /dev/fbN and the console, works with
// all drivers in the same way.

#define FB_MAJOR 29
#define FB_MAX   32

#define FBIOGET_VSCREENINFO 0x4600
#define FBIOPUT_VSCREENINFO 0x4601
#define FBIOGET_FSCREENINFO 0x4602
#define FBIOGETCMAP         0x4604
#define FBIOPUTCMAP         0x4605
#define FBIOPAN_DISPLAY     0x4606
#define FBIOBLANK           0x4611

#define FB_TYPE_PACKED_PIXELS 0
#define FB_VISUAL_TRUECOLOR   2
#define FB_ACCEL_NONE         0

#define FB_ACTIVATE_NOW  0
#define FB_ACTIVATE_TEST 2
#define FB_ACTIVATE_MASK 15

#define FB_BLANK_UNBLANK   0
#define FB_BLANK_POWERDOWN 4

struct fb_fix_screeninfo {
    char id[16];
    u64 smem_start;
    u32 smem_len;
    u32 type, type_aux;
    u32 visual;
    u16 xpanstep, ypanstep, ywrapstep;
    u32 line_length;
    u64 mmio_start;
    u32 mmio_len;
    u32 accel;
    u16 capabilities;
    u16 reserved[2];
};

struct fb_bitfield {
    u32 offset;
    u32 length;
    u32 msb_right;
};

struct fb_var_screeninfo {
    u32 xres, yres;
    u32 xres_virtual, yres_virtual;
    u32 xoffset, yoffset;
    u32 bits_per_pixel;
    u32 grayscale;
    struct fb_bitfield red, green, blue, transp;
    u32 nonstd;
    u32 activate;
    u32 height, width;              // in mm
    u32 accel_flags;
    u32 pixclock;
    u32 left_margin, right_margin, upper_margin, lower_margin;
    u32 hsync_len, vsync_len;
    u32 sync, vmode, rotate, colorspace;
    u32 reserved[4];
};

// A palette in the memory of a program
struct fb_cmap_user {
    u32 start, len;
    u16 *red, *green, *blue, *transp;   // the last one can be NULL
};

_Static_assert(sizeof(struct fb_fix_screeninfo) == 80, "bad fb_fix_screeninfo layout");
_Static_assert(sizeof(struct fb_var_screeninfo) == 160, "bad fb_var_screeninfo layout");

struct fb_info;

#define FB_CMAP_SIZE 256

// Everything here is optional. A driver without check_var() has a fixed mode.
struct fb_ops {
    // Adjusts a requested mode to one the hardware has, or returns an error
    int  (*check_var)(struct fb_info* info, struct fb_var_screeninfo* var);
    // Switches to the mode in info->var and updates info->fix.line_length
    int  (*set_par)(struct fb_info* info);
    int  (*pan_display)(struct fb_info* info, u32 xoffset, u32 yoffset);
    int  (*blank)(struct fb_info* info, int mode);
    // For screens that do not show the memory by themselves: something was drawn there. In
    // any context. mmap_file() finds out what programs draw; see struct file_operations.
    void (*damage)(struct fb_info* info, int x, int y, int width, int height);
    int  (*mmap_file)(struct fb_info* info, struct file** out);
    // The kernel has panicked: shows everything, without waiting for anybody
    void (*panic_flush)(struct fb_info* info);
    // The last user is gone after unregister_framebuffer()
    void (*destroy)(struct fb_info* info);
};

struct fb_info {
    // Set by the driver before it registers. The physical address is
    // fix.smem_start, or 0 if the screen is in memory from vmalloc().
    const struct fb_ops* ops;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    u8* screen;                     // mapping in the kernel
    bool firmware;                  // makes room for a driver of the same device
    void* par;                      // for the driver
    struct device* parent;          // the hardware, or NULL

    // Only kept for programs that ask for it, as all colors are direct
    u16 cmap[4][FB_CMAP_SIZE];
    int node;
    bool registered;
    u32 count;
    mutex_t lock;                   // mode changes
    struct device* device;
};

int register_framebuffer(struct fb_info* info);
void unregister_framebuffer(struct fb_info* info);

// Removes firmware framebuffers in a range of physical memory. A driver calls
// this before it touches the device. True if there were any.
bool fb_remove_conflicting(u64 start, u64 size);

// The same for other users of the memory of a device. remove() is called once, in a task.
struct fb_aperture {
    u64 start, size;
    void (*remove)(struct fb_aperture* aperture);
    struct list_head node;
};

void fb_aperture_add(struct fb_aperture* aperture);

// Returns a reference to a framebuffer, or NULL
struct fb_info* fb_get(int node);
void fb_put(struct fb_info* info);

int fb_set_var(struct fb_info* info, struct fb_var_screeninfo* var);
int fb_blank(struct fb_info* info, int mode);

// Those who want to know about framebuffers. New clients are told about the
// existing ones.
struct fb_client {
    void (*added)(struct fb_info* info);
    void (*removed)(struct fb_info* info);
    void (*mode_changed)(struct fb_info* info);
    struct list_head node;
};

void fb_register_client(struct fb_client* client);

// /proc/fb
struct seq_file;
void fb_seq_show(struct seq_file* m);

// Fills in the color layout for 16, 24 or 32 bits per pixel
int fb_set_rgb_layout(struct fb_var_screeninfo* var);

// Drawing, for the kernel. Colors are 0xRRGGBB, parts outside are cut off.
void fb_fill_rect(struct fb_info* info, int x, int y, int width, int height, u32 color);

// Draws a glyph on a background of the given size. `ascent` is the distance from
// the top of that to the baseline.
void fb_draw_glyph(struct fb_info* info, int x, int y, int width, int height, const struct glyph* glyph,
                   int ascent, u32 color, u32 background);

#endif // _FB_H
