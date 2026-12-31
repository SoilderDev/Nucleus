#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>

// /dev/input/eventN: the events of one device, for programs

#define EVDEV_MINOR_BASE 64
#define EVDEV_MINORS     32
#define EV_VERSION       0x010001
#define BUFFER_EVENTS    64         // power of two

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
#define CLOCK_BOOTTIME  7

// Parts of an ioctl number
#define IOC_NR(cmd)   ((cmd) & 0xFF)
#define IOC_TYPE(cmd) ((cmd) >> 8 & 0xFF)
#define IOC_SIZE(cmd) ((cmd) >> 16 & 0x3FFF)
#define IOC_DIR(cmd)  ((cmd) >> 30 & 3)
#define IOC_WRITE 1
#define IOC_READ  2

#define EVIOCGVERSION   0x80044501
#define EVIOCGID        0x80084502
#define EVIOCGREP       0x80084503
#define EVIOCSREP       0x40084503
#define EVIOCGRAB       0x40044590
#define EVIOCREVOKE     0x40044591
#define EVIOCSCLOCKID   0x400445A0

struct input_event_data {
    i64 sec, usec;
    u16 type, code;
    i32 value;
};

struct evdev {
    struct input_handle handle;
    char name[16];
    int minor;
    u32 count;                      // open files, and one for the device
    bool gone;
    struct evdev_client* grab;
    struct list_head clients;       // protected by dev->event_lock
    wait_queue_head_t wait;
    struct device* device;
};

struct evdev_client {
    struct evdev* evdev;
    struct list_head node;
    int clock;
    bool revoked;
    // Events are only readable up to `packet`, the end of the last SYN_REPORT
    u32 head, tail, packet;
    struct input_event_data buffer[BUFFER_EVENTS];
};

static mutex_t evdev_mutex = MUTEX_INIT;    // the table, opening and closing
static struct evdev* evdevs[EVDEV_MINORS];

static void evdev_put(struct evdev* evdev) {
    if (!__atomic_sub_fetch(&evdev->count, 1, __ATOMIC_ACQ_REL))
        kfree(evdev);
}

static struct input_event_data make_event(int clock, u32 type, u32 code, int value) {
    i64 now = clock == CLOCK_REALTIME ? ktime_get_real_ns() : (i64)ktime_get_ns();

    return (struct input_event_data) { now / NSEC_PER_SEC, now % NSEC_PER_SEC / 1000, type, code, value };
}

static void queue_event(struct evdev_client* client, u32 type, u32 code, int value) {
    struct input_event_data event = make_event(client->clock, type, code, value);

    client->buffer[client->head++ % BUFFER_EVENTS] = event;

    // The reader is too slow. It has to ask for the state of the device again.
    if (client->head - client->tail == BUFFER_EVENTS) {
        client->tail = client->head - 2;
        client->buffer[client->tail % BUFFER_EVENTS] = make_event(client->clock, EV_SYN, SYN_DROPPED, 0);
        client->packet = client->tail;
    }

    if (type == EV_SYN && code == SYN_REPORT)
        client->packet = client->head;
}

static void evdev_event(struct input_handle* handle, u32 type, u32 code, int value) {
    struct evdev* evdev = handle->private_data;
    struct evdev_client* client;

    list_for_each_entry(client, &evdev->clients, node) {
        if ((!evdev->grab || evdev->grab == client) && !client->revoked)
            queue_event(client, type, code, value);
    }

    if (type == EV_SYN && code == SYN_REPORT)
        wake_up_poll(&evdev->wait, POLLIN | POLLRDNORM);
}

