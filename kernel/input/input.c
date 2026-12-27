#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/input/input.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>

#define REPEAT_DELAY  250
#define REPEAT_PERIOD 33

#define BITS_TEXT (BITS_TO_LONGS(KEY_CNT) * 17 + 1)     // the largest set of bits as text

static mutex_t input_mutex = MUTEX_INIT;    // the lists of devices and handlers
static LIST_HEAD(devices);
static LIST_HEAD(handlers);
static int next_number = 0;

// Hands an event to the handlers. The caller holds event_lock.
static void pass_event(struct input_dev* dev, u32 type, u32 code, int value) {
    struct input_handle* handle;

    if (dev->grab) {
        dev->grab->handler->event(dev->grab, type, code, value);
        return;
    }

    list_for_each_entry(handle, &dev->handles, node)
        handle->handler->event(handle, type, code, value);
}

static void start_repeat(struct input_dev* dev, u32 code) {
    if (!test_bit(EV_REP, dev->evbit) || !dev->rep[REP_DELAY] || !dev->rep[REP_PERIOD]) return;

    dev->repeat_key = code;
    mod_timer(&dev->timer, timer_ticks() + dev->rep[REP_DELAY]);
}

static void repeat_key(struct timer_list* timer) {
    struct input_dev* dev = list_entry(timer, struct input_dev, timer);
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    if (!dev->gone && test_bit(dev->repeat_key, dev->key) && test_bit(dev->repeat_key, dev->keybit)) {
        pass_event(dev, EV_KEY, dev->repeat_key, 2);
        pass_event(dev, EV_SYN, SYN_REPORT, 1);

        if (dev->rep[REP_PERIOD])
            mod_timer(&dev->timer, timer_ticks() + dev->rep[REP_PERIOD]);
    }

    lock_release_irqrestore(&dev->event_lock, flags);
}

static bool handle_key(struct input_dev* dev, u32 code, int value) {
    if (code >= KEY_CNT || !test_bit(code, dev->keybit)) return false;
    if (value == 2) return true;
    if (test_bit(code, dev->key) == !!value) return false;

    change_bit(code, dev->key);

    if (value)
        start_repeat(dev, code);
    else if (dev->repeat_key == code)
        del_timer(&dev->timer);

    return true;
}

// Updates the state of the device. Returns whether the event is news.
static bool update_state(struct input_dev* dev, u32 type, u32 code, int* value) {
    switch (type) {
    case EV_SYN:
        // Nothing to end if all events were old news
        return code == SYN_REPORT && dev->reported;
    case EV_KEY:
        return handle_key(dev, code, *value);
    case EV_REL:
        return code < REL_CNT && test_bit(code, dev->relbit) && *value;
    case EV_ABS:
        if (code >= ABS_CNT || !test_bit(code, dev->absbit) || !dev->absinfo) return false;
        if (dev->absinfo[code].value == *value) return false;

        dev->absinfo[code].value = *value;
        return true;
    case EV_MSC:
        return code < MSC_CNT && test_bit(code, dev->mscbit);
    case EV_LED:
        if (code >= LED_CNT || !test_bit(code, dev->ledbit) || test_bit(code, dev->led) == !!*value) return false;

        change_bit(code, dev->led);

        if (dev->event)
            dev->event(dev, type, code, *value);
        return true;
    case EV_REP:
        if (code > REP_PERIOD || *value < 0 || dev->rep[code] == *value) return false;

        dev->rep[code] = *value;
        return true;
    default:
        return false;
    }
}

static void event_locked(struct input_dev* dev, u32 type, u32 code, int value) {
    if (dev->gone || type >= EV_CNT || !test_bit(type, dev->evbit)) return;

    if (!update_state(dev, type, code, &value)) return;

    dev->reported = type != EV_SYN;
    pass_event(dev, type, code, value);
}

void input_event(struct input_dev* dev, u32 type, u32 code, int value) {
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    event_locked(dev, type, code, value);
    lock_release_irqrestore(&dev->event_lock, flags);
}

