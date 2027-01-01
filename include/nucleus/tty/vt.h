#ifndef _VT_H
#define _VT_H

#include <nucleus/tty/console.h>

// Virtual terminals: several text screens that share one display and keyboard.
// vt.c has the terminals and their display, vt_ioctl.c the calls that programs
// like X use, keyboard.c turns keys into input.

#define VT_MAX      63
#define VT_MAX_COLS 512

#define KD_TEXT     0
#define KD_GRAPHICS 1

#define K_RAW       0
#define K_XLATE     1
#define K_MEDIUMRAW 2
#define K_UNICODE   3
#define K_OFF       4

#define VT_AUTO    0
#define VT_PROCESS 1

struct vt_cell {
    u32 ch;
    u32 fg, bg;                     // 0xRRGGBB
    u32 flags;                      // CELL_*
};

#define CELL_UNDERLINE 1
#define CELL_CURSOR    2

struct vt_mode {
    char mode;
    char waitv;
    i16 relsig, acqsig, frsig;
};

// What escape codes change about new characters
struct vt_attributes {
    i32 fg, bg;                     // number of a color, RGB with COLOR_RGB, or -1
    bool bold, dim, underline, reverse;
    u8 charsets[2];                 // G0 and G1: 'B' ASCII, '0' line drawing
    u8 charset;                     // the one in use
};

struct vt {
    int number;                     // from 0, so this is /dev/tty(N+1)
    struct tty_struct* tty;
    int cols, rows;
    struct vt_cell* cells;
    struct vt_cell** lines;         // pointers move when the screen scrolls
    int x, y;
    bool wrap;                      // the cursor is behind the last column
    int top, bottom;                // of the region that scrolls; bottom excluded
    struct vt_attributes attr, saved_attr;
    int saved_x, saved_y;
    u32 fg, bg, flags;              // of new characters, computed from attr
    u64 tabs[VT_MAX_COLS / 64];
    bool autowrap, origin, insert, newline, cursor_visible, reverse_screen;
    bool cursor_blink;              // ESC [ ? 12 h and l
    bool cursor_visible_blink;      // false while a blinking cursor is off
    bool app_cursor, app_keypad;

    // Parser
    int state;
    u32 params[16];
    int param_count;
    char private_mark;
    u32 utf8_value;
    int utf8_left;
    u32 utf8_lowest;
    u32 last_char;

    // Keyboard
    int kbd_mode;
    bool meta_escape;               // Alt gives ESC and the key, instead of bit 7
    bool caps_lock, num_lock, scroll_lock;
    int led_override;               // KDSETLED, or -1

    // Switching
    int kd_mode;
    struct vt_mode mode;
    pid_t mode_pid;
    int next;                       // where to go once the program allows it, or -1
};

extern spinlock_t vt_lock;          // everything in struct vt
extern struct vt* vts[VT_MAX];
extern wait_queue_head_t vt_switch_wait;

struct vt* vt_foreground(void);
struct vt* vt_get(int number);      // makes it if needed; can sleep
int vt_deallocate(int number);
void vt_request_switch(int number); // in any context
void vt_finish_switch(int number);
void vt_mark_dirty(void);
void vt_mark_unknown(void);         // somebody else has drawn on the screen
void vt_reset(struct vt* vt);
void vt_run_later(u32 work);        // in any context
bool vt_get_cell_size(int* width, int* height);

#define VT_WORK_LEDS   1
#define VT_WORK_REBOOT 2

int vt_ioctl(struct tty_struct* tty, struct file* file, u32 cmd, void* arg);

// keyboard.c
void keyboard_update_leds(void);
void keyboard_init_vt(struct vt* vt);
int keyboard_get_entry(u8 table, u8 index, u16* value);
int keyboard_set_entry(u8 table, u8 index, u16 value);
cstr keyboard_get_string(u8 index);

#endif // _VT_H
