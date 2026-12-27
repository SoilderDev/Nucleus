#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

// /dev/input/mouseN and /dev/input/mice, which is all of them together. Whatever kind of
// mouse there is, a program talks to one that is connected with PS/2: it reads packets
// of three bytes, or four after it has written what switches the wheel on.

#define MOUSEDEV_MINOR_BASE 32
#define MOUSEDEV_MINORS     32
#define MICE                31      // minor 63
#define PACKETS             16      // power of two
#define SCREEN_WIDTH        1024    // where positions of tablets are mapped to
#define SCREEN_HEIGHT       768

// Commands and answers of PS/2 mice
#define CMD_GET_INFO 0xE9
#define CMD_POLL     0xEB
#define CMD_GET_ID   0xF2
#define CMD_SET_RATE 0xF3
#define CMD_RESET    0xFF
#define RET_ACK      0xFA
#define RET_BAT      0xAA
#define KNOCK_LENGTH 6

enum mode { MODE_PS2 = 0, MODE_IMPS = 3, MODE_EXPS = 4 };     // the numbers it answers

struct motion {
    int dx, dy, dz;
    u8 buttons;                     // left, right, middle, side, extra
};

struct mousedev {
    struct input_handle handle;     // unused for "mice"
    char name[16];
    int minor;
    u32 count;                      // open files, and one for the device
    bool gone;
    struct list_head clients;
    wait_queue_head_t wait;
    struct device* device;

    // What has happened since the last SYN_REPORT
    struct motion motion;
    int x, y;                       // on the imaginary screen
    int old_x, old_y;
    bool absolute, touchscreen;
    bool has_position;              // old_x and old_y mean something
};

struct mousedev_client {
    struct mousedev* mouse;
    struct list_head node;
    enum mode mode;
    // Movement is added up in the last packet until a button changes
    struct motion packets[PACKETS];
    u32 head, tail;
    u8 last_buttons;
    bool ready;                     // there is news in the packets
    u8 out[6];                      // for the next read()
    u32 out_size;
    u8 written[KNOCK_LENGTH];       // the last bytes from the program
};

static mutex_t mousedev_mutex = MUTEX_INIT; // the table, opening and closing
static spinlock_t mousedev_lock;            // everything about clients
static struct mousedev* mousedevs[MOUSEDEV_MINORS];

static void mousedev_put(struct mousedev* mouse) {
    if (!__atomic_sub_fetch(&mouse->count, 1, __ATOMIC_ACQ_REL))
        kfree(mouse);
}

// Events ----------------------------------------------------------------------------------

static void notify_client(struct mousedev_client* client, const struct motion* motion) {
    struct motion* packet = &client->packets[client->head % PACKETS];

    if (client->ready && packet->buttons != motion->buttons) {
        // If it is full, the last one keeps the newest state
        if (client->head - client->tail < PACKETS - 1) {
            packet = &client->packets[++client->head % PACKETS];
            *packet = (struct motion) { 0 };
        }
    }

    packet->dx += motion->dx;
    packet->dy += motion->dy;
    packet->dz += motion->dz;
    packet->buttons = motion->buttons;

    if (packet->dx || packet->dy || packet->dz || packet->buttons != client->last_buttons)
        client->ready = true;
}

static void notify(struct mousedev* mouse, const struct motion* motion) {
    struct mousedev_client* client;

    list_for_each_entry(client, &mouse->clients, node)
        notify_client(client, motion);

    wake_up_poll(&mouse->wait, POLLIN | POLLRDNORM);
}

static void finish_motion(struct mousedev* mouse) {
    if (mouse->absolute) {
        if (mouse->has_position) {
            mouse->motion.dx += mouse->x - mouse->old_x;
            mouse->motion.dy -= mouse->y - mouse->old_y;
        }

        // Putting the finger somewhere else is no movement
        mouse->has_position = !mouse->touchscreen || (mouse->motion.buttons & 1);
        mouse->old_x = mouse->x;
        mouse->old_y = mouse->y;
    }

    u64 flags = lock_acquire_irqsave(&mousedev_lock);

    notify(mouse, &mouse->motion);
    notify(mousedevs[MICE], &mouse->motion);
    lock_release_irqrestore(&mousedev_lock, flags);

    mouse->motion.dx = mouse->motion.dy = mouse->motion.dz = 0;
}

static int button_number(u32 code) {
    switch (code) {
    case BTN_TOUCH:
    case BTN_LEFT:    return 0;
    case BTN_RIGHT:   return 1;
    case BTN_MIDDLE:  return 2;
    case BTN_FORWARD:
    case BTN_SIDE:    return 3;
    case BTN_BACK:
    case BTN_EXTRA:   return 4;
    default:          return -1;
    }
}

static int scale(const struct input_absinfo* info, int value, int size) {
    i64 range = (i64)info->maximum - info->minimum;

    return range > 0 ? ((i64)value - info->minimum) * size / range : 0;
}

