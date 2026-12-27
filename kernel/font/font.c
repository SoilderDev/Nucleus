#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/font/font.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>

#define CACHE_BUCKETS 256
#define CACHE_MAX     2048    // without ASCII, which always stays
#define MAX_FONT_SIZE (32ULL << 20)
#define REPLACEMENT 0xFFFD

struct cached_glyph {
    struct list_head node;
    struct list_head age;   // in font->old_glyphs, except for ASCII
    u32 codepoint;
    int size;
    struct glyph glyph;
};

static mutex_t font_lock = MUTEX_INIT;
static LIST_HEAD(formats);
static LIST_HEAD(fonts);
static struct font* default_font = NULL;

int font_register_format(struct font_format* format) {
    if (!format || !format->open || !format->render || !format->metrics) return -EINVAL;

    mutex_lock(&font_lock);
    list_add_tail(&format->node, &formats);
    mutex_unlock(&font_lock);

    return 0;
}

struct font* font_load(cstr name, const void* data, usize size, bool copy) {
    struct font* font = kzalloc(sizeof(*font));
    struct list_head* cache = kmalloc(CACHE_BUCKETS * sizeof(*cache));

    if (font && copy) {
        void* own = kvmalloc(size);

        if (own)
            memcpy(own, data, size);

        data = own;
    }

    if (!font || !cache || !data) {
        kfree(font);
        kfree(cache);
        return NULL;
    }

    for (int i = 0; i < CACHE_BUCKETS; i++)
        INIT_LIST_HEAD(&cache[i]);

    snprintf(font->name, sizeof(font->name), "%s", name);

    // A prefix that several formats share
    if (font->name[0] && font->name[strlen(font->name) - 1] == '.')
        font->name[strlen(font->name) - 1] = 0;
    font->data = data;
    font->size = size;
    font->owns_data = copy;
    font->count = 1;
    font->cache = cache;
    mutex_init(&font->lock);
    INIT_LIST_HEAD(&font->old_glyphs);

    mutex_lock(&font_lock);

    struct font_format* format;

    list_for_each_entry(format, &formats, node) {
        if (!format->open(font)) {
            font->format = format;
            break;
        }
    }

    if (font->format)
        list_add_tail(&font->node, &fonts);

    mutex_unlock(&font_lock);

    if (font->format) {
        pr_info("font: %s is a %s font\n", font->name, font->format->name);
        return font;
    }

    pr_warn("font: %s has no known format\n", font->name);

    if (copy)
        kvfree((void*)data);

    kfree(cache);
    kfree(font);

    return NULL;
}

struct font* font_load_file(cstr path) {
    struct file* file;
    struct font* font = NULL;

    if (filp_open(AT_FDCWD, path, O_RDONLY, 0, &file) < 0) return NULL;

    usize size = file->inode->size;
    u8* data = size && size <= MAX_FONT_SIZE ? kvmalloc(size) : NULL;
    off_t pos = 0;
    ssize_t result = 1;

    while (data && result > 0 && (usize)pos < size)
        result = file_read(file, data + pos, size - pos, &pos);

    if (data && (usize)pos == size)
        font = font_load(path, data, size, true);

    kvfree(data);
    fput(file);

    return font;
}

struct font* font_load_module(cstr name) {
    u64 size;
    void* data = limine_get_module(name, &size);

    return data ? font_load(name, data, size, false) : NULL;
}

struct font* font_get(struct font* font) {
    __atomic_add_fetch(&font->count, 1, __ATOMIC_RELAXED);
    return font;
}

static void forget_glyph(struct cached_glyph* entry) {
    list_del(&entry->node);
    list_del(&entry->age);
    kfree(entry->glyph.coverage);
    kfree(entry);
}

void font_put(struct font* font) {
    if (!font || __atomic_sub_fetch(&font->count, 1, __ATOMIC_ACQ_REL)) return;

    mutex_lock(&font_lock);
    list_del(&font->node);
    mutex_unlock(&font_lock);

    for (int i = 0; i < CACHE_BUCKETS; i++) {
        while (!list_empty(&font->cache[i]))
            forget_glyph(list_entry(font->cache[i].next, struct cached_glyph, node));
    }

    if (font->format->close)
        font->format->close(font);

    if (font->owns_data)
        kvfree((void*)font->data);

    kfree(font->cache);
    kfree(font);
}

