#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/string.h>
#include <nucleus/font/font.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>

// TrueType outlines, without hinting. The kernel cannot use floating point
// numbers, so coordinates are integers in units of 1/256 pixel.

#define ONE          256
#define MAX_POINTS   16384
#define MAX_DEPTH    6
#define MAX_PIXELS   1024
#define CURVE_STEPS  8

// Flags of points
#define ON_CURVE   0x01
#define X_SHORT    0x02
#define Y_SHORT    0x04
#define REPEAT     0x08
#define X_SAME     0x10     // or positive, if short
#define Y_SAME     0x20

// Flags of the parts of a compound glyph
#define ARGS_ARE_WORDS  0x0001
#define ARGS_ARE_XY     0x0002
#define HAVE_SCALE      0x0008
#define MORE_COMPONENTS 0x0020
#define HAVE_XY_SCALE   0x0040
#define HAVE_2X2        0x0080

struct table {
    u32 offset, length;
};

struct ttf_font {
    struct table loca, glyf, hmtx, cmap;
    u32 map;                // offset of the chosen part of cmap
    int map_format;
    int glyph_count;
    int metric_count;
    int units;              // per em
    int ascent, descent;    // descent is positive
    bool long_offsets;
};

struct point {
    int x, y;
    bool on_curve;
    bool last;              // of its contour
};

struct outline {
    struct point* points;
    int count;
};

// Files are not trusted: reading outside of the data gives zero

static u32 get8(struct font* font, u64 offset) {
    return offset < font->size ? font->data[offset] : 0;
}

static u32 get16(struct font* font, u64 offset) {
    return get8(font, offset) << 8 | get8(font, offset + 1);
}

static int get_signed(struct font* font, u64 offset) {
    return (i16)get16(font, offset);
}

static u32 get32(struct font* font, u64 offset) {
    return get16(font, offset) << 16 | get16(font, offset + 2);
}

static bool find_table(struct font* font, cstr tag, struct table* out) {
    u32 count = get16(font, 4);

    for (u32 i = 0; i < count; i++) {
        u32 entry = 12 + i * 16;

        if (entry + 16 > font->size) break;

        if (!memcmp(font->data + entry, tag, 4)) {
            out->offset = get32(font, entry + 8);
            out->length = get32(font, entry + 12);
            return out->offset < font->size;
        }
    }

    return false;
}

static void choose_map(struct font* font, struct ttf_font* ttf) {
    u32 count = get16(font, ttf->cmap.offset + 2);

    for (u32 i = 0; i < count && i < 64; i++) {
        u32 entry = ttf->cmap.offset + 4 + i * 8;
        u32 platform = get16(font, entry);
        u32 encoding = get16(font, entry + 2);
        u32 map = ttf->cmap.offset + get32(font, entry + 4);
        int format = get16(font, map);

        if (platform != 0 && !(platform == 3 && (encoding == 1 || encoding == 10))) continue;

        // Format 12 also has the characters above U+FFFF
        if ((format == 4 || format == 12) && format > ttf->map_format) {
            ttf->map = map;
            ttf->map_format = format;
        }
    }
}

static u32 find_glyph(struct font* font, u32 codepoint) {
    struct ttf_font* ttf = font->private_data;

    if (ttf->map_format == 12) {
        u32 low = 0, high = get32(font, ttf->map + 12);

        while (low < high) {
            u32 middle = low + (high - low) / 2;
            u64 group = ttf->map + 16 + (u64)middle * 12;

            if (codepoint < get32(font, group))
                high = middle;
            else if (codepoint > get32(font, group + 4))
                low = middle + 1;
            else
                return get32(font, group + 8) + codepoint - get32(font, group);
        }

        return 0;
    }

    if (codepoint > 0xFFFF) return 0;

    u32 segments = get16(font, ttf->map + 6) / 2;
    u32 ends = ttf->map + 14;
    u32 starts = ends + segments * 2 + 2;
    u32 deltas = starts + segments * 2;
    u32 ranges = deltas + segments * 2;

    for (u32 i = 0; i < segments; i++) {
        if (codepoint > get16(font, ends + i * 2)) continue;

        u32 start = get16(font, starts + i * 2);

        if (codepoint < start) return 0;

        u32 delta = get16(font, deltas + i * 2);
        u32 range = get16(font, ranges + i * 2);

        if (!range) return (codepoint + delta) & 0xFFFF;

        u32 glyph = get16(font, ranges + i * 2 + range + (codepoint - start) * 2);

        return glyph ? (glyph + delta) & 0xFFFF : 0;
    }

    return 0;
}

