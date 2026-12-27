#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/slab.h>
#include <nucleus/tty/vt.h>

// Turns keys into characters for the terminal on the screen. As in Linux, a
// table for each combination of modifiers says what a key does, and programs
// such as loadkeys can change the tables.

#define NR_KEYS 256

// Entries: a type in the high byte and a value in the low one. Characters above
// U+00FF are stored with the bits of 0xF000 flipped.
#define ENTRY(type, value) ((type) << 8 | (value))
#define ENTRY_TYPE(entry)  ((entry) >> 8)
#define ENTRY_VALUE(entry) ((entry) & 0xFF)
#define UNICODE_FLIP       0xF000

enum key_type {
    KT_LATIN, KT_FN, KT_SPEC, KT_PAD, KT_DEAD, KT_CONS, KT_CUR, KT_SHIFT, KT_META, KT_ASCII, KT_LOCK, KT_LETTER,
    KT_SLOCK, NR_TYPES = 15,
};

#define K_HOLE       ENTRY(KT_SPEC, 0)
#define K_ENTER      ENTRY(KT_SPEC, 1)
#define K_LAST_CONS  ENTRY(KT_SPEC, 6)
#define K_CAPS       ENTRY(KT_SPEC, 7)
#define K_NUM        ENTRY(KT_SPEC, 8)
#define K_HOLD       ENTRY(KT_SPEC, 9)
#define K_BOOT       ENTRY(KT_SPEC, 12)
#define K_CAPS_ON    ENTRY(KT_SPEC, 13)
#define K_PREVIOUS   ENTRY(KT_SPEC, 16)
#define K_NEXT       ENTRY(KT_SPEC, 17)
#define K_BARE_NUM   ENTRY(KT_SPEC, 19)

#define FN_HOME   0x14
#define FN_INSERT 0x15
#define FN_REMOVE 0x16
#define FN_END    0x17
#define FN_PGUP   0x18
#define FN_PGDN   0x19
#define FN_PAUSE  0x1D

enum { CUR_DOWN, CUR_LEFT, CUR_RIGHT, CUR_UP };
enum { PAD_PLUS = 10, PAD_MINUS, PAD_STAR, PAD_SLASH, PAD_ENTER, PAD_COMMA, PAD_DOT };

// Numbers of the tables
#define SHIFT 1
#define ALTGR 2
#define CTRL  4
#define ALT   8
#define MODIFIERS 9                 // that KT_SHIFT entries can name

static u16 keymaps[16][NR_KEYS];
static u8 pressed_modifiers[MODIFIERS]; // how many keys hold each one
static u32 lock_state = 0;          // modifiers held by KT_LOCK
static u32 slock_state = 0;         // and until the next key, by KT_SLOCK
static int last_console = 0;
static i64 typed_code = -1;          // a character whose number is being typed, or -1

static struct input_handle* keyboards[8];
static spinlock_t keyboards_lock = SPINLOCK_INIT;

static cstr const function_strings[] = {
    "\033[[A", "\033[[B", "\033[[C", "\033[[D", "\033[[E", "\033[17~", "\033[18~", "\033[19~", "\033[20~",
    "\033[21~", "\033[23~", "\033[24~", "\033[25~", "\033[26~", "\033[28~", "\033[29~", "\033[31~", "\033[32~",
    "\033[33~", "\033[34~",
    [FN_HOME] = "\033[1~", [FN_INSERT] = "\033[2~", [FN_REMOVE] = "\033[3~", [FN_END] = "\033[4~",
    [FN_PGUP] = "\033[5~", [FN_PGDN] = "\033[6~", [FN_PAUSE] = "\033[P",
};

// The US layout, from key 1 to key 53
static const char plain_keys[] = "\0331234567890-=\177\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./";
static const char shift_keys[] = "\033!@#$%^&*()_+\177\tQWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?";

static bool is_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static u16 control_entry(char plain) {
    if (is_letter(plain)) return plain & 0x1F;

    switch (plain) {
    case ' ': case '2': case '`': return 0;
    case '3': case '[': return 27;
    case '4': case '\\': return 28;
    case '5': case ']': return 29;
    case '6': return 30;
    case '7': case '-': return 31;
    case '8': case '/': return 127;
    case 127: return 8;
    }

    return K_HOLE;
}