static void mousedev_event(struct input_handle* handle, u32 type, u32 code, int value) {
    struct mousedev* mouse = handle->private_data;
    struct motion* motion = &mouse->motion;
    int button;

    switch (type) {
    case EV_REL:
        // Up and to the front is positive for PS/2 movement, but negative for its wheel
        if (code == REL_X)
            motion->dx += value;
        else if (code == REL_Y)
            motion->dy -= value;
        else if (code == REL_WHEEL)
            motion->dz -= value;
        break;
    case EV_ABS:
        if (code == ABS_X)
            mouse->x = scale(&handle->dev->absinfo[ABS_X], value, SCREEN_WIDTH);
        else if (code == ABS_Y)
            mouse->y = scale(&handle->dev->absinfo[ABS_Y], value, SCREEN_HEIGHT);
        break;
    case EV_KEY:
        button = button_number(code);

        if (button >= 0 && value != 2)
            motion->buttons = (motion->buttons & ~(1 << button)) | (value ? 1 << button : 0);
        break;
    case EV_SYN:
        if (code == SYN_REPORT)
            finish_motion(mouse);
        break;
    }
}

// Packets -----------------------------------------------------------------------------------

static int limited(int* value, int limit) {
    int part = *value > limit ? limit : *value < -limit ? -limit : *value;

    *value -= part;

    return part;
}

// Writes the next packet to `out`, and returns its size
static u32 make_packet(struct mousedev_client* client, u8* out) {
    struct motion* motion = &client->packets[client->tail % PACKETS];
    u8 buttons = motion->buttons;
    int dx = limited(&motion->dx, 127);
    int dy = limited(&motion->dy, 127);
    int dz = 0;
    u32 size = 3;

    // Without a place for them, additional buttons act as the middle and right one
    out[0] = 0x08 | (dx < 0 ? 0x10 : 0) | (dy < 0 ? 0x20 : 0) | (buttons & 7);
    out[1] = dx;
    out[2] = dy;

    if (client->mode == MODE_EXPS) {
        dz = limited(&motion->dz, 7);
        out[3] = (dz & 0x0F) | (buttons & 0x18) << 1;
        size = 4;
    } else {
        out[0] |= (buttons & 0x08) >> 1 | (buttons & 0x10) >> 3;

        if (client->mode == MODE_IMPS) {
            dz = limited(&motion->dz, 127);
            out[3] = dz;
            size = 4;
        } else {
            motion->dz = 0;
        }
    }

    if (!motion->dx && !motion->dy && !motion->dz) {
        client->last_buttons = buttons;

        if (client->tail == client->head)
            client->ready = false;
        else
            client->tail++;
    }

    return size;
}

static bool knocks(const struct mousedev_client* client, u8 first, u8 second, u8 third) {
    const u8 sequence[KNOCK_LENGTH] = { CMD_SET_RATE, first, CMD_SET_RATE, second, CMD_SET_RATE, third };

    return !memcmp(client->written, sequence, KNOCK_LENGTH);
}

// A byte from the program, as if it was sent to the mouse
static void handle_command(struct mousedev_client* client, u8 command) {
    u32 size = 0;

    memmove(client->written, client->written + 1, KNOCK_LENGTH - 1);
    client->written[KNOCK_LENGTH - 1] = command;

    if (knocks(client, 200, 100, 80))
        client->mode = MODE_IMPS;
    else if (knocks(client, 200, 200, 80))
        client->mode = MODE_EXPS;

    client->out[size++] = RET_ACK;

    switch (command) {
    case CMD_POLL:
        size += make_packet(client, client->out + size);
        break;
    case CMD_GET_ID:
        client->out[size++] = client->mode;
        break;
    case CMD_GET_INFO:
        client->out[size++] = 0x60;         // it sends by itself, and is on
        client->out[size++] = 3;            // resolution
        client->out[size++] = 200;          // rate
        break;
    case CMD_RESET:
        client->mode = MODE_PS2;
        client->out[size++] = RET_BAT;
        client->out[size++] = 0;
        break;
    }

    client->out_size = size;
}

// Files ---------------------------------------------------------------------------------------

static int mousedev_open(struct inode* inode, struct file* file) {
    u32 number = MINOR(inode->rdev) - MOUSEDEV_MINOR_BASE;
    struct mousedev_client* client = kzalloc(sizeof(*client));

    if (!client) return -ENOMEM;

    mutex_lock(&mousedev_mutex);

    struct mousedev* mouse = number < MOUSEDEV_MINORS ? mousedevs[number] : NULL;

    if (mouse) {
        __atomic_add_fetch(&mouse->count, 1, __ATOMIC_RELAXED);
        client->mouse = mouse;

        u64 flags = lock_acquire_irqsave(&mousedev_lock);
        list_add_tail(&client->node, &mouse->clients);
        lock_release_irqrestore(&mousedev_lock, flags);
    }

    mutex_unlock(&mousedev_mutex);

    if (!mouse) {
        kfree(client);
        return -ENODEV;
    }

    file->private_data = client;

    return 0;
}

static void mousedev_release(struct inode* inode, struct file* file) {
    struct mousedev_client* client = file->private_data;
    u64 flags = lock_acquire_irqsave(&mousedev_lock);

    (void)inode;
    list_del(&client->node);
    lock_release_irqrestore(&mousedev_lock, flags);
    mousedev_put(client->mouse);
    kfree(client);
}