static void evdev_connect(struct input_handler* handler, struct input_dev* dev) {
    int minor = 0;

    mutex_lock(&evdev_mutex);

    while (minor < EVDEV_MINORS && evdevs[minor])
        minor++;

    struct evdev* evdev = minor < EVDEV_MINORS ? kzalloc(sizeof(*evdev)) : NULL;

    if (evdev) {
        evdev->minor = minor;
        evdev->count = 1;
        INIT_LIST_HEAD(&evdev->clients);
        init_waitqueue_head(&evdev->wait);
        snprintf(evdev->name, sizeof(evdev->name), "event%d", minor);
        evdev->handle = (struct input_handle) { .dev = dev, .handler = handler, .private_data = evdev,
                                                .name = evdev->name };
        INIT_LIST_HEAD(&evdev->handle.node);
        evdevs[minor] = evdev;
        input_register_handle(&evdev->handle);
        evdev->device = device_create(&input_class, dev->device, MKDEV(INPUT_MAJOR, EVDEV_MINOR_BASE + minor), evdev,
                                      "input/%s", evdev->name);
    }

    mutex_unlock(&evdev_mutex);
}

static void evdev_disconnect(struct input_handle* handle) {
    struct evdev* evdev = handle->private_data;

    mutex_lock(&evdev_mutex);
    evdevs[evdev->minor] = NULL;
    evdev->gone = true;
    input_unregister_handle(handle);
    device_unregister(evdev->device);
    mutex_unlock(&evdev_mutex);

    wake_up_poll(&evdev->wait, POLLHUP | POLLERR);
    evdev_put(evdev);
}

static const struct file_operations evdev_fops;

static struct input_handler evdev_handler = {
    .name = "evdev",
    .connect = evdev_connect,
    .disconnect = evdev_disconnect,
    .event = evdev_event,
    .fops = &evdev_fops,
    .minor = EVDEV_MINOR_BASE,
    .minors = EVDEV_MINORS,
};

// The caller holds evdev_mutex
static void release_grab(struct evdev_client* client) {
    struct evdev* evdev = client->evdev;

    if (evdev->grab != client) return;

    if (!evdev->gone)
        input_release_device(&evdev->handle);

    evdev->grab = NULL;
}

static int evdev_open(struct inode* inode, struct file* file) {
    u32 minor = MINOR(inode->rdev);
    struct evdev_client* client = kzalloc(sizeof(*client));

    if (!client) return -ENOMEM;

    mutex_lock(&evdev_mutex);

    struct evdev* evdev = minor >= EVDEV_MINOR_BASE && minor < EVDEV_MINOR_BASE + EVDEV_MINORS
                        ? evdevs[minor - EVDEV_MINOR_BASE] : NULL;

    if (evdev) {
        struct input_dev* dev = evdev->handle.dev;

        __atomic_add_fetch(&evdev->count, 1, __ATOMIC_RELAXED);
        client->evdev = evdev;

        u64 flags = lock_acquire_irqsave(&dev->event_lock);
        list_add_tail(&client->node, &evdev->clients);
        lock_release_irqrestore(&dev->event_lock, flags);
    }

    mutex_unlock(&evdev_mutex);

    if (!evdev) {
        kfree(client);
        return -ENODEV;
    }

    file->private_data = client;

    return 0;
}

static void evdev_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct evdev_client* client = file->private_data;
    struct evdev* evdev = client->evdev;

    mutex_lock(&evdev_mutex);
    release_grab(client);

    // The device may be gone, and its lock with it
    if (!evdev->gone) {
        u64 flags = lock_acquire_irqsave(&evdev->handle.dev->event_lock);
        list_del(&client->node);
        lock_release_irqrestore(&evdev->handle.dev->event_lock, flags);
    }

    mutex_unlock(&evdev_mutex);
    evdev_put(evdev);
    kfree(client);
}

// 32-bit programs have a shorter time in front of events
static usize event_size(void) {
    return in_ia32_syscall() ? sizeof(struct input_event_data) - 8 : sizeof(struct input_event_data);
}

static void write_event(void* to, const struct input_event_data* event) {
    if (!in_ia32_syscall()) {
        *(struct input_event_data*)to = *event;
        return;
    }

    u32 time[2] = { event->sec, event->usec };

    memcpy(to, time, sizeof(time));
    memcpy((u8*)to + sizeof(time), &event->type, 8);
}

