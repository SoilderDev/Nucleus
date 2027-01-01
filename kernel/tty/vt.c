#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/font/font.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/vt.h>
#include <nucleus/video/fb.h>

// Writing to a terminal only changes its cells, which is fast and can happen in
// any context. A thread compares the cells with what is on the screen and draws
// the difference.

#define DEFAULT_COLS 80
#define DEFAULT_ROWS 25
#define FRAME_TICKS  10             // between two updates of the screen
#define BLINK_TIME   500            // ms that a blinking cursor is on, and then off
#define TAB_SIZE     8
#define MAX_VALUE    9999

#define COLOR_RGB    0x1000000
#define DEFAULT_FG   7
#define DEFAULT_BG   0

#define REPLACEMENT  0xFFFD

static const u32 basic_colors[16] = {
    0x000000, 0xAA0000, 0x00AA00, 0xAA5500, 0x0000AA, 0xAA00AA, 0x00AAAA, 0xAAAAAA,
    0x555555, 0xFF5555, 0x55FF55, 0xFFFF55, 0x5555FF, 0xFF55FF, 0x55FFFF, 0xFFFFFF,
};

// VT100 line drawing, for the characters from ` to ~
static const u16 line_drawing[31] = {
    0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514,
    0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0,
    0x2260, 0x00A3, 0x00B7,
};

enum parser_state { NORMAL, ESCAPE, CSI, CSI_IGNORE, CHARSET_G0, CHARSET_G1, SKIP_ONE, STRING, STRING_ESCAPE,
                    LINUX_PALETTE };

spinlock_t vt_lock = SPINLOCK_INIT;
struct vt* vts[VT_MAX];
DECLARE_WAIT_QUEUE_HEAD(vt_switch_wait);
static struct vt* foreground = NULL;
static struct tty_driver vt_driver;

// The display. The mutex protects it from changes while something is drawn.
static struct {
    struct fb_info* fb;
    struct font* font;
    int font_size;
    int cell_width, cell_height, ascent;
    int cols, rows;
    struct vt_cell* shown;          // what the screen looks like
    bool unknown;                   // or not
    const struct glyph* ascii[128]; // can be used without locks
} screen = { .cols = DEFAULT_COLS, .rows = DEFAULT_ROWS };

static mutex_t screen_mutex = MUTEX_INIT;
static struct task_struct* vt_thread = NULL;
static struct timer_list frame_timer;
static bool dirty = false;
static u64 next_blink = 0;         // in ticks, protected by vt_lock
static u32 pending_work = 0;
static int pending_switch = -1;

static u64 vt_lock_acquire(void) {
    if (panic_in_progress)
        lock_release(&vt_lock);

    return lock_acquire_irqsave(&vt_lock);
}

void vt_mark_dirty(void) {
    __atomic_store_n(&dirty, true, __ATOMIC_RELEASE);
}

void vt_mark_unknown(void) {
    __atomic_store_n(&screen.unknown, true, __ATOMIC_RELEASE);
    vt_mark_dirty();
}

void vt_run_later(u32 work) {
    __atomic_or_fetch(&pending_work, work, __ATOMIC_ACQ_REL);
    vt_mark_dirty();
}

void vt_request_switch(int number) {
    __atomic_store_n(&pending_switch, number, __ATOMIC_RELEASE);
    vt_mark_dirty();
}

struct vt* vt_foreground(void) {
    return __atomic_load_n(&foreground, __ATOMIC_ACQUIRE);
}

struct tty_struct* vt_foreground_tty(void) {
    struct vt* vt = vt_foreground();

    return vt ? vt->tty : NULL;
}

bool vt_get_cell_size(int* width, int* height) {
    *width = screen.cell_width;
    *height = screen.cell_height;

    return screen.fb;
}

// Cells

static u32 color_value(i32 color) {
    static const u8 levels[6] = { 0, 95, 135, 175, 215, 255 };

    if (color & COLOR_RGB) return color & 0xFFFFFF;
    if (color < 16) return basic_colors[color];

    if (color < 232) {
        color -= 16;
        return levels[color / 36] << 16 | levels[color / 6 % 6] << 8 | levels[color % 6];
    }

    return (8 + (color - 232) * 10) * 0x010101;
}

static void update_attributes(struct vt* vt) {
    struct vt_attributes* attr = &vt->attr;
    i32 fg = attr->fg < 0 ? DEFAULT_FG : attr->fg;
    i32 bg = attr->bg < 0 ? DEFAULT_BG : attr->bg;

    if (attr->bold && fg < 8)
        fg += 8;

    vt->fg = color_value(fg);
    vt->bg = color_value(bg);
    vt->flags = attr->underline ? CELL_UNDERLINE : 0;

    if (attr->dim)
        vt->fg = vt->fg >> 1 & 0x7F7F7F;

    if (attr->reverse != vt->reverse_screen) {
        u32 swap = vt->fg;

        vt->fg = vt->bg;
        vt->bg = swap;
    }
}

static struct vt_cell blank(struct vt* vt) {
    return (struct vt_cell) { ' ', vt->fg, vt->bg, 0 };
}