static void set_key(u32 key, u16 entry) {
    for (int table = 0; table < 16; table++)
        keymaps[table][key] = entry;
}

static void set_character(u32 key, char plain, char shifted) {
    for (int table = 0; table < 16; table++) {
        char c = table & SHIFT ? shifted : plain;
        u16 entry = is_letter(c) ? ENTRY(KT_LETTER, c) : (u8)c;

        if (table & CTRL)
            entry = control_entry(plain);

        // Alt in front of what the key is without it
        if (table & ALT)
            entry = entry == K_HOLE ? K_HOLE : ENTRY(KT_META, entry & 0xFF);

        keymaps[table][key] = entry;
    }
}

// Entries that only exist together with some modifiers
static void set_exceptions(void) {
    static const u8 altgr[][2] = {
        { KEY_2, '@' }, { KEY_4, '$' }, { KEY_7, '{' }, { KEY_8, '[' }, { KEY_9, ']' }, { KEY_0, '}' },
        { KEY_MINUS, '\\' }, { KEY_RIGHTBRACE, '~' }, { KEY_102ND, '|' },
    };
    static const u8 digits[] = {
        KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9,
        KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F,
    };

    for (u32 i = 0; i < sizeof(altgr) / sizeof(altgr[0]); i++)
        keymaps[ALTGR][altgr[i][0]] = altgr[i][1];

    // Alt and digits of the keypad type the character with that number, AltGr the same
    // with a hexadecimal one
    for (int i = 0; i < 16; i++) {
        keymaps[ALTGR][digits[i]] = ENTRY(KT_ASCII, 10 + i);

        if (i < 10)
            keymaps[ALT][digits[i]] = ENTRY(KT_ASCII, i);
    }

    for (int table = 0; table < 16; table++) {
        if ((table & (ALT | CTRL)) == ALT)
            keymaps[table][KEY_ENTER] = ENTRY(KT_META, '\r');
        if (table & SHIFT)
            keymaps[table][KEY_NUMLOCK] = K_BARE_NUM;
    }

    keymaps[CTRL][KEY_APOSTROPHE] = 'G' & 0x1F;

    for (int i = 0; i < 10; i++)
        keymaps[SHIFT][KEY_F1 + i] = ENTRY(KT_FN, 10 + i);
}