void input_inject_event(struct input_handle* handle, u32 type, u32 code, int value) {
    struct input_dev* dev = handle->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    if (!dev->grab || dev->grab == handle)
        event_locked(dev, type, code, value);

    lock_release_irqrestore(&dev->event_lock, flags);
}

int input_grab_device(struct input_handle* handle) {
    struct input_dev* dev = handle->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);
    int result = 0;

    if (dev->grab)
        result = -EBUSY;
    else
        dev->grab = handle;

    lock_release_irqrestore(&dev->event_lock, flags);

    return result;
}

void input_release_device(struct input_handle* handle) {
    struct input_dev* dev = handle->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    if (dev->grab == handle)
        dev->grab = NULL;

    lock_release_irqrestore(&dev->event_lock, flags);
}

void input_register_handle(struct input_handle* handle) {
    struct input_dev* dev = handle->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    list_add_tail(&handle->node, &dev->handles);
    lock_release_irqrestore(&dev->event_lock, flags);
}

void input_unregister_handle(struct input_handle* handle) {
    struct input_dev* dev = handle->dev;
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    if (dev->grab == handle)
        dev->grab = NULL;

    list_del(&handle->node);
    lock_release_irqrestore(&dev->event_lock, flags);
}

int input_register_handler(struct input_handler* handler) {
    struct input_dev* dev;

    mutex_lock(&input_mutex);
    list_add_tail(&handler->node, &handlers);

    list_for_each_entry(dev, &devices, node)
        handler->connect(handler, dev);

    mutex_unlock(&input_mutex);

    return 0;
}

// Bits as numbers, highest first. Returns the length.
static int format_bits(char* out, usize size, const u64* bits, u32 count) {
    int i = BITS_TO_LONGS(count) - 1;
    int length = 0;

    while (i > 0 && !bits[i])
        i--;

    for (; i >= 0; i--)
        length += snprintf(out + length, size - length, i ? "%llx " : "%llx", bits[i]);

    return length;
}

static void show_bits(struct seq_file* m, cstr name, const u64* bits, u32 count) {
    char text[BITS_TEXT];

    format_bits(text, sizeof(text), bits, count);
    seq_printf(m, "B: %s=%s\n", name, text);
}

// Files in /sys. Without input_mutex, as that is held while they are removed.

#define INPUT_ATTR(name, format, value)                                                         \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct input_dev* input = dev_get_drvdata(dev);                                         \
        (void)attr;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

#define INPUT_BITS_ATTR(name, bits, count)                                                      \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct input_dev* input = dev_get_drvdata(dev);                                         \
        (void)attr;                                                                             \
        int length = format_bits(buf, PAGE_SIZE, input->bits, count);                           \
        return length + sysfs_emit_at(buf, length, "\n");                                       \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

// Kinds of events that no device here has
#define NO_BITS_ATTR(name)                                                                      \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        (void)dev;                                                                              \
        (void)attr;                                                                             \
        return sysfs_emit(buf, "0\n");                                                          \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

INPUT_ATTR(name, "%s", input->name);
INPUT_ATTR(phys, "%s", input->phys ? input->phys : "");
INPUT_ATTR(uniq, "%s", input->uniq ? input->uniq : "");
INPUT_ATTR(bustype, "%04x", input->id.bustype);
INPUT_ATTR(vendor, "%04x", input->id.vendor);
INPUT_ATTR(product, "%04x", input->id.product);
INPUT_ATTR(version, "%04x", input->id.version);
INPUT_BITS_ATTR(ev, evbit, EV_CNT);
INPUT_BITS_ATTR(key, keybit, KEY_CNT);
INPUT_BITS_ATTR(rel, relbit, REL_CNT);
INPUT_BITS_ATTR(abs, absbit, ABS_CNT);
INPUT_BITS_ATTR(msc, mscbit, MSC_CNT);
INPUT_BITS_ATTR(led, ledbit, LED_CNT);
NO_BITS_ATTR(snd);
NO_BITS_ATTR(ff);
NO_BITS_ATTR(sw);
NO_BITS_ATTR(properties);