static void clear_cells(struct vt* vt, int y, int from, int to) {
    struct vt_cell cell = blank(vt);

    for (int x = from; x < to; x++)
        vt->lines[y][x] = cell;
}

// Moves the lines of a region and clears the ones that become free
static void scroll(struct vt* vt, int top, int bottom, int count, bool up) {
    int height = bottom - top;

    if (count > height)
        count = height;

    for (int i = 0; i < count; i++) {
        struct vt_cell* line = vt->lines[up ? top : bottom - 1];

        if (up) {
            memmove(&vt->lines[top], &vt->lines[top + 1], (height - 1) * sizeof(*vt->lines));
            vt->lines[bottom - 1] = line;
            clear_cells(vt, bottom - 1, 0, vt->cols);
        } else {
            memmove(&vt->lines[top + 1], &vt->lines[top], (height - 1) * sizeof(*vt->lines));
            vt->lines[top] = line;
            clear_cells(vt, top, 0, vt->cols);
        }
    }
}

static int clamp(int value, int low, int high) {
    return value < low ? low : value > high ? high : value;
}

static void move_to(struct vt* vt, int x, int y) {
    int top = vt->origin ? vt->top : 0;
    int bottom = vt->origin ? vt->bottom : vt->rows;

    vt->x = clamp(x, 0, vt->cols - 1);
    vt->y = clamp(y, top, bottom - 1);
    vt->wrap = false;
}

static void line_feed(struct vt* vt) {
    if (vt->y == vt->bottom - 1)
        scroll(vt, vt->top, vt->bottom, 1, true);
    else if (vt->y < vt->rows - 1)
        vt->y++;

    vt->wrap = false;
}

static void reverse_line_feed(struct vt* vt) {
    if (vt->y == vt->top)
        scroll(vt, vt->top, vt->bottom, 1, false);
    else if (vt->y > 0)
        vt->y--;

    vt->wrap = false;
}

static void insert_cells(struct vt* vt, int count) {
    struct vt_cell* line = vt->lines[vt->y];

    count = clamp(count, 0, vt->cols - vt->x);
    memmove(line + vt->x + count, line + vt->x, (vt->cols - vt->x - count) * sizeof(*line));
    clear_cells(vt, vt->y, vt->x, vt->x + count);
}

static void delete_cells(struct vt* vt, int count) {
    struct vt_cell* line = vt->lines[vt->y];

    count = clamp(count, 0, vt->cols - vt->x);
    memmove(line + vt->x, line + vt->x + count, (vt->cols - vt->x - count) * sizeof(*line));
    clear_cells(vt, vt->y, vt->cols - count, vt->cols);
}

static void put_char(struct vt* vt, u32 ch) {
    if (vt->attr.charsets[vt->attr.charset] == '0' && ch >= '`' && ch <= '~')
        ch = line_drawing[ch - '`'];

    // Marks that belong to the character before
    if ((ch >= 0x300 && ch < 0x370) || (ch >= 0x200B && ch <= 0x200F) || ch == 0xFEFF || ch == 0xFE0F) return;

    if (vt->wrap) {
        vt->x = 0;
        line_feed(vt);
    }

    if (vt->insert)
        insert_cells(vt, 1);

    vt->lines[vt->y][vt->x] = (struct vt_cell) { ch, vt->fg, vt->bg, vt->flags };
    vt->last_char = ch;

    if (vt->x < vt->cols - 1)
        vt->x++;
    else
        vt->wrap = vt->autowrap;
}

static void save_cursor(struct vt* vt) {
    vt->saved_x = vt->x;
    vt->saved_y = vt->y;
    vt->saved_attr = vt->attr;
}

static void restore_cursor(struct vt* vt) {
    vt->x = clamp(vt->saved_x, 0, vt->cols - 1);
    vt->y = clamp(vt->saved_y, 0, vt->rows - 1);
    vt->wrap = false;
    vt->attr = vt->saved_attr;
    update_attributes(vt);
}

static void default_tabs(struct vt* vt) {
    for (int i = 0; i < VT_MAX_COLS / 64; i++)
        vt->tabs[i] = 0x0101010101010101ULL;
}

// Starts the blinking again with a cursor that is on, so that one can follow it while
// something is written. The caller holds the lock.
static void restart_blink(struct vt* vt) {
    vt->cursor_visible_blink = true;

    if (vt == foreground)
        next_blink = timer_ticks() + BLINK_TIME * TIMER_HZ / 1000;
}

// Everything that ESC c resets. The caller holds the lock.
static void reset_state(struct vt* vt) {
    vt->attr = (struct vt_attributes) { .fg = -1, .bg = -1, .charsets = { 'B', 'B' } };
    vt->autowrap = vt->cursor_visible = vt->cursor_blink = vt->cursor_visible_blink = true;
    vt->origin = vt->insert = vt->newline = vt->reverse_screen = false;
    vt->app_cursor = vt->app_keypad = false;
    vt->top = 0;
    vt->bottom = vt->rows;
    vt->state = NORMAL;
    vt->utf8_left = 0;
    default_tabs(vt);
    update_attributes(vt);
    move_to(vt, 0, 0);
    save_cursor(vt);

    for (int y = 0; y < vt->rows; y++)
        clear_cells(vt, y, 0, vt->cols);
}

