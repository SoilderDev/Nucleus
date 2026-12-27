#ifndef _FONT_H
#define _FONT_H

#include <nucleus/kernel.h>
#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>

// One interface for all kinds of fonts. A font format turns a file into a font
// object and draws glyphs; everything else uses the functions below and does not
// know what kind of font it has.

// A drawn character: how much of each pixel is covered, from 0 to 255
struct glyph {
    int width, height;
    int left;               // from the pen to the first column
    int top;                // from the baseline up to the first row
    int advance;            // how far the pen moves
    u8* coverage;           // width * height, row by row
};

struct font_metrics {
    int ascent;             // above the baseline
    int descent;            // below it, positive
    int advance;            // of the widest usual character
};

struct font;

struct font_format {
    cstr name;
    // Returns 0 if the data has this format. The data stays valid while the font
    // exists. Sets font->private_data and font->native_size.
    int (*open)(struct font* font);
    void (*close)(struct font* font);
    // Sizes are the height of a line in pixels
    void (*metrics)(struct font* font, int size, struct font_metrics* out);
    // Fills in a glyph with coverage from kmalloc(), or returns -ENOENT if the
    // font does not have the character
    int (*render)(struct font* font, u32 codepoint, int size, struct glyph* out);
    struct list_head node;
};

struct font {
    char name[32];
    const struct font_format* format;
    const u8* data;
    usize size;
    bool owns_data;
    int native_size;        // line height of bitmaps, 0 if any size is good
    void* private_data;
    u32 count;
    mutex_t lock;
    struct list_head node;
    struct list_head* cache; // drawn glyphs, by hash
    struct list_head old_glyphs; // those that can be dropped, oldest first
    u32 cached;             // length of old_glyphs
};

int font_register_format(struct font_format* format);

// Makes a font from the contents of a file. With `copy`, the data is not needed
// afterwards. Returns a reference or NULL.
struct font* font_load(cstr name, const void* data, usize size, bool copy);

// The same with a file, or with a module of the bootloader
struct font* font_load_file(cstr path);
struct font* font_load_module(cstr name);

struct font* font_get(struct font* font);
void font_put(struct font* font);

// The font that the system uses unless told otherwise, with a reference. It is
// the module or file named by font= on the command line, or kfont.*.
struct font* font_default(void);

void font_metrics(struct font* font, int size, struct font_metrics* out);

// Draws a character, or a replacement if the font does not have it. The result
// belongs to the font: ASCII characters stay valid as long as it, others until
// the next call. NULL if out of memory.
const struct glyph* font_glyph(struct font* font, u32 codepoint, int size);

// Decodes UTF-8. Returns the number of bytes used, at least 1; invalid input
// gives U+FFFD.
usize utf8_decode(const u8* text, usize size, u32* codepoint);

#endif // _FONT_H
