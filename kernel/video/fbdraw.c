#include <nucleus/kernel.h>
#include <nucleus/video/fb.h>

#define LINE_MAX 256    // widest glyph cell

static u32 pack_channel(u32 value, const struct fb_bitfield* field) {
    return field->length >= 8 ? value << (field->length - 8) << field->offset
                              : value >> (8 - field->length) << field->offset;
}

static u32 pack_color(const struct fb_info* info, u32 color) {
    return pack_channel(color >> 16 & 255, &info->var.red) | pack_channel(color >> 8 & 255, &info->var.green) |
           pack_channel(color & 255, &info->var.blue);
}

static u8* pixel_address(const struct fb_info* info, int x, int y) {
    return info->screen + (u64)(y + info->var.yoffset) * info->fix.line_length +
           (x + info->var.xoffset) * (info->var.bits_per_pixel / 8);
}

// Video memory is slow to read, so all of this only writes
static void put_line(const struct fb_info* info, int x, int y, const u32* pixels, int count) {
    u8* out = pixel_address(info, x, y);

    switch (info->var.bits_per_pixel) {
    case 32:
        for (int i = 0; i < count; i++)
            ((volatile u32*)out)[i] = pixels[i];
        break;
    case 24:
        for (int i = 0; i < count; i++) {
            out[i * 3] = pixels[i];
            out[i * 3 + 1] = pixels[i] >> 8;
            out[i * 3 + 2] = pixels[i] >> 16;
        }
        break;
    case 16:
        for (int i = 0; i < count; i++)
            ((volatile u16*)out)[i] = pixels[i];
        break;
    }
}

static void damage(struct fb_info* info, int x, int y, int width, int height) {
    if (width > 0 && height > 0 && info->ops && info->ops->damage)
        info->ops->damage(info, x, y, width, height);
}

void fb_fill_rect(struct fb_info* info, int x, int y, int width, int height, u32 color) {
    u32 line[LINE_MAX];
    int right = x + width, bottom = y + height;

    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (right > (int)info->var.xres)
        right = info->var.xres;
    if (bottom > (int)info->var.yres)
        bottom = info->var.yres;

    int top = y;

    color = pack_color(info, color);

    for (int i = 0; i < LINE_MAX && i < right - x; i++)
        line[i] = color;

    for (; y < bottom; y++) {
        for (int at = x; at < right; at += LINE_MAX)
            put_line(info, at, y, line, right - at < LINE_MAX ? right - at : LINE_MAX);
    }

    damage(info, x, top, right - x, bottom - top);
}

static u32 blend(u32 color, u32 background, u32 coverage) {
    u32 result = 0;

    for (int shift = 0; shift < 24; shift += 8) {
        u32 a = color >> shift & 255, b = background >> shift & 255;

        result |= (a * coverage + b * (255 - coverage) + 127) / 255 << shift;
    }

    return result;
}

void fb_draw_glyph(struct fb_info* info, int x, int y, int width, int height, const struct glyph* glyph,
                   int ascent, u32 color, u32 background) {
    u32 line[LINE_MAX];
    u32 packed_color = pack_color(info, color);
    u32 packed_background = pack_color(info, background);

    if (x < 0 || y < 0 || x >= (int)info->var.xres || y >= (int)info->var.yres) return;

    if (width > (int)info->var.xres - x)
        width = info->var.xres - x;
    if (width > LINE_MAX)
        width = LINE_MAX;
    if (height > (int)info->var.yres - y)
        height = info->var.yres - y;

    for (int row = 0; row < height; row++) {
        int glyph_row = glyph ? row - (ascent - glyph->top) : -1;
        const u8* coverage = glyph_row >= 0 && glyph_row < glyph->height ? glyph->coverage + glyph_row * glyph->width
                                                                         : NULL;

        for (int column = 0; column < width; column++) {
            int glyph_column = glyph ? column - glyph->left : 0;
            u32 value = coverage && glyph_column >= 0 && glyph_column < glyph->width ? coverage[glyph_column] : 0;

            line[column] = !value ? packed_background : value == 255 ? packed_color :
                           pack_color(info, blend(color, background, value));
        }

        put_line(info, x, y + row, line, width);
    }

    damage(info, x, y, width, height);
}