void vt_reset(struct vt* vt) {
    u64 flags = vt_lock_acquire();

    vt->mode = (struct vt_mode) { .mode = VT_AUTO };
    vt->mode_pid = 0;
    vt->next = -1;
    vt->kd_mode = KD_TEXT;
    keyboard_init_vt(vt);
    lock_release_irqrestore(&vt_lock, flags);
}

// Escape codes

static int param(struct vt* vt, int index, int missing) {
    return index < vt->param_count && vt->params[index] ? (int)vt->params[index] : missing;
}

static void reply(struct vt* vt, cstr fmt, ...) {
    char text[32];
    va_list args;

    va_start(args, fmt);
    int length = kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    if (vt->tty)
        tty_reply(vt->tty, text, length);
}

static void erase_display(struct vt* vt, int what) {
    if (what == 0) {
        clear_cells(vt, vt->y, vt->x, vt->cols);

        for (int y = vt->y + 1; y < vt->rows; y++)
            clear_cells(vt, y, 0, vt->cols);
    } else if (what == 1) {
        for (int y = 0; y < vt->y; y++)
            clear_cells(vt, y, 0, vt->cols);

        clear_cells(vt, vt->y, 0, vt->x + 1);
    } else if (what <= 3) {
        for (int y = 0; y < vt->rows; y++)
            clear_cells(vt, y, 0, vt->cols);
    }

    vt->wrap = false;
}

static void erase_line(struct vt* vt, int what) {
    if (what <= 2)
        clear_cells(vt, vt->y, what ? 0 : vt->x, what == 1 ? vt->x + 1 : vt->cols);

    vt->wrap = false;
}

// 38 and 48 are followed by 5;N for a numbered color or by 2;R;G;B
static i32 extended_color(struct vt* vt, int* at, i32 old) {
    int kind = *at + 1 < vt->param_count ? (int)vt->params[*at + 1] : 0;

    if (kind == 5 && *at + 2 < vt->param_count) {
        *at += 2;
        return vt->params[*at] & 255;
    }

    if (kind == 2 && *at + 4 < vt->param_count) {
        u32* p = &vt->params[*at + 2];

        *at += 4;
        return COLOR_RGB | (p[0] & 255) << 16 | (p[1] & 255) << 8 | (p[2] & 255);
    }

    *at = vt->param_count;

    return old;
}

static void set_attributes(struct vt* vt) {
    struct vt_attributes* attr = &vt->attr;

    if (!vt->param_count)
        vt->params[vt->param_count++] = 0;

    for (int i = 0; i < vt->param_count; i++) {
        int p = vt->params[i];

        switch (p) {
        case 0:
            attr->fg = attr->bg = -1;
            attr->bold = attr->dim = attr->underline = attr->reverse = false;
            break;
        case 1: attr->bold = true; attr->dim = false; break;
        case 2: attr->dim = true; attr->bold = false; break;
        case 4: case 21: attr->underline = true; break;
        case 7: attr->reverse = true; break;
        case 22: attr->bold = attr->dim = false; break;
        case 24: attr->underline = false; break;
        case 27: attr->reverse = false; break;
        case 38: attr->fg = extended_color(vt, &i, attr->fg); break;
        case 39: attr->fg = -1; break;
        case 48: attr->bg = extended_color(vt, &i, attr->bg); break;
        case 49: attr->bg = -1; break;
        default:
            if (p >= 30 && p <= 37) attr->fg = p - 30;
            else if (p >= 40 && p <= 47) attr->bg = p - 40;
            else if (p >= 90 && p <= 97) attr->fg = p - 90 + 8;
            else if (p >= 100 && p <= 107) attr->bg = p - 100 + 8;
            break;
        }
    }

    update_attributes(vt);
}

static void set_reverse_screen(struct vt* vt, bool on) {
    if (vt->reverse_screen == on) return;

    vt->reverse_screen = on;
    update_attributes(vt);

    for (int y = 0; y < vt->rows; y++) {
        for (int x = 0; x < vt->cols; x++) {
            struct vt_cell* cell = &vt->lines[y][x];
            u32 swap = cell->fg;

            cell->fg = cell->bg;
            cell->bg = swap;
        }
    }
}

static void set_mode(struct vt* vt, bool on) {
    for (int i = 0; i < vt->param_count; i++) {
        int p = vt->params[i];

        if (vt->private_mark == '?') {
            switch (p) {
            case 1: vt->app_cursor = on; break;
            case 5: set_reverse_screen(vt, on); break;
            case 6:
                vt->origin = on;
                move_to(vt, 0, on ? vt->top : 0);
                break;
            case 7: vt->autowrap = on; break;
            case 12: vt->cursor_blink = on; break;
            case 25: vt->cursor_visible = on; break;
            }
        } else if (!vt->private_mark) {
            switch (p) {
            case 4: vt->insert = on; break;
            case 20: vt->newline = on; break;
            }
        }
    }
}

