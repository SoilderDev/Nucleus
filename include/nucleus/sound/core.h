#ifndef _SOUND_CORE_H
#define _SOUND_CORE_H

#include <nucleus/dev/device.h>
#include <nucleus/fs/proc_fs.h>
#include <nucleus/sound/asound.h>
#include <nucleus/util/completion.h>
#include <nucleus/util/list.h>
#include <nucleus/util/mutex.h>

// Sound cards, as in ALSA. A card has components: always one for controls, and usually
// streams (PCM). A driver makes the card, adds what it has, and registers all of it at once.

#define SND_MAJOR      116
#define SNDRV_CARDS    8
#define SNDRV_MINORS   256
#define SNDRV_MINOR_DEVICES 32      // numbers that belong to a card
#define SNDRV_FIXED_DEVICES 8       // of a kind, that always have the same number
#define SNDRV_PCM_DEVICES 32        // of a card

enum snd_device_type { SNDRV_DEV_CONTROL, SNDRV_DEV_PCM, SNDRV_DEV_TIMER };

struct snd_card {
    int number;
    char id[16];                    // short and unique, such as "Card"
    char driver[16];
    char shortname[32];
    char longname[80];
    char mixername[80];
    char components[128];
    void* private_data;
    void (*private_free)(struct snd_card* card);    // nobody uses the card any more

    struct list_head devices;       // struct snd_device
    bool registered;
    bool shutdown;                  // the hardware is gone

    mutex_t controls_lock;
    struct list_head controls;      // struct snd_kcontrol
    u32 last_numid, controls_count;
    usize user_ctl_size;            // memory for controls that programs have made
    spinlock_t ctl_files_lock;
    struct list_head ctl_files;

    struct device card_dev;         // "cardN". Whoever uses the card has a reference to it.
    struct device* ctl_dev;
    struct completion* release_completion;
    struct proc_dir_entry* proc;    // /proc/asound/cardN
    struct proc_dir_entry* proc_link;
};

static inline bool snd_card_gone(const struct snd_card* card) {
    return __atomic_load_n(&card->shutdown, __ATOMIC_ACQUIRE);
}

// What a card consists of. Things are registered in the order they were made, and freed in
// the reverse one.
struct snd_device;

struct snd_device_ops {
    void (*dev_free)(struct snd_device* device);
    int (*dev_register)(struct snd_device* device);
    void (*dev_disconnect)(struct snd_device* device);
};

struct snd_device {
    struct list_head node;
    struct snd_card* card;
    enum snd_device_type type;
    bool registered;
    void* device_data;
    const struct snd_device_ops* ops;
};

int snd_device_new(struct snd_card* card, enum snd_device_type type, void* data, const struct snd_device_ops* ops);

// `parent` is the hardware. An index of -1 takes the first free number. `extra` bytes with
// zeros are added for the driver, at card->private_data.
int snd_card_new(struct device* parent, int index, cstr id, usize extra, struct snd_card** out);
int snd_card_register(struct snd_card* card);
// The hardware is gone: open streams are closed, programs get errors from now on, and after
// this no function of the driver is called any more, except private_free.
void snd_card_disconnect(struct snd_card* card);
// Disconnects it, and frees it when the last program has closed it. The first one waits.
void snd_card_free(struct snd_card* card);
void snd_card_free_when_closed(struct snd_card* card);

struct snd_card* snd_card_ref(int number);      // or NULL
void snd_card_unref(struct snd_card* card);

// Files in /dev/snd. open() finds them by their minor, with a reference to the card.
struct snd_minor {
    int type, device;
    const struct file_operations* fops;
    void* private_data;
    struct snd_card* card;
    struct device* dev;
};

enum {
    SNDRV_MINOR_CONTROL = 0, SNDRV_MINOR_TIMER = 33, SNDRV_MINOR_PCM_PLAYBACK = 16, SNDRV_MINOR_PCM_CAPTURE = 24,
};

// open() has the reference to the card then, and release() has to drop it
int snd_register_device(int type, struct snd_card* card, int device, const struct file_operations* fops,
                        void* private_data, cstr name, struct device** out);
void snd_unregister_device(struct device* dev);

static inline struct snd_timespec snd_ns_to_timespec(i64 ns) {
    return (struct snd_timespec) { ns / 1000000000, ns % 1000000000 };
}

extern struct proc_dir_entry* snd_proc_root;    // /proc/asound

#endif // _SOUND_CORE_H