static const struct attribute* const input_attrs[] = {
    &dev_attr_name.attr, &dev_attr_phys.attr, &dev_attr_uniq.attr, &dev_attr_properties.attr, NULL
};
static const struct attribute* const id_attrs[] = {
    &dev_attr_bustype.attr, &dev_attr_vendor.attr, &dev_attr_product.attr, &dev_attr_version.attr, NULL
};
static const struct attribute* const capability_attrs[] = {
    &dev_attr_ev.attr, &dev_attr_key.attr, &dev_attr_rel.attr, &dev_attr_abs.attr, &dev_attr_msc.attr,
    &dev_attr_led.attr, &dev_attr_snd.attr, &dev_attr_ff.attr, &dev_attr_sw.attr, NULL
};

static const struct attribute_group input_group = { .attrs = input_attrs };
static const struct attribute_group id_group = { .name = "id", .attrs = id_attrs };
static const struct attribute_group capability_group = { .name = "capabilities", .attrs = capability_attrs };
static const struct attribute_group* const input_groups[] = { &input_group, &id_group, &capability_group, NULL };

// Only for inputN, not for what the handlers make below it
static usize input_uevent(struct device* dev, char* buf, usize size) {
    struct input_dev* input = dev_get_drvdata(dev);
    char bits[BITS_TEXT];

    if (dev->devt) return 0;

    usize pos = uevent_add(buf, 0, size, "PRODUCT=%x/%x/%x/%x", input->id.bustype, input->id.vendor,
                           input->id.product, input->id.version);

    pos = uevent_add(buf, pos, size, "NAME=\"%s\"", input->name);

    if (input->phys)
        pos = uevent_add(buf, pos, size, "PHYS=\"%s\"", input->phys);

    pos = uevent_add(buf, pos, size, "PROP=0");
    format_bits(bits, sizeof(bits), input->evbit, EV_CNT);
    pos = uevent_add(buf, pos, size, "EV=%s", bits);

    if (test_bit(EV_KEY, input->evbit)) {
        format_bits(bits, sizeof(bits), input->keybit, KEY_CNT);
        pos = uevent_add(buf, pos, size, "KEY=%s", bits);
    }

    if (test_bit(EV_REL, input->evbit)) {
        format_bits(bits, sizeof(bits), input->relbit, REL_CNT);
        pos = uevent_add(buf, pos, size, "REL=%s", bits);
    }

    if (test_bit(EV_ABS, input->evbit)) {
        format_bits(bits, sizeof(bits), input->absbit, ABS_CNT);
        pos = uevent_add(buf, pos, size, "ABS=%s", bits);
    }

    if (test_bit(EV_LED, input->evbit)) {
        format_bits(bits, sizeof(bits), input->ledbit, LED_CNT);
        pos = uevent_add(buf, pos, size, "LED=%s", bits);
    }

    return pos;
}

struct device_class input_class = { .name = "input", .mode = 0660, .uevent = input_uevent };

static void release_device(struct device* dev) {
    kfree(dev);
}

// The directory inputN, which has no file in /dev
static struct device* create_device(struct input_dev* input) {
    struct device* dev = kzalloc(sizeof(*dev));
    if (!dev) return NULL;

    snprintf(dev->name, sizeof(dev->name), "input%d", input->number);
    dev->cls = &input_class;
    dev->parent = input->parent;
    dev->groups = input_groups;
    dev->driver_data = input;
    dev->release = release_device;

    if (device_register(dev)) {
        put_device(dev);
        return NULL;
    }

    return dev;
}

int input_register_device(struct input_dev* dev) {
    struct input_handler* handler;

    if (!dev->name) return -EINVAL;

    lock_init(&dev->event_lock);
    INIT_LIST_HEAD(&dev->handles);
    timer_setup(&dev->timer, repeat_key);
    set_bit(EV_SYN, dev->evbit);

    if (!dev->rep[REP_DELAY] && !dev->rep[REP_PERIOD]) {
        dev->rep[REP_DELAY] = REPEAT_DELAY;
        dev->rep[REP_PERIOD] = REPEAT_PERIOD;
    }

    mutex_lock(&input_mutex);
    dev->number = next_number++;
    dev->device = create_device(dev);
    list_add_tail(&dev->node, &devices);

    list_for_each_entry(handler, &handlers, node)
        handler->connect(handler, dev);

    mutex_unlock(&input_mutex);

    pr_info("input: %s is input%d\n", dev->name, dev->number);

    return 0;
}

