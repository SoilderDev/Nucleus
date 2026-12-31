#include "internal.h"
#include <generated/version.h>

// Cards, their files in /dev/snd, and /proc/asound

#define SNDRV_MINOR_DEVICES 32
#define SLOTS_USED ((struct snd_card*)1)    // taken, but not registered yet

static mutex_t cards_lock = MUTEX_INIT;
static struct snd_card* cards[SNDRV_CARDS];

static mutex_t minors_lock = MUTEX_INIT;
static struct snd_minor* minors[SNDRV_MINORS];

struct proc_dir_entry* snd_proc_root;

// Cards --------------------------------------------------------------------------------------

static ssize_t id_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sprintf(buf, "%s\n", container_of(dev, struct snd_card, card_dev)->id);
}

static ssize_t number_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sprintf(buf, "%d\n", container_of(dev, struct snd_card, card_dev)->number);
}

DEVICE_ATTR_RO(id);
DEVICE_ATTR_RO(number);

static const struct attribute* const card_attrs[] = { &dev_attr_id.attr, &dev_attr_number.attr, NULL };
static const struct attribute_group card_group = { .attrs = card_attrs };
static const struct attribute_group* const card_groups[] = { &card_group, NULL };

static ssize_t pcm_class_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)dev;
    (void)attr;

    return sprintf(buf, "generic\n");
}

DEVICE_ATTR_RO(pcm_class);

static mode_t pcm_visible(struct kobject* kobj, const struct attribute* attr, int index) {
    (void)index;

    return strstr(container_of(kobj, struct device, kobj)->name, "/pcmC") ? attr->mode : 0;
}

// Programs look there which devices are for sound, and not a modem
static const struct attribute* const pcm_attrs[] = { &dev_attr_pcm_class.attr, NULL };
static const struct attribute_group pcm_group = { .is_visible = pcm_visible, .attrs = pcm_attrs };
static const struct attribute_group* const sound_groups[] = { &pcm_group, NULL };

struct device_class sound_class = { .name = "sound", .mode = 0660, .dev_groups = sound_groups };

struct snd_card* snd_card_ref(int number) {
    struct snd_card* card = NULL;

    mutex_lock(&cards_lock);

    if (number >= 0 && number < SNDRV_CARDS && cards[number] && cards[number] != SLOTS_USED) {
        card = cards[number];
        get_device(&card->card_dev);
    }

    mutex_unlock(&cards_lock);

    return card;
}

void snd_card_unref(struct snd_card* card) {
    if (card)
        put_device(&card->card_dev);
}

// Nobody has it any more
static void card_release(struct device* dev) {
    struct snd_card* card = container_of(dev, struct snd_card, card_dev);
    struct completion* done = card->release_completion;

    while (!list_empty(&card->devices)) {
        struct snd_device* device = list_entry(card->devices.prev, struct snd_device, node);

        list_del(&device->node);

        if (device->ops->dev_free)
            device->ops->dev_free(device);

        kfree(device);
    }

    if (card->private_free)
        card->private_free(card);

    kfree(card);

    if (done)
        complete(done);
}

int snd_card_new(struct device* parent, int index, cstr id, usize extra, struct snd_card** out) {
    usize size = (sizeof(struct snd_card) + 15) & ~15UL;
    struct snd_card* card = kzalloc(size + extra);

    if (!card) return -ENOMEM;

    mutex_lock(&cards_lock);

    for (int i = 0; index < 0 && i < SNDRV_CARDS; i++) {
        if (!cards[i])
            index = i;
    }

    int error = index < 0 || index >= SNDRV_CARDS ? -ENODEV : cards[index] ? -EBUSY : 0;

    if (!error)
        cards[index] = SLOTS_USED;

    mutex_unlock(&cards_lock);

    if (error) {
        kfree(card);
        return error;
    }

    card->number = index;
    card->private_data = extra ? (u8*)card + size : NULL;
    strncpy(card->id, id ? id : "", sizeof(card->id) - 1);
    INIT_LIST_HEAD(&card->devices);
    INIT_LIST_HEAD(&card->controls);
    INIT_LIST_HEAD(&card->ctl_files);
    mutex_init(&card->controls_lock);
    lock_init(&card->ctl_files_lock);

    snprintf(card->card_dev.name, sizeof(card->card_dev.name), "card%d", index);
    card->card_dev.cls = &sound_class;
    card->card_dev.parent = parent;
    card->card_dev.release = card_release;
    card->card_dev.groups = card_groups;
    device_initialize(&card->card_dev);

    error = snd_ctl_create(card);

    if (error) {
        snd_card_free(card);
        return error;
    }

    *out = card;

    return 0;
}