static void set_scroll_region(struct vt* vt) {
    int top = param(vt, 0, 1);
    int bottom = param(vt, 1, vt->rows);

    if (top >= bottom || bottom > vt->rows) return;

    vt->top = top - 1;
    vt->bottom = bottom;
    move_to(vt, 0, vt->origin ? vt->top : 0);
}

static void clear_tabs(struct vt* vt) {
    int what = param(vt, 0, 0);

    if (what == 0)
        vt->tabs[vt->x / 64] &= ~(1ULL << (vt->x % 64));
    else if (what == 3)
        memset(vt->tabs, 0, sizeof(vt->tabs));
}

static void run_csi(struct vt* vt, u8 c) {
    int n = param(vt, 0, 1);
    int origin = vt->origin ? vt->top : 0;

    if (c == 'h' || c == 'l') {
        set_mode(vt, c == 'h');
        return;
    }

    if (c == 'n' && !vt->private_mark) {
        if (param(vt, 0, 0) == 5)
            reply(vt, "\033[0n");
        else if (param(vt, 0, 0) == 6)
            reply(vt, "\033[%d;%dR", vt->y - origin + 1, vt->x + 1);
        return;
    }

    if (vt->private_mark) return;

    switch (c) {
    case '@': insert_cells(vt, n); break;
    case 'A': move_to(vt, vt->x, vt->y >= vt->top && vt->y - n < vt->top ? vt->top : vt->y - n); break;
    case 'B': case 'e':
        move_to(vt, vt->x, vt->y < vt->bottom && vt->y + n >= vt->bottom ? vt->bottom - 1 : vt->y + n);
        break;
    case 'C': case 'a': move_to(vt, vt->x + n, vt->y); break;
    case 'D': move_to(vt, vt->x - n, vt->y); break;
    case 'E': move_to(vt, 0, vt->y + n); break;
    case 'F': move_to(vt, 0, vt->y - n); break;
    case 'G': case '`': move_to(vt, n - 1, vt->y); break;
    case 'd': move_to(vt, vt->x, origin + n - 1); break;
    case 'H': case 'f': move_to(vt, param(vt, 1, 1) - 1, origin + n - 1); break;
    case 'J': erase_display(vt, param(vt, 0, 0)); break;
    case 'K': erase_line(vt, param(vt, 0, 0)); break;
    case 'L': case 'M':
        if (vt->y >= vt->top && vt->y < vt->bottom)
            scroll(vt, vt->y, vt->bottom, n, c == 'M');
        break;
    case 'P': delete_cells(vt, n); break;
    case 'S': case 'T': scroll(vt, vt->top, vt->bottom, n, c == 'S'); break;
    case 'X': clear_cells(vt, vt->y, vt->x, clamp(vt->x + n, 0, vt->cols)); break;
    case 'b':
        for (int i = 0; i < n && i < vt->cols * vt->rows && vt->last_char; i++)
            put_char(vt, vt->last_char);
        break;
    case 'c':
        if (!param(vt, 0, 0))
            reply(vt, "\033[?6c");
        break;
    case 'g': clear_tabs(vt); break;
    case 'm': set_attributes(vt); break;
    case 'r': set_scroll_region(vt); break;
    case 's': save_cursor(vt); break;
    case 'u': restore_cursor(vt); break;
    }
}

static void run_escape(struct vt* vt, u8 c) {
    vt->state = NORMAL;

    switch (c) {
    case '[':
        vt->state = CSI;
        vt->param_count = 0;
        vt->private_mark = 0;
        memset(vt->params, 0, sizeof(vt->params));
        break;
    case ']': vt->state = STRING; vt->param_count = 0; break;
    case 'P': case '_': case '^': case 'X': vt->state = STRING; vt->param_count = 1; break;
    case '(': vt->state = CHARSET_G0; break;
    case ')': vt->state = CHARSET_G1; break;
    case '%': case ' ': case '*': case '+': vt->state = SKIP_ONE; break;
    case '#': vt->state = SKIP_ONE; break;
    case '7': save_cursor(vt); break;
    case '8': restore_cursor(vt); break;
    case 'D': line_feed(vt); break;
    case 'E': vt->x = 0; line_feed(vt); break;
    case 'H': vt->tabs[vt->x / 64] |= 1ULL << (vt->x % 64); break;
    case 'M': reverse_line_feed(vt); break;
    case 'Z': reply(vt, "\033[?6c"); break;
    case 'c': reset_state(vt); break;
    case '=': vt->app_keypad = true; break;
    case '>': vt->app_keypad = false; break;
    }
}

static void next_tab(struct vt* vt) {
    do {
        if (vt->x >= vt->cols - 1) break;

        vt->x++;
    } while (!(vt->tabs[vt->x / 64] >> (vt->x % 64) & 1));

    vt->wrap = false;
}