static bool has_data(const struct mousedev_client* client) {
    return client->ready || client->out_size;
}

static ssize_t mousedev_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct mousedev_client* client = file->private_data;
    struct mousedev* mouse = client->mouse;

    (void)pos;

    if (!count) return 0;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&mousedev_lock);

        if (!client->out_size && client->ready && !mouse->gone)
            client->out_size = make_packet(client, client->out);

        usize part = count < client->out_size ? count : client->out_size;

        memcpy(buf, client->out, part);
        client->out_size -= part;
        memmove(client->out, client->out + part, client->out_size);
        lock_release_irqrestore(&mousedev_lock, flags);

        if (part) return part;
        if (mouse->gone) return -ENODEV;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(mouse->wait, has_data(client) || mouse->gone);
        if (error) return error;
    }
}

static ssize_t mousedev_write(struct file* file, const void* buf, usize count, off_t* pos) {
    struct mousedev_client* client = file->private_data;
    const u8* bytes = buf;
    u64 flags = lock_acquire_irqsave(&mousedev_lock);

    (void)pos;

    for (usize i = 0; i < count; i++)
        handle_command(client, bytes[i]);

    lock_release_irqrestore(&mousedev_lock, flags);
    wake_up_poll(&client->mouse->wait, POLLIN | POLLRDNORM);

    return count;
}

static short mousedev_poll(struct file* file, poll_table_t* table) {
    struct mousedev_client* client = file->private_data;
    struct mousedev* mouse = client->mouse;

    poll_wait(file, &mouse->wait, table);

    short mask = mouse->gone ? POLLHUP | POLLERR : POLLOUT | POLLWRNORM;

    return has_data(client) ? mask | POLLIN | POLLRDNORM : mask;
}

static const struct file_operations mousedev_fops = {
    .open = mousedev_open,
    .release = mousedev_release,
    .read = mousedev_read,
    .write = mousedev_write,
    .poll = mousedev_poll,
};

// Devices ---------------------------------------------------------------------------------------

static struct mousedev* create_mousedev(int number, cstr name, struct device* parent) {
    struct mousedev* mouse = kzalloc(sizeof(*mouse));
    if (!mouse) return NULL;

    mouse->minor = number;
    mouse->count = 1;
    INIT_LIST_HEAD(&mouse->clients);
    init_waitqueue_head(&mouse->wait);
    snprintf(mouse->name, sizeof(mouse->name), name, number);
    mousedevs[number] = mouse;
    mouse->device = device_create(&input_class, parent, MKDEV(INPUT_MAJOR, MOUSEDEV_MINOR_BASE + number), mouse,
                                  "input/%s", mouse->name);

    return mouse;
}

static void mousedev_connect(struct input_handler* handler, struct input_dev* dev) {
    bool relative = test_bit(EV_REL, dev->evbit) && (test_bit(REL_X, dev->relbit) || test_bit(REL_WHEEL, dev->relbit));
    bool touch = test_bit(BTN_TOUCH, dev->keybit);
    bool absolute = test_bit(EV_ABS, dev->evbit) && dev->absinfo && test_bit(ABS_X, dev->absbit) &&
                    test_bit(ABS_Y, dev->absbit) && (touch || test_bit(BTN_LEFT, dev->keybit));
    int number = 0;

    if (!relative && !absolute) return;

    mutex_lock(&mousedev_mutex);

    while (number < MICE && mousedevs[number])
        number++;

    struct mousedev* mouse = number < MICE ? create_mousedev(number, "mouse%d", dev->device) : NULL;

    if (mouse) {
        mouse->absolute = absolute;
        mouse->touchscreen = touch;
        mouse->handle = (struct input_handle) { .dev = dev, .handler = handler, .private_data = mouse,
                                                .name = mouse->name };
        INIT_LIST_HEAD(&mouse->handle.node);
        input_register_handle(&mouse->handle);
    }

    mutex_unlock(&mousedev_mutex);
}

static void mousedev_disconnect(struct input_handle* handle) {
    struct mousedev* mouse = handle->private_data;

    mutex_lock(&mousedev_mutex);
    mousedevs[mouse->minor] = NULL;
    mouse->gone = true;
    input_unregister_handle(handle);
    device_unregister(mouse->device);
    mutex_unlock(&mousedev_mutex);

    wake_up_poll(&mouse->wait, POLLHUP | POLLERR);
    mousedev_put(mouse);
}

static struct input_handler mousedev_handler = {
    .name = "mousedev",
    .connect = mousedev_connect,
    .disconnect = mousedev_disconnect,
    .event = mousedev_event,
    .fops = &mousedev_fops,
    .minor = MOUSEDEV_MINOR_BASE,
    .minors = MOUSEDEV_MINORS,
};

static int mousedev_init(void) {
    // It is always there, so programs can open it before there is a mouse
    if (!create_mousedev(MICE, "mice", NULL)) return -ENOMEM;

    return input_register_handler(&mousedev_handler);
}

subsys_initcall(mousedev_init);