void input_unregister_device(struct input_dev* dev) {
    mutex_lock(&input_mutex);

    // Nobody should think that a key is held for ever
    u64 flags = lock_acquire_irqsave(&dev->event_lock);

    for (u32 code = 0; code < KEY_CNT; code++) {
        if (test_bit(code, dev->key))
            event_locked(dev, EV_KEY, code, 0);
    }

    event_locked(dev, EV_SYN, SYN_REPORT, 0);
    dev->gone = true;
    lock_release_irqrestore(&dev->event_lock, flags);
    del_timer_sync(&dev->timer);

    while (!list_empty(&dev->handles)) {
        struct input_handle* handle = list_entry(dev->handles.next, struct input_handle, node);

        handle->handler->disconnect(handle);
    }

    list_del(&dev->node);
    device_unregister(dev->device);
    dev->device = NULL;
    mutex_unlock(&input_mutex);
}

void input_seq_show(struct seq_file* m) {
    struct input_dev* dev;

    mutex_lock(&input_mutex);

    list_for_each_entry(dev, &devices, node) {
        struct input_handle* handle;
        char path[256];

        seq_printf(m, "I: Bus=%04x Vendor=%04x Product=%04x Version=%04x\n", dev->id.bustype, dev->id.vendor,
                   dev->id.product, dev->id.version);
        seq_printf(m, "N: Name=\"%s\"\n", dev->name);
        seq_printf(m, "P: Phys=%s\n", dev->phys ? dev->phys : "");
        seq_puts(m, "S: Sysfs=");

        if (dev->device && kobject_get_path(&dev->device->kobj, path, sizeof(path)) > 0)
            seq_puts(m, path);

        seq_putc(m, '\n');
        seq_printf(m, "U: Uniq=%s\n", dev->uniq ? dev->uniq : "");
        seq_puts(m, "H: Handlers=");

        list_for_each_entry(handle, &dev->handles, node)
            seq_printf(m, "%s ", handle->name);

        seq_puts(m, "\nB: PROP=0\n");
        show_bits(m, "EV", dev->evbit, EV_CNT);

        if (test_bit(EV_KEY, dev->evbit))
            show_bits(m, "KEY", dev->keybit, KEY_CNT);
        if (test_bit(EV_REL, dev->evbit))
            show_bits(m, "REL", dev->relbit, REL_CNT);
        if (test_bit(EV_ABS, dev->evbit))
            show_bits(m, "ABS", dev->absbit, ABS_CNT);
        if (test_bit(EV_MSC, dev->evbit))
            show_bits(m, "MSC", dev->mscbit, MSC_CNT);
        if (test_bit(EV_LED, dev->evbit))
            show_bits(m, "LED", dev->ledbit, LED_CNT);

        seq_putc(m, '\n');
    }

    mutex_unlock(&input_mutex);
}

// Gives a file in /dev/input to the handler that it belongs to
static int input_open(struct inode* inode, struct file* file) {
    u32 minor = MINOR(inode->rdev);
    const struct file_operations* fops = NULL;
    struct input_handler* handler;

    mutex_lock(&input_mutex);

    list_for_each_entry(handler, &handlers, node) {
        if (handler->fops && minor >= handler->minor && minor - handler->minor < handler->minors)
            fops = handler->fops;
    }

    mutex_unlock(&input_mutex);

    if (!fops) return -ENODEV;

    file->f_op = fops;

    return fops->open(inode, file);
}

static const struct file_operations input_fops = { .open = input_open };

static int input_init(void) {
    int result = register_chrdev(INPUT_MAJOR, "input", &input_fops, NULL);

    return result < 0 ? result : 0;
}

subsys_initcall(input_init);