static ssize_t evdev_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct evdev_client* client = file->private_data;
    struct evdev* evdev = client->evdev;
    usize size = event_size();
    usize done = 0;

    if (count && count < size) return -EINVAL;

    for (;;) {
        if (evdev->gone || client->revoked) return -ENODEV;
        if (client->packet == client->tail && (file->flags & O_NONBLOCK)) return -EAGAIN;
        if (!count) return 0;

        mutex_lock(&evdev_mutex);

        while (!evdev->gone && (done + 1) * size <= count) {
            u64 flags = lock_acquire_irqsave(&evdev->handle.dev->event_lock);
            bool ready = client->packet != client->tail;

            if (ready)
                write_event((u8*)buf + done++ * size, &client->buffer[client->tail++ % BUFFER_EVENTS]);

            lock_release_irqrestore(&evdev->handle.dev->event_lock, flags);

            if (!ready) break;
        }

        mutex_unlock(&evdev_mutex);

        if (done) return done * size;
        if (file->flags & O_NONBLOCK) continue;

        int error = wait_event_interruptible(evdev->wait, client->packet != client->tail || evdev->gone ||
                                                          client->revoked);
        if (error) return error;
    }
}

static ssize_t evdev_write(struct file* file, const void* buf, usize count, off_t* pos) {
    (void)pos;

    struct evdev_client* client = file->private_data;
    struct evdev* evdev = client->evdev;
    usize size = event_size();
    usize done = 0;

    if (count && count < size) return -EINVAL;

    mutex_lock(&evdev_mutex);

    bool usable = !evdev->gone && !client->revoked;

    for (; usable && (done + 1) * size <= count; done++) {
        struct { u16 type, code; i32 value; } event;

        // The time in front is ignored
        memcpy(&event, (const u8*)buf + (done + 1) * size - sizeof(event), sizeof(event));
        input_inject_event(&evdev->handle, event.type, event.code, event.value);
    }

    mutex_unlock(&evdev_mutex);

    return usable ? (ssize_t)(done * size) : -ENODEV;
}

static short evdev_poll(struct file* file, poll_table_t* table) {
    struct evdev_client* client = file->private_data;
    struct evdev* evdev = client->evdev;

    poll_wait(file, &evdev->wait, table);

    short mask = evdev->gone || client->revoked ? POLLHUP | POLLERR : POLLOUT | POLLWRNORM;

    if (client->packet != client->tail)
        mask |= POLLIN | POLLRDNORM;

    return mask;
}

static int put_bytes(void* arg, const void* data, usize size, usize room) {
    if (size > room)
        size = room;

    return copy_to_user(arg, data, size) ? -EFAULT : (int)size;
}

static int put_text(void* arg, cstr text, usize room) {
    return text ? put_bytes(arg, text, strlen(text) + 1, room) : -ENOENT;
}

static int put_event_bits(struct input_dev* dev, u32 type, void* arg, usize room) {
    static const u64 none[BITS_TO_LONGS(KEY_CNT)];

    switch (type) {
    case 0:      return put_bytes(arg, dev->evbit, sizeof(dev->evbit), room);
    case EV_KEY: return put_bytes(arg, dev->keybit, sizeof(dev->keybit), room);
    case EV_REL: return put_bytes(arg, dev->relbit, sizeof(dev->relbit), room);
    case EV_ABS: return put_bytes(arg, dev->absbit, sizeof(dev->absbit), room);
    case EV_MSC: return put_bytes(arg, dev->mscbit, sizeof(dev->mscbit), room);
    case EV_LED: return put_bytes(arg, dev->ledbit, sizeof(dev->ledbit), room);
    case EV_SND:
    case EV_SW:  return put_bytes(arg, none, 8, room);
    case EV_FF:  return put_bytes(arg, none, 16, room);
    default:     return -EINVAL;
    }
}

// Copies state that interrupts change
static int put_state(struct input_dev* dev, const u64* bits, usize size, void* arg, usize room) {
    u64 copy[BITS_TO_LONGS(KEY_CNT)];
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    memcpy(copy, bits, size);
    lock_release_irqrestore(&dev->event_lock, flags);

    return put_bytes(arg, copy, size, room);
}

