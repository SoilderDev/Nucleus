#ifndef _INPUT_H
#define _INPUT_H

#include <nucleus/dev/device.h>
#include <nucleus/input/input_codes.h>
#include <nucleus/time/timer.h>

// Keyboards, mice and the like. Drivers register an input_dev and report events;
// handlers such as evdev and the console get the events of all devices.

#define INPUT_MAJOR 13

#define BITS_TO_LONGS(bits) (((bits) + 63) / 64)

struct input_id {
    u16 bustype, vendor, product, version;
};

struct input_absinfo {
    i32 value, minimum, maximum, fuzz, flat, resolution;
};

struct input_handle;

struct input_dev {
    // Set by the driver before it registers
    cstr name;
    cstr phys;
    cstr uniq;
    struct input_id id;
    u64 evbit[BITS_TO_LONGS(EV_CNT)];
    u64 keybit[BITS_TO_LONGS(KEY_CNT)];
    u64 relbit[BITS_TO_LONGS(REL_CNT)];
    u64 absbit[BITS_TO_LONGS(ABS_CNT)];
    u64 mscbit[BITS_TO_LONGS(MSC_CNT)];
    u64 ledbit[BITS_TO_LONGS(LED_CNT)];
    struct input_absinfo* absinfo;  // ABS_CNT of them, if there are any
    void* driver_data;
    // Output to the device, such as EV_LED. Called with event_lock held.
    int (*event)(struct input_dev* dev, u32 type, u32 code, int value);

    // State, protected by event_lock
    spinlock_t event_lock;
    u64 key[BITS_TO_LONGS(KEY_CNT)];
    u64 led[BITS_TO_LONGS(LED_CNT)];
    int rep[2];                     // REP_DELAY, REP_PERIOD in ms
    u32 repeat_key;
    struct timer_list timer;
    struct input_handle* grab;      // gets all events alone
    struct list_head handles;
    bool reported;                  // events since the last SYN_REPORT
    bool gone;

    int number;
    struct device* parent;          // set by the driver: the hardware, or NULL
    struct device* device;          // inputN
    struct list_head node;
};

struct input_handler {
    cstr name;
    // Returns whether it wants the device, and then calls input_register_handle()
    void (*connect)(struct input_handler* handler, struct input_dev* dev);
    void (*disconnect)(struct input_handle* handle);
    // Called with event_lock held, possibly in an interrupt
    void (*event)(struct input_handle* handle, u32 type, u32 code, int value);
    // Files in /dev/input, if it has some: they share a major number
    const struct file_operations* fops;
    u32 minor, minors;
    struct list_head node;
};

// Connects a handler with a device
struct input_handle {
    struct input_dev* dev;
    struct input_handler* handler;
    void* private_data;
    cstr name;
    struct list_head node;
};

static inline bool test_bit(u32 bit, const u64* bits) {
    return bits[bit / 64] >> (bit % 64) & 1;
}

static inline void set_bit(u32 bit, u64* bits) {
    bits[bit / 64] |= 1ULL << (bit % 64);
}

static inline void change_bit(u32 bit, u64* bits) {
    bits[bit / 64] ^= 1ULL << (bit % 64);
}

extern struct device_class input_class;

int input_register_device(struct input_dev* dev);
void input_unregister_device(struct input_dev* dev);

int input_register_handler(struct input_handler* handler);
void input_register_handle(struct input_handle* handle);
void input_unregister_handle(struct input_handle* handle);

// Makes a handle the only one that gets events, or stops that
int input_grab_device(struct input_handle* handle);
void input_release_device(struct input_handle* handle);

// Reports an event. Events that belong together end with input_sync(). Events
// that change nothing, or that the device does not claim to have, are dropped.
void input_event(struct input_dev* dev, u32 type, u32 code, int value);

// The same from a handler, which is ignored while another one has grabbed the
// device
void input_inject_event(struct input_handle* handle, u32 type, u32 code, int value);

static inline void input_report_key(struct input_dev* dev, u32 code, int value) {
    input_event(dev, EV_KEY, code, value ? 1 : 0);
}

static inline void input_report_rel(struct input_dev* dev, u32 code, int value) {
    input_event(dev, EV_REL, code, value);
}

static inline void input_report_abs(struct input_dev* dev, u32 code, int value) {
    input_event(dev, EV_ABS, code, value);
}

static inline void input_sync(struct input_dev* dev) {
    input_event(dev, EV_SYN, SYN_REPORT, 0);
}

// /proc/bus/input/devices
struct seq_file;
void input_seq_show(struct seq_file* m);

#endif // _INPUT_H