static int ttf_open(struct font* font) {
    struct table head, maxp, hhea;
    u32 version = get32(font, 0);

    if (version != 0x00010000 && version != 0x74727565) return -EINVAL; // "true"

    struct ttf_font* ttf = kzalloc(sizeof(*ttf));
    if (!ttf) return -ENOMEM;

    if (find_table(font, "head", &head) && find_table(font, "maxp", &maxp) && find_table(font, "hhea", &hhea) &&
        find_table(font, "loca", &ttf->loca) && find_table(font, "glyf", &ttf->glyf) &&
        find_table(font, "hmtx", &ttf->hmtx) && find_table(font, "cmap", &ttf->cmap)) {
        ttf->units = get16(font, head.offset + 18);
        ttf->long_offsets = get16(font, head.offset + 50);
        ttf->glyph_count = get16(font, maxp.offset + 4);
        ttf->ascent = get_signed(font, hhea.offset + 4);
        ttf->descent = -get_signed(font, hhea.offset + 6);
        ttf->metric_count = get16(font, hhea.offset + 34);
        choose_map(font, ttf);
    }

    if (!ttf->map || !ttf->units || !ttf->metric_count || ttf->ascent + ttf->descent <= 0) {
        kfree(ttf);
        return -EINVAL;
    }

    font->private_data = ttf;

    return 0;
}

static void ttf_close(struct font* font) {
    kfree(font->private_data);
}