static void build_keymaps(void) {
    static const u8 pad_keys[][2] = {
        { KEY_KP0, 0 }, { KEY_KP1, 1 }, { KEY_KP2, 2 }, { KEY_KP3, 3 }, { KEY_KP4, 4 }, { KEY_KP5, 5 },
        { KEY_KP6, 6 }, { KEY_KP7, 7 }, { KEY_KP8, 8 }, { KEY_KP9, 9 }, { KEY_KPPLUS, PAD_PLUS },
        { KEY_KPMINUS, PAD_MINUS }, { KEY_KPASTERISK, PAD_STAR }, { KEY_KPSLASH, PAD_SLASH },
        { KEY_KPENTER, PAD_ENTER }, { KEY_KPCOMMA, PAD_COMMA }, { KEY_KPDOT, PAD_DOT },
    };
    static const u16 others[][2] = {
        { KEY_ENTER, K_ENTER }, { KEY_CAPSLOCK, K_CAPS }, { KEY_NUMLOCK, K_NUM }, { KEY_SCROLLLOCK, K_HOLD },
        { KEY_LEFTSHIFT, ENTRY(KT_SHIFT, 0) }, { KEY_RIGHTSHIFT, ENTRY(KT_SHIFT, 0) },
        { KEY_RIGHTALT, ENTRY(KT_SHIFT, 1) }, { KEY_LEFTCTRL, ENTRY(KT_SHIFT, 2) },
        { KEY_RIGHTCTRL, ENTRY(KT_SHIFT, 2) }, { KEY_LEFTALT, ENTRY(KT_SHIFT, 3) },
        { KEY_HOME, ENTRY(KT_FN, FN_HOME) }, { KEY_INSERT, ENTRY(KT_FN, FN_INSERT) },
        { KEY_DELETE, ENTRY(KT_FN, FN_REMOVE) }, { KEY_END, ENTRY(KT_FN, FN_END) },
        { KEY_PAGEUP, ENTRY(KT_FN, FN_PGUP) }, { KEY_PAGEDOWN, ENTRY(KT_FN, FN_PGDN) },
        { KEY_PAUSE, ENTRY(KT_FN, FN_PAUSE) }, { KEY_SYSRQ, '\\' & 0x1F }, { KEY_DOWN, ENTRY(KT_CUR, CUR_DOWN) },
        { KEY_LEFT, ENTRY(KT_CUR, CUR_LEFT) }, { KEY_RIGHT, ENTRY(KT_CUR, CUR_RIGHT) },
        { KEY_UP, ENTRY(KT_CUR, CUR_UP) },
    };

    for (u32 key = 0; key < NR_KEYS; key++)
        set_key(key, K_HOLE);

    for (u32 i = 0; i < sizeof(plain_keys) - 1; i++) {
        if (plain_keys[i])
            set_character(KEY_ESC + i, plain_keys[i], shift_keys[i]);
    }

    set_character(KEY_SPACE, ' ', ' ');
    set_character(KEY_102ND, '<', '>');

    for (u32 i = 0; i < sizeof(pad_keys) / sizeof(pad_keys[0]); i++)
        set_key(pad_keys[i][0], ENTRY(KT_PAD, pad_keys[i][1]));

    for (u32 i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        set_key(others[i][0], others[i][1]);

    for (int i = 0; i < 20; i++) {
        u32 key = i < 10 ? KEY_F1 + i : i < 12 ? KEY_F11 + i - 10 : KEY_F13 + i - 12;

        set_key(key, ENTRY(KT_FN, i));

        // Alt and a function key show another terminal
        if (i < 12) {
            for (int table = 0; table < 16; table++) {
                if (table & ALT)
                    keymaps[table][key] = ENTRY(KT_CONS, i);
                else if (table & ALTGR)
                    keymaps[table][key] = ENTRY(KT_CONS, i + 12);
            }
        }
    }

    for (int table = 0; table < 16; table++) {
        if ((table & ALT) && !(table & CTRL)) {
            keymaps[table][KEY_LEFT] = K_PREVIOUS;
            keymaps[table][KEY_RIGHT] = K_NEXT;
        }

        if ((table & CTRL) && (table & (ALT | ALTGR)))
            keymaps[table][KEY_DELETE] = K_BOOT;
    }

    set_exceptions();
}

int keyboard_get_entry(u8 table, u8 index, u16* value) {
    if (table >= 16) return -EINVAL;

    *value = keymaps[table][index];

    return 0;
}

int keyboard_set_entry(u8 table, u8 index, u16 value) {
    if (table >= 16) return -EINVAL;

    if (index)
        keymaps[table][index] = value;

    return 0;
}

cstr keyboard_get_string(u8 index) {
    cstr text = index < sizeof(function_strings) / sizeof(function_strings[0]) ? function_strings[index] : NULL;

    return text ? text : "";
}

void keyboard_init_vt(struct vt* vt) {
    vt->kbd_mode = K_UNICODE;
    vt->meta_escape = true;
    vt->led_override = -1;
}

static void send_bytes(struct vt* vt, const void* bytes, usize count) {
    if (vt->tty)
        tty_receive(vt->tty, bytes, count);
}

static void send_string(struct vt* vt, cstr text) {
    send_bytes(vt, text, strlen(text));
}

static void send_character(struct vt* vt, u32 ch) {
    u8 out[3];
    usize count = 0;

    if (vt->kbd_mode != K_UNICODE || ch < 0x80) {
        out[count++] = ch;
    } else if (ch < 0x800) {
        out[count++] = 0xC0 | ch >> 6;
        out[count++] = 0x80 | (ch & 0x3F);
    } else {
        out[count++] = 0xE0 | ch >> 12;
        out[count++] = 0x80 | (ch >> 6 & 0x3F);
        out[count++] = 0x80 | (ch & 0x3F);
    }

    send_bytes(vt, out, count);
}

static void send_cursor_key(struct vt* vt, u8 which, bool application) {
    char text[4] = { '\033', application ? 'O' : '[', "BDCA"[which & 3], 0 };

    send_string(vt, text);
}

static void send_pad_key(struct vt* vt, u8 which, bool shifted) {
    static const char characters[] = "0123456789+-*/\r,.";
    static const char application[] = "pqrstuvwxylSRQMnn";
    static const u8 functions[] = { FN_INSERT, FN_END, 0, FN_PGDN, 0, 0, 0, FN_HOME, 0, FN_PGUP };

    if (which > PAD_DOT) return;

    if (vt->app_keypad && !shifted) {
        char text[4] = { '\033', 'O', application[which], 0 };

        send_string(vt, text);
        return;
    }

    if (!vt->num_lock) {
        switch (which) {
        case 0: case 1: case 3: case 7: case 9:
            send_string(vt, function_strings[functions[which]]);
            return;
        case 2: send_cursor_key(vt, CUR_DOWN, vt->app_cursor); return;
        case 4: send_cursor_key(vt, CUR_LEFT, vt->app_cursor); return;
        case 6: send_cursor_key(vt, CUR_RIGHT, vt->app_cursor); return;
        case 8: send_cursor_key(vt, CUR_UP, vt->app_cursor); return;
        case 5: send_string(vt, vt->app_cursor ? "\033OG" : "\033[G"); return;
        case PAD_COMMA: case PAD_DOT: send_string(vt, function_strings[FN_REMOVE]); return;
        }
    }

    send_bytes(vt, &characters[which], 1);

    if (which == PAD_ENTER && vt->newline)
        send_bytes(vt, "\n", 1);
}

// The next terminal that somebody uses, in one direction
static int find_console(int from, int step) {
    for (int i = (from + step + VT_MAX) % VT_MAX; i != from; i = (i + step + VT_MAX) % VT_MAX) {
        if (vts[i]) return i;
    }

    return from;
}

static void switch_console(struct vt* vt, int number) {
    last_console = vt->number;
    vt_request_switch(number);
}

static void hold_output(struct vt* vt) {
    struct tty_struct* tty = vt->tty;
    u64 flags = lock_acquire_irqsave(&tty->lock);

    if (tty->stopped)
        tty_start(tty);
    else
        tty_stop(tty);

    vt->scroll_lock = tty->stopped;
    lock_release_irqrestore(&tty->lock, flags);
    vt_run_later(VT_WORK_LEDS);
}

static void run_special(struct vt* vt, u16 entry) {
    switch (entry) {
    case K_ENTER:
        send_string(vt, vt->newline ? "\r\n" : "\r");
        break;
    case K_CAPS:
        vt->caps_lock = !vt->caps_lock;
        vt_run_later(VT_WORK_LEDS);
        break;
    case K_CAPS_ON:
        vt->caps_lock = true;
        vt_run_later(VT_WORK_LEDS);
        break;
    case K_NUM:
        if (vt->app_keypad) {
            send_string(vt, "\033OP");
            break;
        }
        // fall through
    case K_BARE_NUM:
        vt->num_lock = !vt->num_lock;
        vt_run_later(VT_WORK_LEDS);
        break;
    case K_HOLD:
        hold_output(vt);
        break;
    case K_LAST_CONS:
        switch_console(vt, last_console);
        break;
    case K_PREVIOUS:
    case K_NEXT:
        switch_console(vt, find_console(vt->number, entry == K_NEXT ? 1 : -1));
        break;
    case K_BOOT:
        vt_run_later(VT_WORK_REBOOT);
        break;
    }
}

static void change_modifier(u8 which, bool pressed) {
    if (which >= MODIFIERS) return;

    if (pressed)
        pressed_modifiers[which]++;
    else if (pressed_modifiers[which])
        pressed_modifiers[which]--;
}

static u32 current_modifiers(void) {
    u32 state = 0;

    for (int i = 0; i < MODIFIERS; i++) {
        if (pressed_modifiers[i])
            state |= 1U << i;
    }

    return (state & 15) ^ lock_state ^ slock_state;
}

// The next digit of a character that is typed by its number. Letters stand for
// hexadecimal digits.
static void add_digit(u8 data) {
    int base = data < 10 ? 10 : 16;
    int digit = data < 10 ? data : data - 10;

    typed_code = typed_code < 0 ? digit : (typed_code * base + digit) & 0xFFFFFF;
}

// The character is complete when the modifier is released
static void finish_code(struct vt* vt) {
    if (typed_code >= 0 && (typed_code < 0x10000 || vt->kbd_mode != K_UNICODE))
        send_character(vt, typed_code);

    typed_code = -1;
}

// Whether a key is a modifier does not depend on the others, or it would be
// possible to press one and never release it
static void handle_key(struct vt* vt, u32 key, int value) {
    u32 modifiers = current_modifiers();
    u16 entry = keymaps[modifiers][key];
    u32 type = ENTRY_TYPE(entry);
    u8 data = ENTRY_VALUE(entry);

    if (ENTRY_TYPE(keymaps[0][key]) == KT_SHIFT) {
        if (value != 2)
            change_modifier(ENTRY_VALUE(keymaps[0][key]), value);
        if (!value && current_modifiers() != modifiers)
            finish_code(vt);
        return;
    }

    if (!value) return;

    if (type != KT_SLOCK)
        slock_state = 0;

    if (type >= NR_TYPES) {
        u32 ch = entry ^ UNICODE_FLIP;

        if (vt->kbd_mode == K_UNICODE)
            send_character(vt, ch);
        return;
    }

    switch (type) {
    case KT_LETTER:
        if (vt->caps_lock && is_letter(data))
            data ^= 0x20;
        // fall through
    case KT_LATIN:
        send_character(vt, data);
        break;
    case KT_META:
        if (vt->meta_escape) {
            u8 text[2] = { 27, data };

            send_bytes(vt, text, 2);
        } else {
            send_character(vt, data | 0x80);
        }
        break;
    case KT_FN:
        send_string(vt, keyboard_get_string(data));
        break;
    case KT_CUR:
        send_cursor_key(vt, data, vt->app_cursor);
        break;
    case KT_PAD:
        send_pad_key(vt, data, modifiers & SHIFT);
        break;
    case KT_CONS:
        if (value == 1)
            switch_console(vt, data);
        break;
    case KT_ASCII:
        if (value == 1)
            add_digit(data);
        break;
    case KT_LOCK:
        if (value == 1 && data < 4)
            lock_state ^= 1U << data;
        break;
    case KT_SLOCK:
        if (value == 1 && data < 4)
            slock_state ^= 1U << data;
        break;
    case KT_SPEC:
        if (value == 1 || entry == K_ENTER)
            run_special(vt, entry);
        break;
    }
}

// Codes of the first PC keyboard, for programs that ask for them
static void send_raw(struct vt* vt, u32 key, int value) {
    static const u8 extended[][2] = {
        { KEY_KPENTER, 0x1C }, { KEY_RIGHTCTRL, 0x1D }, { KEY_KPSLASH, 0x35 }, { KEY_SYSRQ, 0x37 },
        { KEY_RIGHTALT, 0x38 }, { KEY_HOME, 0x47 }, { KEY_UP, 0x48 }, { KEY_PAGEUP, 0x49 }, { KEY_LEFT, 0x4B },
        { KEY_RIGHT, 0x4D }, { KEY_END, 0x4F }, { KEY_DOWN, 0x50 }, { KEY_PAGEDOWN, 0x51 }, { KEY_INSERT, 0x52 },
        { KEY_DELETE, 0x53 }, { KEY_LEFTMETA, 0x5B }, { KEY_RIGHTMETA, 0x5C }, { KEY_COMPOSE, 0x5D },
    };
    u8 up = value ? 0 : 0x80;
    u8 text[2] = { 0xE0, 0 };

    if (key <= KEY_F12) {
        text[0] = key | up;
        send_bytes(vt, text, 1);
        return;
    }

    for (u32 i = 0; i < sizeof(extended) / sizeof(extended[0]); i++) {
        if (extended[i][0] == key) {
            text[1] = extended[i][1] | up;
            send_bytes(vt, text, 2);
            return;
        }
    }
}

static void send_medium_raw(struct vt* vt, u32 key, int value) {
    u8 up = value ? 0 : 0x80;
    u8 text[3] = { key | up };

    if (key >= 128) {
        text[0] = up;
        text[1] = key >> 7 | 0x80;
        text[2] = key | 0x80;
    }

    send_bytes(vt, text, key < 128 ? 1 : 3);
}

static void keyboard_event(struct input_handle* handle, u32 type, u32 code, int value) {
    (void)handle;

    struct vt* vt = vt_foreground();

    if (type != EV_KEY || code >= NR_KEYS || !vt) return;

    switch (vt->kbd_mode) {
    case K_RAW:
        send_raw(vt, code, value);
        break;
    case K_MEDIUMRAW:
        send_medium_raw(vt, code, value);
        break;
    case K_XLATE:
    case K_UNICODE:
        handle_key(vt, code, value);
        return;
    }

    // Programs in these modes see modifiers themselves, but the state has to be
    // right when they are done
    if (ENTRY_TYPE(keymaps[0][code]) == KT_SHIFT && value != 2)
        change_modifier(ENTRY_VALUE(keymaps[0][code]), value);
}

static void keyboard_connect(struct input_handler* handler, struct input_dev* dev) {
    // Needs to have letters
    if (!test_bit(EV_KEY, dev->evbit) || !test_bit(KEY_A, dev->keybit)) return;

    struct input_handle* handle = kzalloc(sizeof(*handle));
    if (!handle) return;

    *handle = (struct input_handle) { .dev = dev, .handler = handler, .name = "kbd" };
    INIT_LIST_HEAD(&handle->node);

    u64 flags = lock_acquire_irqsave(&keyboards_lock);

    for (int i = 0; i < 8; i++) {
        if (!keyboards[i]) {
            keyboards[i] = handle;
            break;
        }
    }

    lock_release_irqrestore(&keyboards_lock, flags);
    input_register_handle(handle);
    vt_run_later(VT_WORK_LEDS);
}

static void keyboard_disconnect(struct input_handle* handle) {
    u64 flags = lock_acquire_irqsave(&keyboards_lock);

    for (int i = 0; i < 8; i++) {
        if (keyboards[i] == handle)
            keyboards[i] = NULL;
    }

    lock_release_irqrestore(&keyboards_lock, flags);
    input_unregister_handle(handle);
    kfree(handle);
}

// Shows the state of the terminal in front. Runs in the thread of the terminals.
void keyboard_update_leds(void) {
    struct vt* vt = vt_foreground();
    if (!vt) return;

    u32 leds = vt->led_override >= 0 ? (u32)vt->led_override
                                     : (vt->scroll_lock ? 1U : 0) | (vt->num_lock ? 2U : 0) | (vt->caps_lock ? 4U : 0);
    u64 flags = lock_acquire_irqsave(&keyboards_lock);

    for (int i = 0; i < 8; i++) {
        if (!keyboards[i]) continue;

        input_inject_event(keyboards[i], EV_LED, LED_SCROLLL, leds & 1);
        input_inject_event(keyboards[i], EV_LED, LED_NUML, leds >> 1 & 1);
        input_inject_event(keyboards[i], EV_LED, LED_CAPSL, leds >> 2 & 1);
        input_inject_event(keyboards[i], EV_SYN, SYN_REPORT, 0);
    }

    lock_release_irqrestore(&keyboards_lock, flags);
}

static struct input_handler keyboard_handler = {
    .name = "kbd",
    .connect = keyboard_connect,
    .disconnect = keyboard_disconnect,
    .event = keyboard_event,
};

static int keyboard_init(void) {
    build_keymaps();

    return input_register_handler(&keyboard_handler);
}

fs_initcall(keyboard_init);
