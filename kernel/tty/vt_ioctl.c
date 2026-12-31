#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/proc/sched.h>
#include <nucleus/tty/vt.h>
#include <nucleus/uaccess.h>

// Calls on virtual terminals, mostly for programs that draw on the screen
// themselves. The numbers are those of Linux, see ioctl_console(2).

#define KIOCSOUND     0x4B2F
#define KDMKTONE      0x4B30
#define KDGETLED      0x4B31
#define KDSETLED      0x4B32
#define KDGKBTYPE     0x4B33
#define KDSETMODE     0x4B3A
#define KDGETMODE     0x4B3B
#define KDGKBMODE     0x4B44
#define KDSKBMODE     0x4B45
#define KDGKBENT      0x4B46
#define KDSKBENT      0x4B47
#define KDGKBSENT     0x4B48
#define KDGKBMETA     0x4B62
#define KDSKBMETA     0x4B63
#define KDGKBLED      0x4B64
#define KDSKBLED      0x4B65
#define VT_OPENQRY    0x5600
#define VT_GETMODE    0x5601
#define VT_SETMODE    0x5602
#define VT_GETSTATE   0x5603
#define VT_RELDISP    0x5605
#define VT_ACTIVATE   0x5606
#define VT_WAITACTIVE 0x5607
#define VT_DISALLOCATE 0x5608

#define KB_101     2
#define K_METABIT  3
#define K_ESCPREFIX 4
#define VT_ACKACQ  2
#define K_NO_MAP   0x027F
#define K_NO_ENTRY 0x0200

struct kbentry {
    u8 kb_table, kb_index;
    u16 kb_value;
};

struct kbsentry {
    u8 kb_func;
    u8 kb_string[512];
};

struct vt_stat {
    u16 v_active, v_signal, v_state;
};

static int reply_to_switch(struct vt* vt, int answer) {
    if (vt->mode.mode != VT_PROCESS) return -EINVAL;

    if (vt->next < 0) return answer == VT_ACKACQ ? 0 : -EINVAL;

    int next = vt->next;

    vt->next = -1;

    if (answer)
        vt_finish_switch(next);

    return 0;
}

static int key_ioctl(struct vt* vt, u32 cmd, void* arg, bool allowed) {
    struct kbentry entry;
    u64 value = (u64)arg;
    int result;

    switch (cmd) {
    case KDGKBMODE:
        return put_user(vt->kbd_mode, (int*)arg);
    case KDSKBMODE:
        if (!allowed) return -EPERM;
        if (value > K_OFF) return -EINVAL;

        vt->kbd_mode = value;
        n_tty_flush_input(vt->tty);
        return 0;
    case KDGKBMETA:
        return put_user(vt->meta_escape ? K_ESCPREFIX : K_METABIT, (int*)arg);
    case KDSKBMETA:
        if (value != K_METABIT && value != K_ESCPREFIX) return -EINVAL;

        vt->meta_escape = value == K_ESCPREFIX;
        return 0;
    case KDGKBENT:
    case KDSKBENT:
        if (copy_from_user(&entry, arg, sizeof(entry))) return -EFAULT;

        if (cmd == KDSKBENT) return allowed ? keyboard_set_entry(entry.kb_table, entry.kb_index, entry.kb_value) : -EPERM;

        if (keyboard_get_entry(entry.kb_table, entry.kb_index, &entry.kb_value) < 0)
            entry.kb_value = K_NO_MAP;
        else if (vt->kbd_mode != K_UNICODE && entry.kb_value >> 8 >= 15)
            entry.kb_value = K_NO_ENTRY;

        return copy_to_user(arg, &entry, sizeof(entry)) ? -EFAULT : 0;
    case KDGKBSENT: {
        struct kbsentry* user = arg;
        u8 index;

        if (get_user(index, &user->kb_func)) return -EFAULT;

        cstr text = keyboard_get_string(index);

        return copy_to_user(user->kb_string, text, strlen(text) + 1) ? -EFAULT : 0;
    }
    case KDGETLED:
    case KDGKBLED: {
        u8 leds = (vt->scroll_lock ? 1 : 0) | (vt->num_lock ? 2 : 0) | (vt->caps_lock ? 4 : 0);

        if (cmd == KDGETLED && vt->led_override >= 0)
            leds = vt->led_override;

        return put_user(leds, (u8*)arg);
    }
    case KDSETLED:
        if (!allowed) return -EPERM;

        vt->led_override = value & ~7ULL ? -1 : (int)value;
        vt_run_later(VT_WORK_LEDS);
        return 0;
    case KDSKBLED:
        if (!allowed) return -EPERM;
        if (value & ~0x77ULL) return -EINVAL;

        vt->scroll_lock = value & 1;
        vt->num_lock = value & 2;
        vt->caps_lock = value & 4;
        vt_run_later(VT_WORK_LEDS);
        return 0;
    default:
        result = -ENOTTY;
        return result;
    }
}