// Rounds down also for negative numbers
static int floor_div(i64 a, i64 b) {
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static int scale(struct ttf_font* ttf, int value, int size) {
    return floor_div((i64)value * size * ONE, ttf->ascent + ttf->descent);
}

static int glyph_advance(struct font* font, u32 glyph, int size) {
    struct ttf_font* ttf = font->private_data;
    u32 index = glyph < (u32)ttf->metric_count ? glyph : (u32)ttf->metric_count - 1;

    return (scale(ttf, get16(font, ttf->hmtx.offset + index * 4), size) + ONE / 2) / ONE;
}

static void ttf_metrics(struct font* font, int size, struct font_metrics* out) {
    struct ttf_font* ttf = font->private_data;

    out->ascent = (scale(ttf, ttf->ascent, size) + ONE / 2) / ONE;
    out->descent = size - out->ascent;
    out->advance = glyph_advance(font, find_glyph(font, 'M'), size);

    if (out->advance < 1)
        out->advance = 1;
}

static int load_simple(struct font* font, struct outline* out, u32 pos, int contours) {
    int first = out->count;
    int count = get16(font, pos + 10 + (contours - 1) * 2) + 1;
    u32 ends = pos + 10;

    if (count > MAX_POINTS - first) return -EINVAL;

    struct point* points = out->points + first;

    memset(points, 0, count * sizeof(*points));

    for (int i = 0; i < contours; i++) {
        int end = get16(font, ends + i * 2);

        if (end >= count) return -EINVAL;

        points[end].last = true;
    }

    pos = ends + contours * 2;
    pos += 2 + get16(font, pos); // instructions

    int value = 0;

    // The flags are needed twice more, for the x and the y coordinates. They
    // are kept where the coordinates go later.
    for (int i = 0; i < count;) {
        u32 flags = get8(font, pos++);
        int times = flags & REPEAT ? get8(font, pos++) + 1 : 1;

        if (pos > font->size) return -EINVAL;

        while (times-- && i < count)
            points[i++].y = flags;
    }

    for (int i = 0; i < count; i++) {
        int flags = points[i].y;

        if (flags & X_SHORT) {
            int change = get8(font, pos++);
            value += flags & X_SAME ? change : -change;
        } else if (!(flags & X_SAME)) {
            value += get_signed(font, pos);
            pos += 2;
        }

        points[i].x = value;
        points[i].on_curve = flags & ON_CURVE;
    }

    value = 0;

    for (int i = 0; i < count; i++) {
        int flags = points[i].y;

        if (flags & Y_SHORT) {
            int change = get8(font, pos++);
            value += flags & Y_SAME ? change : -change;
        } else if (!(flags & Y_SAME)) {
            value += get_signed(font, pos);
            pos += 2;
        }

        points[i].y = value;
    }

    out->count += count;

    return 0;
}

// Adds the points of a glyph, in font units
static int load_outline(struct font* font, struct outline* out, u32 glyph, int depth) {
    struct ttf_font* ttf = font->private_data;

    if (glyph >= (u32)ttf->glyph_count || depth > MAX_DEPTH) return -EINVAL;

    u32 start, end;

    if (ttf->long_offsets) {
        start = get32(font, ttf->loca.offset + glyph * 4);
        end = get32(font, ttf->loca.offset + glyph * 4 + 4);
    } else {
        start = get16(font, ttf->loca.offset + glyph * 2) * 2;
        end = get16(font, ttf->loca.offset + glyph * 2 + 2) * 2;
    }

    if (start >= end) return 0; // nothing to draw, like a space
    if (end > ttf->glyf.length) return -EINVAL;

    u32 pos = ttf->glyf.offset + start;
    int contours = get_signed(font, pos);

    if (!contours) return 0;
    if (contours > 0) return load_simple(font, out, pos, contours);

    u32 flags;

    pos += 10;

    do {
        int first = out->count;
        int matrix[4] = { 1 << 14, 0, 0, 1 << 14 };
        int dx = 0, dy = 0;

        flags = get16(font, pos);

        int error = load_outline(font, out, get16(font, pos + 2), depth + 1);
        if (error) return error;

        pos += 4;

        // Otherwise the arguments are numbers of points to match, which is rare
        if (flags & ARGS_ARE_XY) {
            dx = flags & ARGS_ARE_WORDS ? get_signed(font, pos) : (i8)get8(font, pos);
            dy = flags & ARGS_ARE_WORDS ? get_signed(font, pos + 2) : (i8)get8(font, pos + 1);
        }

        pos += flags & ARGS_ARE_WORDS ? 4 : 2;

        if (flags & HAVE_SCALE) {
            matrix[0] = matrix[3] = get_signed(font, pos);
            pos += 2;
        } else if (flags & HAVE_XY_SCALE) {
            matrix[0] = get_signed(font, pos);
            matrix[3] = get_signed(font, pos + 2);
            pos += 4;
        } else if (flags & HAVE_2X2) {
            for (int i = 0; i < 4; i++)
                matrix[i] = get_signed(font, pos + i * 2);

            pos += 8;
        }

        for (int i = first; i < out->count; i++) {
            struct point* p = &out->points[i];
            i64 x = p->x, y = p->y;

            p->x = floor_div(x * matrix[0] + y * matrix[2], 1 << 14) + dx;
            p->y = floor_div(x * matrix[1] + y * matrix[3], 1 << 14) + dy;
        }
    } while (flags & MORE_COMPONENTS);

    return 0;
}

// Each edge changes the coverage of everything to its right. A cell notes how
// much of its height edges cross (cover), and how much of that is to the left
// of the edge (area). A sum over the row then gives the exact coverage.
struct cell {
    int cover, area;
};

struct raster {
    struct cell* cells;
    int width, height;
};

static void add_in_row(struct raster* r, int row, int x0, int y0, int x1, int y1) {
    while (y0 != y1) {
        int column = x0 / ONE;

        // On a border, the edge belongs to the side it goes to
        if (x1 < x0 && x0 % ONE == 0)
            column--;

        int border = x1 < x0 ? column * ONE : (column + 1) * ONE;
        int x = x1, y = y1;

        if (x1 < x0 ? x1 < border : x1 > border) {
            x = border;
            y = y0 + (i64)(y1 - y0) * (border - x0) / (x1 - x0);
        }

        if (column >= 0 && column < r->width) {
            struct cell* cell = &r->cells[row * r->width + column];

            cell->cover += y - y0;
            cell->area += (y - y0) * ((x0 - column * ONE) + (x - column * ONE)) / 2;
        }

        if (x == x1) break;

        x0 = x;
        y0 = y;
    }
}

static void add_line(struct raster* r, int x0, int y0, int x1, int y1) {
    while (y0 != y1) {
        int row = y0 / ONE;

        if (y1 < y0 && y0 % ONE == 0)
            row--;

        int border = y1 < y0 ? row * ONE : (row + 1) * ONE;
        int x = x1, y = y1;

        if (y1 < y0 ? y1 < border : y1 > border) {
            y = border;
            x = x0 + (i64)(x1 - x0) * (border - y0) / (y1 - y0);
        }

        if (row >= 0 && row < r->height)
            add_in_row(r, row, x0, y0, x, y);

        x0 = x;
        y0 = y;
    }
}

static void add_curve(struct raster* r, struct point a, struct point control, struct point b) {
    int x = a.x, y = a.y;

    for (int i = 1; i <= CURVE_STEPS; i++) {
        int t = i, s = CURVE_STEPS - i;
        int square = CURVE_STEPS * CURVE_STEPS;
        int nx = ((i64)a.x * s * s + (i64)control.x * 2 * s * t + (i64)b.x * t * t) / square;
        int ny = ((i64)a.y * s * s + (i64)control.y * 2 * s * t + (i64)b.y * t * t) / square;

        add_line(r, x, y, nx, ny);
        x = nx;
        y = ny;
    }
}

static struct point middle(struct point a, struct point b) {
    return (struct point) { (a.x + b.x) / 2, (a.y + b.y) / 2, true, false };
}

static void add_contour(struct raster* r, const struct point* points, int count) {
    if (count < 2) return;

    // A contour can start with a control point
    struct point start = points[0].on_curve ? points[0] :
                         points[count - 1].on_curve ? points[count - 1] : middle(points[0], points[count - 1]);
    struct point pen = start;
    struct point control = { 0 };
    bool have_control = false;

    for (int i = points[0].on_curve ? 1 : 0; i < count; i++) {
        struct point p = points[i];

        if (p.on_curve) {
            if (have_control)
                add_curve(r, pen, control, p);
            else
                add_line(r, pen.x, pen.y, p.x, p.y);

            pen = p;
            have_control = false;
            continue;
        }

        // Between two control points there is an implied point on the curve
        if (have_control) {
            struct point between = middle(control, p);

            add_curve(r, pen, control, between);
            pen = between;
        }

        control = p;
        have_control = true;
    }

    if (have_control)
        add_curve(r, pen, control, start);
    else
        add_line(r, pen.x, pen.y, start.x, start.y);
}

static int draw(struct outline* outline, struct glyph* out) {
    int left = 1 << 30, right = -(1 << 30), bottom = 1 << 30, top = -(1 << 30);

    for (int i = 0; i < outline->count; i++) {
        struct point* p = &outline->points[i];

        left = p->x < left ? p->x : left;
        right = p->x > right ? p->x : right;
        bottom = p->y < bottom ? p->y : bottom;
        top = p->y > top ? p->y : top;
    }

    left = floor_div(left, ONE);
    bottom = floor_div(bottom, ONE);
    right = floor_div(right + ONE - 1, ONE);
    top = floor_div(top + ONE - 1, ONE);

    struct raster r = { NULL, right - left, top - bottom };

    if (r.width <= 0 || r.height <= 0) return 0;
    if (r.width > MAX_PIXELS || r.height > MAX_PIXELS) return -EINVAL;

    usize size = (usize)r.width * r.height;

    r.cells = kvmalloc(size * sizeof(*r.cells));
    out->coverage = kmalloc(size);

    if (!r.cells || !out->coverage) {
        kvfree(r.cells);
        kfree(out->coverage);
        out->coverage = NULL;
        return -ENOMEM;
    }

    memset(r.cells, 0, size * sizeof(*r.cells));

    // From here on y goes down, as on the screen
    for (int i = 0; i < outline->count; i++) {
        outline->points[i].x -= left * ONE;
        outline->points[i].y = top * ONE - outline->points[i].y;
    }

    for (int i = 0, start = 0; i < outline->count; i++) {
        if (outline->points[i].last) {
            add_contour(&r, outline->points + start, i + 1 - start);
            start = i + 1;
        }
    }

    for (int y = 0; y < r.height; y++) {
        int cover = 0;

        for (int x = 0; x < r.width; x++) {
            struct cell* cell = &r.cells[y * r.width + x];

            cover += cell->cover;

            int value = cover * ONE - cell->area;

            if (value < 0)
                value = -value;

            value = value * 255 / (ONE * ONE);
            out->coverage[y * r.width + x] = value > 255 ? 255 : value;
        }
    }

    out->width = r.width;
    out->height = r.height;
    out->left = left;
    out->top = top;
    kvfree(r.cells);

    return 0;
}

static int ttf_render(struct font* font, u32 codepoint, int size, struct glyph* out) {
    struct ttf_font* ttf = font->private_data;
    u32 glyph = find_glyph(font, codepoint);

    if (!glyph) return -ENOENT;

    struct outline outline = { kvmalloc(MAX_POINTS * sizeof(struct point)), 0 };
    if (!outline.points) return -ENOMEM;

    int result = load_outline(font, &outline, glyph, 0);

    if (!result && outline.count) {
        for (int i = 0; i < outline.count; i++) {
            outline.points[i].x = scale(ttf, outline.points[i].x, size);
            outline.points[i].y = scale(ttf, outline.points[i].y, size);
        }

        result = draw(&outline, out);
    }

    out->advance = glyph_advance(font, glyph, size);
    kvfree(outline.points);

    return result == -EINVAL ? -ENOENT : result;
}

static struct font_format ttf_format = {
    .name = "TrueType",
    .open = ttf_open,
    .close = ttf_close,
    .metrics = ttf_metrics,
    .render = ttf_render,
};

static int ttf_init(void) {
    return font_register_format(&ttf_format);
}

subsys_initcall(ttf_init);
