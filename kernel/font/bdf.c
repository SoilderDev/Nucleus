#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/font/font.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>

// Glyph Bitmap Distribution Format: a text file. Opening it builds an index of
// the glyphs, whose bitmaps are read when they are needed.

#define MAX_GLYPHS 65536
#define MAX_GLYPH_SIZE 256

struct bdf_glyph {
    u32 codepoint;
    u32 offset;             // of the first line after ENCODING
};

struct bdf_font {
    int ascent, descent;
    int width, height, x, y; // FONTBOUNDINGBOX
    u32 count;
    struct bdf_glyph* glyphs; // sorted by codepoint
};

struct reader {
    const char* pos;
    const char* end;
};

// Moves to the next line. The current one is returned without its end.
static bool next_line(struct reader* r, const char** line, usize* length) {
    if (r->pos >= r->end) return false;

    *line = r->pos;

    while (r->pos < r->end && *r->pos != '\n')
        r->pos++;

    *length = r->pos - *line;

    if (r->pos < r->end)
        r->pos++;

    while (*length && ((*line)[*length - 1] == '\r' || (*line)[*length - 1] == ' '))
        (*length)--;

    return true;
}

// Reads the numbers behind a keyword. Returns how many there are, or -1 if the
// line starts with something else.
static int read_numbers(const char* line, usize length, cstr keyword, int* out, int max) {
    usize pos = strlen(keyword);
    int count = 0;

    if (length < pos || strncmp(line, keyword, pos) || (length > pos && line[pos] != ' ')) return -1;

    while (count < max) {
        while (pos < length && line[pos] == ' ')
            pos++;

        bool negative = pos < length && line[pos] == '-';

        if (negative)
            pos++;

        if (pos >= length || line[pos] < '0' || line[pos] > '9') break;

        int value = 0;

        while (pos < length && line[pos] >= '0' && line[pos] <= '9' && value < 100000000)
            value = value * 10 + (line[pos++] - '0');

        out[count++] = negative ? -value : value;
    }

    return count;
}

static void sort_glyphs(struct bdf_glyph* glyphs, u32 count) {
    // Files are usually sorted already
    for (u32 i = 1; i < count; i++) {
        struct bdf_glyph glyph = glyphs[i];
        u32 at = i;

        for (; at && glyphs[at - 1].codepoint > glyph.codepoint; at--)
            glyphs[at] = glyphs[at - 1];

        glyphs[at] = glyph;
    }
}

static int bdf_open(struct font* font) {
    struct reader r = { (const char*)font->data, (const char*)font->data + font->size };
    const char* line;
    usize length;
    int n[4];

    if (font->size < 10 || memcmp(font->data, "STARTFONT ", 10)) return -EINVAL;

    struct bdf_font* bdf = kzalloc(sizeof(*bdf));
    if (!bdf) return -ENOMEM;

    int expected = 0;

    while (next_line(&r, &line, &length)) {
        if (read_numbers(line, length, "FONTBOUNDINGBOX", n, 4) == 4) {
            bdf->width = n[0];
            bdf->height = n[1];
            bdf->x = n[2];
            bdf->y = n[3];
        } else if (read_numbers(line, length, "FONT_ASCENT", n, 1) == 1) {
            bdf->ascent = n[0];
        } else if (read_numbers(line, length, "FONT_DESCENT", n, 1) == 1) {
            bdf->descent = n[0];
        } else if (read_numbers(line, length, "CHARS", n, 1) == 1) {
            expected = n[0];
            break;
        }
    }

    if (!bdf->ascent && !bdf->descent) {
        bdf->ascent = bdf->height + bdf->y;
        bdf->descent = -bdf->y;
    }

    int size = bdf->ascent + bdf->descent;

    if (expected <= 0 || expected > MAX_GLYPHS || bdf->width <= 0 || bdf->width > MAX_GLYPH_SIZE ||
        size <= 0 || size > MAX_GLYPH_SIZE || !(bdf->glyphs = kvmalloc(expected * sizeof(*bdf->glyphs)))) {
        kfree(bdf);
        return -EINVAL;
    }

    while (bdf->count < (u32)expected && next_line(&r, &line, &length)) {
        if (read_numbers(line, length, "ENCODING", n, 1) == 1 && n[0] >= 0)
            bdf->glyphs[bdf->count++] = (struct bdf_glyph) { n[0], (const u8*)r.pos - font->data };
    }

    sort_glyphs(bdf->glyphs, bdf->count);
    font->private_data = bdf;
    font->native_size = size;

    return 0;
}

static void bdf_close(struct font* font) {
    struct bdf_font* bdf = font->private_data;

    kvfree(bdf->glyphs);
    kfree(bdf);
}

static void bdf_metrics(struct font* font, int size, struct font_metrics* out) {
    (void)size;

    struct bdf_font* bdf = font->private_data;

    out->ascent = bdf->ascent;
    out->descent = bdf->descent;
    out->advance = bdf->width;
}

static int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 :
           c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0;
}

static int bdf_render(struct font* font, u32 codepoint, int size, struct glyph* out) {
    (void)size;

    struct bdf_font* bdf = font->private_data;
    u32 low = 0, high = bdf->count;

    while (low < high) {
        u32 middle = (low + high) / 2;

        if (bdf->glyphs[middle].codepoint < codepoint)
            low = middle + 1;
        else
            high = middle;
    }

    if (low == bdf->count || bdf->glyphs[low].codepoint != codepoint) return -ENOENT;

    struct reader r = { (const char*)font->data + bdf->glyphs[low].offset, (const char*)font->data + font->size };
    int box[4] = { bdf->width, bdf->height, bdf->x, bdf->y };
    int advance[2] = { bdf->width, 0 };
    const char* line;
    usize length;

    for (;;) {
        if (!next_line(&r, &line, &length)) return -ENOENT;

        if (length == 6 && !memcmp(line, "BITMAP", 6)) break;
        if (length == 7 && !memcmp(line, "ENDCHAR", 7)) return -ENOENT;

        read_numbers(line, length, "BBX", box, 4);
        read_numbers(line, length, "DWIDTH", advance, 2);
    }

    if (box[0] < 0 || box[0] > MAX_GLYPH_SIZE || box[1] < 0 || box[1] > MAX_GLYPH_SIZE) return -ENOENT;

    out->width = box[0];
    out->height = box[1];
    out->left = box[2];
    out->top = box[3] + box[1];
    out->advance = advance[0];
    out->coverage = kzalloc(box[0] * box[1] + 1);

    if (!out->coverage) return -ENOMEM;

    for (int y = 0; y < box[1] && next_line(&r, &line, &length); y++) {
        for (int x = 0; x < box[0] && (usize)x / 4 < length; x++) {
            if (hex_digit(line[x / 4]) & (8 >> x % 4))
                out->coverage[y * box[0] + x] = 255;
        }
    }

    return 0;
}

static struct font_format bdf_format = {
    .name = "BDF",
    .open = bdf_open,
    .close = bdf_close,
    .metrics = bdf_metrics,
    .render = bdf_render,
};

static int bdf_init(void) {
    return font_register_format(&bdf_format);
}

subsys_initcall(bdf_init);