// Control characters work even inside of escape codes
static bool run_control(struct vt* vt, u8 c) {
    switch (c) {
    case '\b':
        if (vt->wrap)
            vt->wrap = false;
        else if (vt->x)
            vt->x--;
        return true;
    case '\t': next_tab(vt); return true;
    case '\n': case '\v': case '\f':
        line_feed(vt);

        if (vt->newline)
            vt->x = 0;
        return true;
    case '\r': vt->x = 0; vt->wrap = false; return true;
    case 14: vt->attr.charset = 1; return true;
    case 15: vt->attr.charset = 0; return true;
    case 24: case 26: vt->state = NORMAL; return true;
    case 27: vt->state = ESCAPE; vt->utf8_left = 0; return true;
    default: return c < 32 || c == 127;
    }
}

static void add_param(struct vt* vt, u8 c) {
    if (c == ';' || c == ':') {
        if (!vt->param_count)
            vt->param_count = 1;
        if (vt->param_count < 16)
            vt->param_count++;
        return;
    }

    if (!vt->param_count)
        vt->param_count = 1;

    u32* value = &vt->params[vt->param_count - 1];

    if (*value < MAX_VALUE)
        *value = *value * 10 + (c - '0');
}

static void decode_utf8(struct vt* vt, u8 c) {
    if (vt->utf8_left && (c & 0xC0) == 0x80) {
        vt->utf8_value = vt->utf8_value << 6 | (c & 0x3F);

        if (!--vt->utf8_left) {
            u32 ch = vt->utf8_value;
            bool valid = ch >= vt->utf8_lowest && ch <= 0x10FFFF && (ch < 0xD800 || ch > 0xDFFF);

            put_char(vt, valid ? ch : REPLACEMENT);
        }
        return;
    }

    if (vt->utf8_left)
        put_char(vt, REPLACEMENT); // cut off by the next character

    vt->utf8_left = 0;

    if (c < 0x80) {
        put_char(vt, c);
    } else if (c >= 0xC2 && c < 0xF5) {
        vt->utf8_left = c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        vt->utf8_value = c & (0x3F >> vt->utf8_left);
        vt->utf8_lowest = c < 0xE0 ? 0x80 : c < 0xF0 ? 0x800 : 0x10000;
    } else {
        put_char(vt, REPLACEMENT);
    }
}

static void process_byte(struct vt* vt, u8 c) {
    if (vt->state == STRING || vt->state == STRING_ESCAPE) {
        // Titles and the like, up to BEL or ESC \. The palette codes of Linux
        // have no end mark: ] R, and ] P with 7 digits.
        if (vt->state == STRING && !vt->param_count++ && (c == 'P' || c == 'R')) {
            vt->state = c == 'P' ? LINUX_PALETTE : NORMAL;
            vt->param_count = 7;
        } else if (vt->state == STRING_ESCAPE || c == 7 || c == 24 || c == 26) {
            vt->state = NORMAL;
        } else if (c == 27) {
            vt->state = STRING_ESCAPE;
        }

        // Do not count for ever
        if (vt->param_count > 1 && vt->state != LINUX_PALETTE)
            vt->param_count = 1;
        return;
    }

    if ((c < 32 || c == 127) && run_control(vt, c)) return;

    switch (vt->state) {
    case NORMAL:
        decode_utf8(vt, c);
        break;
    case ESCAPE:
        run_escape(vt, c);
        break;
    case CSI:
        if ((c >= '0' && c <= '9') || c == ';' || c == ':') {
            add_param(vt, c);
        } else if (c >= '<' && c <= '?') {
            vt->private_mark = c;
        } else if (c == '[') {
            vt->state = SKIP_ONE;   // function keys echo as ESC [ [ A
        } else if (c >= ' ' && c <= '/') {
            vt->state = CSI_IGNORE;
        } else {
            vt->state = NORMAL;
            run_csi(vt, c);
        }
        break;
    case CSI_IGNORE:
        if (c >= '@')
            vt->state = NORMAL;
        break;
    case CHARSET_G0:
    case CHARSET_G1:
        vt->attr.charsets[vt->state == CHARSET_G1] = c;
        vt->state = NORMAL;
        break;
    case LINUX_PALETTE:
        if (!--vt->param_count)
            vt->state = NORMAL;
        break;
    default:
        vt->state = NORMAL;
        break;
    }
}

static usize vt_write(struct tty_struct* tty, const u8* buf, usize count) {
    u64 flags = vt_lock_acquire();
    struct vt* vt = tty->driver_data;

    for (usize i = 0; vt && i < count; i++)
        process_byte(vt, buf[i]);

    if (vt)
        restart_blink(vt);

    lock_release_irqrestore(&vt_lock, flags);
    vt_mark_dirty();

    return count;
}

static void console_write(struct console* con, cstr text, usize length) {
    (void)con;

    u64 flags = vt_lock_acquire();
    struct vt* vt = foreground;

    // In the default color, whatever the program there uses
    if (vt && vt->kd_mode == KD_TEXT) {
        struct vt_attributes attr = vt->attr;
        int state = vt->state;

        vt->attr = (struct vt_attributes) { .fg = -1, .bg = -1, .charsets = { 'B', 'B' } };
        vt->state = NORMAL;
        update_attributes(vt);

        for (usize i = 0; i < length; i++) {
            if (text[i] == '\n')
                process_byte(vt, '\r');

            process_byte(vt, text[i]);
        }

        vt->attr = attr;
        vt->state = state;
        update_attributes(vt);
        restart_blink(vt);
    }

    lock_release_irqrestore(&vt_lock, flags);
    vt_mark_dirty();
}