struct font* font_default(void) {
    static bool tried = false;
    static mutex_t lock = MUTEX_INIT;
    char name[64];

    mutex_lock(&lock);

    if (!default_font && !tried) {
        if (cmdline_get("font", name, sizeof(name)) > 0)
            default_font = *name == '/' ? font_load_file(name) : font_load_module(name);

        if (!default_font)
            default_font = font_load_module("kfont.");

        tried = true;
    }

    struct font* font = default_font ? font_get(default_font) : NULL;

    mutex_unlock(&lock);

    return font;
}

void font_metrics(struct font* font, int size, struct font_metrics* out) {
    font->format->metrics(font, font->native_size ? font->native_size : size, out);
}

// A box, for fonts that have no replacement character either
static int draw_box(struct font* font, int size, struct glyph* out) {
    struct font_metrics m;

    font->format->metrics(font, size, &m);
    out->width = m.advance > 4 ? m.advance - 2 : m.advance;
    out->height = m.ascent > 1 ? m.ascent : 1;
    out->left = (m.advance - out->width) / 2;
    out->top = out->height;
    out->advance = m.advance;
    out->coverage = kzalloc(out->width * out->height + 1);

    if (!out->coverage) return -ENOMEM;

    for (int y = 0; y < out->height; y++) {
        for (int x = 0; x < out->width; x++) {
            if (!x || !y || x == out->width - 1 || y == out->height - 1)
                out->coverage[y * out->width + x] = 255;
        }
    }

    return 0;
}

static struct cached_glyph* find_glyph(struct font* font, u32 codepoint, int size) {
    struct list_head* bucket = &font->cache[(codepoint * 31 + size) % CACHE_BUCKETS];
    struct cached_glyph* entry;

    list_for_each_entry(entry, bucket, node) {
        if (entry->codepoint == codepoint && entry->size == size)
            return entry;
    }

    // Programs can print any character, so there has to be a limit
    if (codepoint >= 128 && font->cached >= CACHE_MAX) {
        forget_glyph(list_entry(font->old_glyphs.next, struct cached_glyph, age));
        font->cached--;
    }

    entry = kzalloc(sizeof(*entry));
    if (!entry) return NULL;

    INIT_LIST_HEAD(&entry->age);

    int result = font->format->render(font, codepoint, size, &entry->glyph);

    if (result == -ENOENT && codepoint != REPLACEMENT) {
        // All characters that the font does not have share one glyph
        kfree(entry);
        return find_glyph(font, REPLACEMENT, size);
    }

    if (result == -ENOENT)
        result = draw_box(font, size, &entry->glyph);

    if (result < 0) {
        kfree(entry);
        return NULL;
    }

    entry->codepoint = codepoint;
    entry->size = size;
    list_add(&entry->node, bucket);

    if (codepoint >= 128) {
        list_add_tail(&entry->age, &font->old_glyphs);
        font->cached++;
    }

    return entry;
}

const struct glyph* font_glyph(struct font* font, u32 codepoint, int size) {
    mutex_lock(&font->lock);

    struct cached_glyph* entry = find_glyph(font, codepoint, font->native_size ? font->native_size : size);

    mutex_unlock(&font->lock);

    return entry ? &entry->glyph : NULL;
}

usize utf8_decode(const u8* text, usize size, u32* codepoint) {
    static const u32 lowest[4] = { 0, 0x80, 0x800, 0x10000 };
    u8 first = text[0];
    int more = first < 0x80 ? 0 : (first & 0xE0) == 0xC0 ? 1 : (first & 0xF0) == 0xE0 ? 2 :
               (first & 0xF8) == 0xF0 ? 3 : -1;

    *codepoint = REPLACEMENT;

    if (more < 0) return 1;

    u32 value = more ? first & (0x3F >> more) : first;

    for (int i = 1; i <= more; i++) {
        if ((usize)i >= size || (text[i] & 0xC0) != 0x80) return i;

        value = value << 6 | (text[i] & 0x3F);
    }

    if (value >= lowest[more] && value <= 0x10FFFF && (value < 0xD800 || value > 0xDFFF))
        *codepoint = value;

    return more + 1;
}