int snd_device_new(struct snd_card* card, enum snd_device_type type, void* data, const struct snd_device_ops* ops) {
    struct snd_device* device = kzalloc(sizeof(*device));

    if (!device) return -ENOMEM;

    *device = (struct snd_device) { .card = card, .type = type, .device_data = data, .ops = ops };
    list_add_tail(&device->node, &card->devices);

    return 0;
}

static bool is_id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static bool id_taken(const struct snd_card* card, cstr id) {
    for (int i = 0; i < SNDRV_CARDS; i++) {
        if (cards[i] && cards[i] != SLOTS_USED && cards[i] != card && !strcmp(cards[i]->id, id)) return true;
    }

    // Names of other files in /proc/asound
    return !strncmp(id, "card", 4) || !strcmp(id, "version") || !strcmp(id, "devices") || !strcmp(id, "pcm") ||
           !strcmp(id, "timers");
}

// Without an id, the last word of the name becomes one. The caller holds cards_lock.
static void choose_id(struct snd_card* card) {
    char base[sizeof(card->id)] = "";
    cstr from = card->id;
    usize length = 0;

    if (!*from) {
        cstr space = strrchr(card->shortname, ' ');

        from = space ? space + 1 : card->shortname;
    }

    for (; *from && length < sizeof(base) - 1; from++) {
        if (is_id_char(*from))
            base[length++] = *from;
    }

    base[length] = 0;

    if (!length)
        strcpy(base, "Default");

    strcpy(card->id, base);

    for (int i = 1; id_taken(card, card->id); i++)
        snprintf(card->id, sizeof(card->id), "%.12s_%d", base, i);
}

static void show_card_id(struct seq_file* m, void* data) {
    seq_printf(m, "%s\n", ((struct snd_card*)data)->id);
}

int snd_card_register(struct snd_card* card) {
    struct snd_device* device;
    char name[16];

    if (card->registered) return 0;

    mutex_lock(&cards_lock);
    choose_id(card);
    mutex_unlock(&cards_lock);

    int error = device_add(&card->card_dev);

    if (error) {
        card->card_dev.parent = NULL;
        return error;
    }

    card->registered = true;
    snprintf(name, sizeof(name), "card%d", card->number);
    card->proc = proc_mkdir(name, snd_proc_root);
    card->proc_link = proc_symlink(card->id, snd_proc_root, name);
    proc_create_single_data("id", 0, card->proc, show_card_id, card);

    list_for_each_entry(device, &card->devices, node) {
        error = device->ops->dev_register ? device->ops->dev_register(device) : 0;

        if (error) return error;

        device->registered = true;
    }

    mutex_lock(&cards_lock);
    cards[card->number] = card;
    mutex_unlock(&cards_lock);
    pr_info("snd: card %d: %s\n", card->number, card->longname);

    return 0;
}

void snd_card_disconnect(struct snd_card* card) {
    struct snd_device* device;

    mutex_lock(&cards_lock);

    bool again = card->shutdown;

    // Not while a control is being used
    mutex_lock(&card->controls_lock);
    __atomic_store_n(&card->shutdown, true, __ATOMIC_RELEASE);
    mutex_unlock(&card->controls_lock);

    if (!again)
        cards[card->number] = NULL;

    mutex_unlock(&cards_lock);

    if (again) return;

    list_for_each_entry_reverse(device, &card->devices, node) {
        if (device->registered && device->ops->dev_disconnect)
            device->ops->dev_disconnect(device);

        device->registered = false;
    }

    proc_remove(card->proc_link);
    proc_remove(card->proc);

    // This drops a reference, but it is still needed
    if (card->registered) {
        get_device(&card->card_dev);
        device_unregister(&card->card_dev);
    } else {
        card->card_dev.parent = NULL;
    }
}

void snd_card_free_when_closed(struct snd_card* card) {
    if (!card) return;

    snd_card_disconnect(card);
    snd_card_unref(card);
}

void snd_card_free(struct snd_card* card) {
    struct completion done;

    if (!card) return;

    init_completion(&done);
    card->release_completion = &done;
    snd_card_free_when_closed(card);
    wait_for_completion(&done);
}

// Files --------------------------------------------------------------------------------------

// The usual number, or any other one if it is taken or there is none for this device
static int find_minor(int type, struct snd_card* card, int device) {
    if (type == SNDRV_MINOR_TIMER) return minors[type] ? -EBUSY : type;

    int minor = card->number * SNDRV_MINOR_DEVICES + type + device;

    if (device < SNDRV_FIXED_DEVICES && !minors[minor]) return minor;
    if (type == SNDRV_MINOR_CONTROL) return -EBUSY;

    for (minor = SNDRV_MINORS - 1; minor > SNDRV_MINOR_TIMER; minor--) {
        // Those for controls are kept
        if (!minors[minor] && minor % SNDRV_MINOR_DEVICES) return minor;
    }

    return -EBUSY;
}