// Terminals

static bool alloc_cells(int cols, int rows, struct vt_cell** cells, struct vt_cell*** lines) {
    *cells = kvmalloc((usize)cols * rows * sizeof(**cells));
    *lines = kvmalloc(rows * sizeof(**lines));

    if (!*cells || !*lines) {
        kvfree(*cells);
        kvfree(*lines);
        return false;
    }

    for (int y = 0; y < rows; y++)
        (*lines)[y] = *cells + (usize)y * cols;

    return true;
}

struct vt* vt_get(int number) {
    static mutex_t create_mutex = MUTEX_INIT;

    if (number < 0 || number >= VT_MAX) return NULL;

    mutex_lock(&create_mutex);

    struct vt* vt = vts[number];

    if (!vt && (vt = kzalloc(sizeof(*vt)))) {
        vt->number = number;
        vt->cols = screen.cols;
        vt->rows = screen.rows;

        if (alloc_cells(vt->cols, vt->rows, &vt->cells, &vt->lines)) {
            reset_state(vt);
            vt_reset(vt);
            vt->num_lock = false;
            vt->led_override = -1;

            if (!vt_driver.ttys[number])
                vt_driver.ttys[number] = tty_alloc(&vt_driver, number);

            vt->tty = vt_driver.ttys[number];
        }

        if (vt->tty) {
            vt->tty->driver_data = vt;
            vt->tty->winsize = (struct winsize) { vt->rows, vt->cols, 0, 0 };
            __atomic_store_n(&vts[number], vt, __ATOMIC_RELEASE);
        } else {
            kvfree(vt->cells);
            kvfree(vt->lines);
            kfree(vt);
            vt = NULL;
        }
    }

    mutex_unlock(&create_mutex);

    return vt;
}

int vt_deallocate(int number) {
    mutex_lock(&tty_mutex);

    u64 flags = vt_lock_acquire();
    struct vt* vt = vts[number];
    int result = vt && (vt == foreground || vt->tty->open_count || pending_switch == number) ? -EBUSY : 0;

    if (!result && vt) {
        vts[number] = NULL;
        vt->tty->driver_data = NULL;
    }

    lock_release_irqrestore(&vt_lock, flags);
    mutex_unlock(&tty_mutex);

    if (!result && vt) {
        kvfree(vt->cells);
        kvfree(vt->lines);
        kfree(vt);
    }

    return result;
}

static int vt_open(struct tty_struct* tty) {
    return vt_get(tty->index) ? 0 : -ENOMEM;
}

static usize vt_write_room(struct tty_struct* tty) {
    (void)tty;

    return TTY_BUFFER_SIZE;
}

static const struct tty_operations vt_ops = {
    .open = vt_open,
    .write = vt_write,
    .write_room = vt_write_room,
    .ioctl = vt_ioctl,
};

static struct tty_driver vt_driver = {
    .name = "tty",
    .driver_name = "/dev/tty",
    .major = TTY_MAJOR,
    .first_minor = 1,
    .count = VT_MAX,
    .name_base = 1,
    .reset_termios = true,
    .ops = &vt_ops,
};

// Keeps the bottom of the screen, where the cursor is
static void resize(struct vt* vt, int cols, int rows) {
    struct vt_cell* cells;
    struct vt_cell** lines;

    if ((vt->cols == cols && vt->rows == rows) || !alloc_cells(cols, rows, &cells, &lines)) return;

    u64 flags = vt_lock_acquire();
    struct vt_cell* old_cells = vt->cells;
    struct vt_cell** old_lines = vt->lines;
    int skip = vt->y >= rows ? vt->y - rows + 1 : 0;

    for (int y = 0; y < rows; y++) {
        for (int x = 0; x < cols; x++)
            lines[y][x] = y + skip < vt->rows && x < vt->cols ? old_lines[y + skip][x] : blank(vt);
    }

    vt->cells = cells;
    vt->lines = lines;
    vt->cols = cols;
    vt->rows = rows;
    vt->top = 0;
    vt->bottom = rows;
    vt->origin = false;
    move_to(vt, vt->x, vt->y - skip);
    lock_release_irqrestore(&vt_lock, flags);

    kvfree(old_cells);
    kvfree(old_lines);

    struct winsize size = { rows, cols, 0, 0 };

    tty_set_winsize(vt->tty, &size);
}

// Display