int vt_ioctl(struct tty_struct* tty, struct file* file, u32 cmd, void* arg) {
    (void)file;

    struct vt* vt = tty->driver_data;
    u64 value = (u64)arg;
    bool allowed = current->signal->tty == tty || capable(CAP_SYS_TTY_CONFIG);
    struct vt_mode mode;

    switch (cmd) {
    case KIOCSOUND:
    case KDMKTONE:
        return allowed ? 0 : -EPERM; // there is no driver for the speaker
    case KDGKBTYPE:
        return put_user((u8)KB_101, (u8*)arg);
    case KDGETMODE:
        return put_user(vt->kd_mode, (int*)arg);
    case KDSETMODE:
        if (!allowed) return -EPERM;
        if (value > KD_GRAPHICS + 2) return -EINVAL;

        vt->kd_mode = value == KD_GRAPHICS ? KD_GRAPHICS : KD_TEXT;
        vt_mark_unknown();
        return 0;
    case VT_GETMODE:
        return copy_to_user(arg, &vt->mode, sizeof(vt->mode)) ? -EFAULT : 0;
    case VT_SETMODE:
        if (!allowed) return -EPERM;
        if (copy_from_user(&mode, arg, sizeof(mode))) return -EFAULT;
        if (mode.mode != VT_AUTO && mode.mode != VT_PROCESS) return -EINVAL;
        if (mode.relsig < 0 || mode.relsig > NSIG || mode.acqsig < 0 || mode.acqsig > NSIG) return -EINVAL;

        mode.frsig = 0;
        vt->mode = mode;
        vt->mode_pid = current->tgid;
        vt->next = -1;
        return 0;
    case VT_GETSTATE: {
        struct vt* front = vt_foreground();
        struct vt_stat state = { .v_active = front ? front->number + 1 : 0, .v_state = 1 };

        for (int i = 0; i < 15; i++) {
            if (vts[i] && vts[i]->tty->open_count)
                state.v_state |= 2U << i;
        }

        return copy_to_user(arg, &state, sizeof(state)) ? -EFAULT : 0;
    }
    case VT_OPENQRY: {
        int number = 0;

        while (number < VT_MAX && vts[number] && vts[number]->tty->open_count)
            number++;

        return put_user(number < VT_MAX ? number + 1 : -1, (int*)arg);
    }
    case VT_ACTIVATE:
        if (!allowed) return -EPERM;
        if (!value || value > VT_MAX) return -ENXIO;

        vt_request_switch(value - 1);
        return 0;
    case VT_WAITACTIVE:
        if (!allowed) return -EPERM;
        if (!value || value > VT_MAX) return -ENXIO;

        return wait_event_interruptible(vt_switch_wait, vt_foreground() && vt_foreground()->number == (int)value - 1);
    case VT_RELDISP:
        return allowed ? reply_to_switch(vt, value) : -EPERM;
    case VT_DISALLOCATE:
        if (value > VT_MAX) return -ENXIO;
        if (value) return vt_deallocate(value - 1);

        // All that are not in use
        for (int i = 1; i < VT_MAX; i++)
            vt_deallocate(i);
        return 0;
    default:
        return key_ioctl(vt, cmd, arg, allowed);
    }
}