static int sized_ioctl(struct input_dev* dev, u32 cmd, void* arg) {
    u32 nr = IOC_NR(cmd);
    usize size = IOC_SIZE(cmd);
    static const u64 none;

    if (IOC_TYPE(cmd) != 'E' || IOC_DIR(cmd) != IOC_READ) return -EINVAL;

    switch (nr) {
    case 0x06: return put_text(arg, dev->name, size);
    case 0x07: return put_text(arg, dev->phys, size);
    case 0x08: return put_text(arg, dev->uniq, size);
    case 0x09: return put_bytes(arg, &none, sizeof(none), size); // properties
    case 0x18: return put_state(dev, dev->key, sizeof(dev->key), arg, size);
    case 0x19: return put_state(dev, dev->led, sizeof(dev->led), arg, size);
    case 0x1A:
    case 0x1B: return put_bytes(arg, &none, sizeof(none), size); // sounds, switches
    }

    if (nr >= 0x20 && nr < 0x20 + EV_CNT) return put_event_bits(dev, nr - 0x20, arg, size);

    if (nr >= 0x40 && nr < 0x40 + ABS_CNT) {
        if (!dev->absinfo) return -EINVAL;

        struct input_absinfo info = dev->absinfo[nr - 0x40];

        return put_bytes(arg, &info, sizeof(info), size) < 0 ? -EFAULT : 0;
    }

    return -EINVAL;
}

static int do_ioctl(struct evdev_client* client, u32 cmd, void* arg) {
    struct evdev* evdev = client->evdev;
    struct input_dev* dev = evdev->handle.dev;
    int numbers[2];

    switch (cmd) {
    case EVIOCGVERSION:
        return put_user(EV_VERSION, (int*)arg);
    case EVIOCGID:
        return copy_to_user(arg, &dev->id, sizeof(dev->id)) ? -EFAULT : 0;
    case EVIOCGREP:
        if (!test_bit(EV_REP, dev->evbit)) return -ENOSYS;

        return copy_to_user(arg, dev->rep, sizeof(dev->rep)) ? -EFAULT : 0;
    case EVIOCSREP:
        if (!test_bit(EV_REP, dev->evbit)) return -ENOSYS;
        if (copy_from_user(numbers, arg, sizeof(numbers))) return -EFAULT;

        input_inject_event(&evdev->handle, EV_REP, REP_DELAY, numbers[0]);
        input_inject_event(&evdev->handle, EV_REP, REP_PERIOD, numbers[1]);
        return 0;
    case EVIOCGRAB:
        if (!arg) {
            if (evdev->grab != client) return -EINVAL;

            release_grab(client);
            return 0;
        }

        if (evdev->grab) return -EBUSY;

        numbers[0] = input_grab_device(&evdev->handle);

        if (!numbers[0])
            evdev->grab = client;

        return numbers[0];
    case EVIOCREVOKE:
        if (arg) return -EINVAL;

        client->revoked = true;
        release_grab(client);
        wake_up_poll(&evdev->wait, POLLHUP | POLLERR);
        return 0;
    case EVIOCSCLOCKID:
        if (copy_from_user(numbers, arg, sizeof(int))) return -EFAULT;
        if (numbers[0] != CLOCK_REALTIME && numbers[0] != CLOCK_MONOTONIC && numbers[0] != CLOCK_BOOTTIME)
            return -EINVAL;

        client->clock = numbers[0];
        return 0;
    default:
        return sized_ioctl(dev, cmd, arg);
    }
}

static int evdev_ioctl(struct file* file, u64 cmd, void* arg) {
    struct evdev_client* client = file->private_data;

    mutex_lock(&evdev_mutex);
    int result = client->evdev->gone || client->revoked ? -ENODEV : do_ioctl(client, cmd, arg);
    mutex_unlock(&evdev_mutex);

    return result;
}

static const struct file_operations evdev_fops = {
    .open = evdev_open,
    .release = evdev_release,
    .read = evdev_read,
    .write = evdev_write,
    .poll = evdev_poll,
    .ioctl = evdev_ioctl,
};

static int evdev_init(void) {
    return input_register_handler(&evdev_handler);
}

subsys_initcall(evdev_init);