static void draw_cell(int x, int y, const struct vt_cell* cell) {
    const struct glyph* glyph = cell->ch < 128 ? screen.ascii[cell->ch] : NULL;
    u32 fg = cell->fg, bg = cell->bg;
    int left = x * screen.cell_width, top = y * screen.cell_height;

    if (cell->flags & CELL_CURSOR) {
        fg = cell->bg;
        bg = cell->fg;

        // Always visible
        if (fg == bg) {
            fg = basic_colors[0];
            bg = basic_colors[7];
        }
    }

    if (!glyph && cell->ch != ' ' && !panic_in_progress)
        glyph = font_glyph(screen.font, cell->ch, screen.font_size);

    fb_draw_glyph(screen.fb, left, top, screen.cell_width, screen.cell_height, glyph, screen.ascent, fg, bg);

    if (cell->flags & CELL_UNDERLINE) {
        int thickness = screen.cell_height / 16 + 1;
        int line = screen.ascent + 1 + thickness <= screen.cell_height ? screen.ascent + 1
                                                                       : screen.cell_height - thickness;

        fb_fill_rect(screen.fb, left, top + line, screen.cell_width, thickness, fg);
    }
}

static bool same_cell(const struct vt_cell* a, const struct vt_cell* b) {
    return a->ch == b->ch && a->fg == b->fg && a->bg == b->bg && a->flags == b->flags;
}

// The caller holds the mutex, or the kernel has panicked
static void redraw(void) {
    static struct vt_cell row[VT_MAX_COLS];

    if (!screen.fb || !screen.shown) return;

    bool all = __atomic_exchange_n(&screen.unknown, false, __ATOMIC_ACQ_REL);

    for (int y = 0; y < screen.rows; y++) {
        u64 flags = vt_lock_acquire();
        struct vt* vt = foreground;
        bool usable = vt && vt->kd_mode == KD_TEXT && vt->cols == screen.cols && vt->rows == screen.rows;

        if (usable) {
            memcpy(row, vt->lines[y], vt->cols * sizeof(*row));

            if (vt->cursor_visible && vt->cursor_visible_blink && vt->y == y)
                row[vt->x].flags |= CELL_CURSOR;
        }

        lock_release_irqrestore(&vt_lock, flags);

        if (!usable) {
            if (all)
                vt_mark_unknown(); // the next one has to do it
            return;
        }

        struct vt_cell* shown = screen.shown + (usize)y * screen.cols;

        for (int x = 0; x < screen.cols; x++) {
            if (all || !same_cell(&row[x], &shown[x])) {
                shown[x] = row[x];
                draw_cell(x, y, &row[x]);
            }
        }
    }

    if (all) {
        // The rest at the edges
        int width = screen.cols * screen.cell_width, height = screen.rows * screen.cell_height;

        fb_fill_rect(screen.fb, width, 0, screen.fb->var.xres - width, screen.fb->var.yres, 0);
        fb_fill_rect(screen.fb, 0, height, screen.fb->var.xres, screen.fb->var.yres - height, 0);
    }
}

static void console_flush(struct console* con) {
    (void)con;

    if (foreground) {
        foreground->kd_mode = KD_TEXT;
        foreground->cursor_visible_blink = true;
    }

    redraw();

    if (screen.fb && screen.fb->ops && screen.fb->ops->panic_flush)
        screen.fb->ops->panic_flush(screen.fb);
}

static struct tty_struct* console_device(struct console* con) {
    (void)con;

    return vt_foreground_tty();
}

static struct console vt_console = {
    .name = "tty0",
    .driver = &vt_driver,
    .write = console_write,
    .flush = console_flush,
    .device = console_device,
};

static int choose_font_size(int height) {
    char text[8];
    int size = 0;

    if (cmdline_get("fontsize", text, sizeof(text)) > 0) {
        for (const char* c = text; *c >= '0' && *c <= '9'; c++)
            size = size * 10 + (*c - '0');
    }

    if (size < 6 || size > 200)
        size = height / 40 < 14 ? 14 : height / 40;

    return size;
}

// Measures the screen. The caller holds the mutex.
static bool set_up_screen(void) {
    struct fb_info* fb = screen.fb;
    struct font_metrics metrics;

    if (!screen.font)
        screen.font = font_default();
    if (!screen.font) return false;

    screen.font_size = choose_font_size(fb->var.yres);
    font_metrics(screen.font, screen.font_size, &metrics);
    screen.cell_width = metrics.advance;
    screen.cell_height = metrics.ascent + metrics.descent;
    screen.ascent = metrics.ascent;

    for (u32 ch = '!'; ch < 127; ch++)
        screen.ascii[ch] = font_glyph(screen.font, ch, screen.font_size);

    int cols = clamp(fb->var.xres / screen.cell_width, 1, VT_MAX_COLS);
    int rows = clamp(fb->var.yres / screen.cell_height, 1, VT_MAX_COLS);
    struct vt_cell* shown = kvzalloc((usize)cols * rows * sizeof(*shown));

    if (!shown) return false;

    kvfree(screen.shown);
    screen.shown = shown;
    screen.cols = cols;
    screen.rows = rows;

    for (int i = 0; i < VT_MAX; i++) {
        if (vts[i])
            resize(vts[i], cols, rows);
    }

    vt_mark_unknown();

    return true;
}