int snd_register_device(int type, struct snd_card* card, int device, const struct file_operations* fops,
                        void* private_data, cstr name, struct device** out) {
    struct snd_minor* entry = kzalloc(sizeof(*entry));

    if (!entry) return -ENOMEM;

    *entry = (struct snd_minor) { type, device, fops, private_data, card, NULL };

    mutex_lock(&minors_lock);

    int minor = find_minor(type, card, device);

    if (minor < 0) {
        mutex_unlock(&minors_lock);
        kfree(entry);
        return minor;
    }

    minors[minor] = entry;
    entry->dev = device_create(&sound_class, card ? &card->card_dev : NULL, MKDEV(SND_MAJOR, minor), private_data,
                               "snd/%s", name);

    if (!entry->dev)
        minors[minor] = NULL;

    *out = entry->dev;
    mutex_unlock(&minors_lock);

    if (!*out) {
        kfree(entry);
        return -ENOMEM;
    }

    return 0;
}

void snd_unregister_device(struct device* dev) {
    if (!dev) return;

    mutex_lock(&minors_lock);

    u32 minor = MINOR(dev->devt);
    struct snd_minor* entry = minors[minor];

    minors[minor] = NULL;
    device_unregister(dev);
    mutex_unlock(&minors_lock);
    kfree(entry);
}

static int snd_open(struct inode* inode, struct file* file) {
    u32 number = MINOR(inode->rdev);
    struct snd_card* card = NULL;
    int error = -ENODEV;

    mutex_lock(&minors_lock);

    struct snd_minor* entry = number < SNDRV_MINORS ? minors[number] : NULL;

    if (entry) {
        file->f_op = entry->fops;
        file->private_data = entry->private_data;
        card = entry->card;
        error = 0;

        if (card)
            get_device(&card->card_dev);
    }

    mutex_unlock(&minors_lock);

    if (!error)
        error = file->f_op->open(inode, file);
    if (error)
        snd_card_unref(card);

    return error;
}

static const struct file_operations snd_fops = { .open = snd_open };

// /proc/asound -------------------------------------------------------------------------------

static void show_version(struct seq_file* m, void* data) {
    (void)data;

    seq_printf(m, "Advanced Linux Sound Architecture Driver Version k%s.\n", VER_STRING);
}

static void show_cards(struct seq_file* m, void* data) {
    (void)data;

    bool any = false;

    for (int i = 0; i < SNDRV_CARDS; i++) {
        struct snd_card* card = snd_card_ref(i);

        if (!card) continue;

        any = true;
        seq_printf(m, "%2d [%-15s]: %s - %s\n", i, card->id, card->driver, card->shortname);
        seq_printf(m, "                      %s\n", card->longname);
        snd_card_unref(card);
    }

    if (!any)
        seq_puts(m, "--- no soundcards ---\n");
}

static cstr type_name(int type) {
    switch (type) {
    case SNDRV_MINOR_CONTROL:      return "control";
    case SNDRV_MINOR_TIMER:        return "timer";
    case SNDRV_MINOR_PCM_PLAYBACK: return "digital audio playback";
    default:                       return "digital audio capture";
    }
}

static void show_devices(struct seq_file* m, void* data) {
    (void)data;

    mutex_lock(&minors_lock);

    for (int i = 0; i < SNDRV_MINORS; i++) {
        struct snd_minor* entry = minors[i];

        if (!entry) continue;

        if (!entry->card)
            seq_printf(m, "%3d:        : %s\n", i, type_name(entry->type));
        else if (entry->type == SNDRV_MINOR_CONTROL)
            seq_printf(m, "%3d: [%2d]   : %s\n", i, entry->card->number, type_name(entry->type));
        else
            seq_printf(m, "%3d: [%2d-%2d]: %s\n", i, entry->card->number, entry->device, type_name(entry->type));
    }

    mutex_unlock(&minors_lock);
}

static int sound_init(void) {
    int major = register_chrdev(SND_MAJOR, "alsa", &snd_fops, NULL);

    if (major < 0) return major;

    snd_proc_root = proc_mkdir("asound", NULL);
    proc_create_single_data("version", 0, snd_proc_root, show_version, NULL);
    proc_create_single_data("cards", 0, snd_proc_root, show_cards, NULL);
    proc_create_single_data("devices", 0, snd_proc_root, show_devices, NULL);

    return 0;
}

subsys_initcall(sound_init);
