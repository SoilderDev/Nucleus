#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/font/font.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>

// PC Screen Font, versions 1 and 2. The bitmaps are numbered, and an optional
// table behind them says which characters each one stands for.

#define PSF1_MAGIC0   0x36
#define PSF1_MAGIC1   0x04
#define PSF1_MODE512  1
#define PSF1_MODEHASTAB 2
#define PSF1_MODESEQ  4
#define PSF1_SEPARATOR 0xFFFF
#define PSF1_STARTSEQ  0xFFFE

#define PSF2_MAGIC     0x864AB572
#define PSF2_HAS_TABLE 1
#define PSF2_SEPARATOR 0xFF
#define PSF2_STARTSEQ  0xFE

struct psf2_header {
    u32 magic, version, header_size, flags;
    u32 length, char_size, height, width;
};

struct psf_map {
    u32 codepoint;
    u32 index;
};

struct psf_font {
    const u8* bitmaps;
    u32 length, char_size;
    int width, height;
    struct psf_map* map;    // NULL: characters are numbers of bitmaps
    u32 map_count;
};

static void add_mapping(struct psf_font* psf, u32 codepoint, u32 index) {
    if (psf->map)
        psf->map[psf->map_count] = (struct psf_map) { codepoint, index };

    psf->map_count++;
}

// Goes over the table. Without a map, this only counts the entries.
static void read_table(struct psf_font* psf, const u8* pos, const u8* end, bool version2) {
    psf->map_count = 0;

    for (u32 index = 0; index < psf->length && pos < end; index++) {
        bool sequence = false; // combining characters, not supported

        while (pos < end) {
            u32 codepoint;

            if (version2) {
                if (*pos == PSF2_SEPARATOR) {
                    pos++;
                    break;
                }

                if (*pos == PSF2_STARTSEQ) {
                    sequence = true;
                    pos++;
                    continue;
                }

                pos += utf8_decode(pos, end - pos, &codepoint);
            } else {
                if (end - pos < 2) return;

                codepoint = pos[0] | pos[1] << 8;
                pos += 2;

                if (codepoint == PSF1_SEPARATOR) break;

                if (codepoint == PSF1_STARTSEQ) {
                    sequence = true;
                    continue;
                }
            }

            if (!sequence)
                add_mapping(psf, codepoint, index);
        }
    }
}

static int psf_open(struct font* font) {
    const u8* data = font->data;
    struct psf_font info = { 0 };
    usize offset;
    bool table, version2 = false;

    if (font->size >= 4 && data[0] == PSF1_MAGIC0 && data[1] == PSF1_MAGIC1) {
        info.length = data[2] & PSF1_MODE512 ? 512 : 256;
        info.char_size = info.height = data[3];
        info.width = 8;
        offset = 4;
        table = data[2] & (PSF1_MODEHASTAB | PSF1_MODESEQ);
    } else if (font->size >= sizeof(struct psf2_header) && *(const u32*)data == PSF2_MAGIC) {
        const struct psf2_header* header = (const struct psf2_header*)data;

        info.length = header->length;
        info.char_size = header->char_size;
        info.height = header->height;
        info.width = header->width;
        offset = header->header_size;
        table = header->flags & PSF2_HAS_TABLE;
        version2 = true;
    } else {
        return -EINVAL;
    }

    if (!info.length || info.length > 65536 || info.width <= 0 || info.width > 128 || info.height <= 0 ||
        info.height > 128 || info.char_size < (u32)(info.width + 7) / 8 * info.height ||
        info.char_size > 65536 || offset > font->size ||
        (u64)info.length * info.char_size > font->size - offset) return -EINVAL;

    struct psf_font* psf = kmalloc(sizeof(*psf));
    if (!psf) return -ENOMEM;

    info.bitmaps = data + offset;
    *psf = info;

    if (table) {
        const u8* start = info.bitmaps + (usize)info.length * info.char_size;

        read_table(psf, start, data + font->size, version2);

        if (psf->map_count) {
            psf->map = kvmalloc(psf->map_count * sizeof(*psf->map));

            if (!psf->map) {
                kfree(psf);
                return -ENOMEM;
            }

            read_table(psf, start, data + font->size, version2);
        }
    }

    font->private_data = psf;
    font->native_size = info.height;

    return 0;
}

static void psf_close(struct font* font) {
    struct psf_font* psf = font->private_data;

    kvfree(psf->map);
    kfree(psf);
}

static void psf_metrics(struct font* font, int size, struct font_metrics* out) {
    (void)size;

    struct psf_font* psf = font->private_data;

    out->descent = psf->height / 5;
    out->ascent = psf->height - out->descent;
    out->advance = psf->width;
}

static int psf_render(struct font* font, u32 codepoint, int size, struct glyph* out) {
    (void)size;

    struct psf_font* psf = font->private_data;
    u32 index = codepoint;

    if (psf->map) {
        u32 i = 0;

        while (i < psf->map_count && psf->map[i].codepoint != codepoint)
            i++;

        if (i == psf->map_count) return -ENOENT;

        index = psf->map[i].index;
    }

    if (index >= psf->length) return -ENOENT;

    const u8* bitmap = psf->bitmaps + (usize)index * psf->char_size;
    int stride = (psf->width + 7) / 8;

    out->width = out->advance = psf->width;
    out->height = psf->height;
    out->left = 0;
    out->top = psf->height - psf->height / 5;
    out->coverage = kzalloc(out->width * out->height);

    if (!out->coverage) return -ENOMEM;

    for (int y = 0; y < out->height; y++) {
        for (int x = 0; x < out->width; x++) {
            if (bitmap[y * stride + x / 8] & (0x80 >> x % 8))
                out->coverage[y * out->width + x] = 255;
        }
    }

    return 0;
}

static struct font_format psf_format = {
    .name = "PSF",
    .open = psf_open,
    .close = psf_close,
    .metrics = psf_metrics,
    .render = psf_render,
};

static int psf_init(void) {
    return font_register_format(&psf_format);
}

subsys_initcall(psf_init);