static void fb_added(struct fb_info* info) {
    bool first = false;

    mutex_lock(&screen_mutex);

    if (!screen.fb) {
        screen.fb = info;

        if (!set_up_screen()) {
            pr_err("vt: no font, or no memory for the console\n");
            screen.fb = NULL;
        }

        if (screen.fb)
            pr_info("vt: %s shows %d columns and %d rows, cells of %dx%d pixels\n", info->fix.id, screen.cols,
                    screen.rows, screen.cell_width, screen.cell_height);

        first = screen.fb && !vt_console.driver->ttys[0] && !foreground;
    }

    mutex_unlock(&screen_mutex);

    // The console exists since there is something to show it on
    if (first) {
        foreground = vt_get(0);

        if (foreground)
            register_console(&vt_console);
    }
}

static void fb_removed(struct fb_info* info) {
    mutex_lock(&screen_mutex);

    if (screen.fb == info)
        screen.fb = NULL;

    mutex_unlock(&screen_mutex);
}

static void fb_mode_changed(struct fb_info* info) {
    mutex_lock(&screen_mutex);

    if (screen.fb == info && !set_up_screen())
        screen.fb = NULL;

    mutex_unlock(&screen_mutex);
}

static struct fb_client fb_client = {
    .added = fb_added,
    .removed = fb_removed,
    .mode_changed = fb_mode_changed,
};

// Switching

static bool send_vt_signal(struct vt* vt, int sig) {
    struct task_struct* task = find_get_task(vt->mode_pid);

    if (!task) return false;

    siginfo_t info = { .si_signo = sig, .si_code = SI_KERNEL };
    u64 flags = lock_acquire_irqsave(&tasklist_lock);

    if (sig)
        send_sig_info(sig, &info, task, true);

    lock_release_irqrestore(&tasklist_lock, flags);
    put_task_struct(task);

    return true;
}

void vt_finish_switch(int number) {
    struct vt* vt = vt_get(number);
    if (!vt) return;

    u64 flags = vt_lock_acquire();
    struct vt* old = foreground;

    foreground = vt;
    restart_blink(vt);

    if (old)
        old->next = -1;

    lock_release_irqrestore(&vt_lock, flags);

    // A program that has died does not control it any more
    if (vt->mode.mode == VT_PROCESS && !send_vt_signal(vt, vt->mode.acqsig))
        vt_reset(vt);

    vt_mark_unknown();
    vt_run_later(VT_WORK_LEDS);
    wake_up_all(&vt_switch_wait);
    tty_foreground_changed();
}

static void switch_to(int number) {
    struct vt* old = foreground;

    if (number < 0 || number >= VT_MAX || !old || old->number == number) return;

    if (old->mode.mode == VT_PROCESS) {
        old->next = number;

        if (send_vt_signal(old, old->mode.relsig)) return; // it answers with VT_RELDISP

        vt_reset(old);
    }

    // Graphics without anybody to ask: stay
    if (old->kd_mode == KD_GRAPHICS) return;

    vt_finish_switch(number);
}

static void blink(void) {
    u64 flags = vt_lock_acquire();
    struct vt* vt = foreground;

    if (vt && vt->kd_mode == KD_TEXT && vt->cursor_visible && vt->cursor_blink && timer_ticks() >= next_blink) {
        next_blink = timer_ticks() + BLINK_TIME * TIMER_HZ / 1000;
        vt->cursor_visible_blink = !vt->cursor_visible_blink;
        vt_mark_dirty();
    }

    lock_release_irqrestore(&vt_lock, flags);
}

static void frame(struct timer_list* timer) {
    blink();

    if (__atomic_load_n(&dirty, __ATOMIC_ACQUIRE))
        wake_up_process(vt_thread);

    mod_timer(timer, timer_ticks() + FRAME_TICKS);
}

static int vt_worker(void* arg) {
    (void)arg;

    vt_thread = current;
    timer_setup(&frame_timer, frame);
    mod_timer(&frame_timer, timer_ticks() + FRAME_TICKS);

    for (;;) {
        set_current_state(TASK_UNINTERRUPTIBLE);

        if (!__atomic_exchange_n(&dirty, false, __ATOMIC_ACQ_REL)) {
            schedule();
            continue;
        }

        set_current_state(TASK_RUNNING);

        int number = __atomic_exchange_n(&pending_switch, -1, __ATOMIC_ACQ_REL);
        u32 work = __atomic_exchange_n(&pending_work, 0, __ATOMIC_ACQ_REL);

        if (number >= 0)
            switch_to(number);
        if (work & VT_WORK_LEDS)
            keyboard_update_leds();
        if (work & VT_WORK_REBOOT)
            ctrl_alt_del();

        mutex_lock(&screen_mutex);
        redraw();
        mutex_unlock(&screen_mutex);

        // Not more often than the frame timer
        set_current_state(TASK_UNINTERRUPTIBLE);
        schedule_timeout(FRAME_TICKS);
    }

    return 0;
}

static int vt_init(void) {
    vt_driver.init_termios = tty_std_termios;
    vt_driver.init_termios.c_iflag |= IUTF8;

    int result = tty_register_driver(&vt_driver);
    if (result < 0) return result;

    for (int i = 0; i < VT_MAX; i++)
        tty_register_device(&vt_driver, i);

    if (kernel_thread(vt_worker, NULL, "vt", -1) < 0) return -ENOMEM;

    fb_register_client(&fb_client);

    return 0;
}

fs_initcall(vt_init);
