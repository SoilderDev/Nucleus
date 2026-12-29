#include "internal.h"

// /dev/snd/controlC*: the controls of a card, and messages when one changes

#define MAX_CONTROLS     1028           // that one call may add
#define MAX_USER_MEMORY  (8U << 20)     // of one card
#define MAX_TLV          (128U << 10)
#define MAX_NAMES        (64U << 10)
#define MAX_ITEMS        1024
#define IEC958_SIZE      176

struct ctl_event {
    struct list_head node;
    struct snd_ctl_elem_id id;
    u32 mask;
};

struct snd_ctl_file {
    struct list_head node;
    struct snd_card* card;
    pid_t pid;
    int prefer_subdevice;
    bool subscribed;
    struct list_head events;            // protected by card->ctl_files_lock
    wait_queue_head_t wait;
};

// A control that a program has made, such as a volume that is done in software. It is only a
// place for a value.
struct user_element {
    struct snd_ctl_elem_info info;
    struct snd_card* card;
    u32 count, size;                    // of the values of one
    u8* values;
    u32* tlv;
    u32 tlv_size;
    char* names;                        // of items, one after the other
    usize memory;                       // of it all, for the limit
};

// Controls -----------------------------------------------------------------------------------

struct snd_kcontrol* snd_ctl_new1(const struct snd_kcontrol_new* template, void* private_data) {
    u32 count = template->count ? template->count : 1;

    if (count > MAX_CONTROLS) return NULL;

    struct snd_kcontrol* control = kzalloc(sizeof(*control) + count * sizeof(control->vd[0]));

    if (!control) return NULL;

    INIT_LIST_HEAD(&control->list);
    control->count = count;
    control->id.iface = template->iface;
    control->id.device = template->device;
    control->id.subdevice = template->subdevice;
    control->id.index = template->index;
    strncpy(control->id.name, template->name, sizeof(control->id.name) - 1);
    control->info = template->info;
    control->get = template->get;
    control->put = template->put;
    control->tlv.p = template->tlv.p;
    control->private_value = template->private_value;
    control->private_data = private_data;

    for (u32 i = 0; i < count; i++)
        control->vd[i].access = template->access ? template->access : SNDRV_CTL_ELEM_ACCESS_READWRITE;

    return control;
}

void snd_ctl_free_one(struct snd_kcontrol* control) {
    if (!control) return;

    if (control->private_free)
        control->private_free(control);

    kfree(control);
}

static struct snd_ctl_elem_id element_id(const struct snd_kcontrol* control, u32 offset) {
    struct snd_ctl_elem_id id = control->id;

    id.numid += offset;
    id.index += offset;

    return id;
}

// The caller holds controls_lock, here and in most functions below
static struct snd_kcontrol* find_numid(struct snd_card* card, u32 numid) {
    struct snd_kcontrol* control;

    list_for_each_entry(control, &card->controls, list) {
        if (numid - control->id.numid < control->count) return control;
    }

    return NULL;
}

static struct snd_kcontrol* find_id(struct snd_card* card, const struct snd_ctl_elem_id* id) {
    struct snd_kcontrol* control;

    if (id->numid) return find_numid(card, id->numid);

    list_for_each_entry(control, &card->controls, list) {
        const struct snd_ctl_elem_id* own = &control->id;

        if (own->iface == id->iface && own->device == id->device && own->subdevice == id->subdevice &&
            id->index - own->index < control->count && !strncmp(own->name, id->name, sizeof(id->name)))
            return control;
    }

    return NULL;
}

static int add_locked(struct snd_card* card, struct snd_kcontrol* control) {
    for (u32 i = 0; i < control->count; i++) {
        struct snd_ctl_elem_id id = element_id(control, i);

        id.numid = 0;

        if (find_id(card, &id)) return -EBUSY;
    }

    if (card->last_numid + control->count < card->last_numid || control->id.index + control->count < control->count)
        return -ENOMEM;

    control->card = card;
    control->id.numid = card->last_numid + 1;
    card->last_numid += control->count;
    card->controls_count += control->count;
    list_add_tail(&control->list, &card->controls);

    return 0;
}

static void remove_locked(struct snd_card* card, struct snd_kcontrol* control) {
    list_del(&control->list);
    card->controls_count -= control->count;

    for (u32 i = 0; i < control->count; i++) {
        struct snd_ctl_elem_id id = element_id(control, i);

        snd_ctl_notify(card, SNDRV_CTL_EVENT_MASK_REMOVE, &id);
    }

    snd_ctl_free_one(control);
}

static void notify_all(struct snd_card* card, struct snd_kcontrol* control, u32 mask) {
    for (u32 i = 0; i < control->count; i++) {
        struct snd_ctl_elem_id id = element_id(control, i);

        snd_ctl_notify(card, mask, &id);
    }
}

int snd_ctl_add(struct snd_card* card, struct snd_kcontrol* control) {
    if (!control) return -ENOMEM;

    mutex_lock(&card->controls_lock);

    int error = add_locked(card, control);

    if (!error)
        notify_all(card, control, SNDRV_CTL_EVENT_MASK_ADD);

    mutex_unlock(&card->controls_lock);

    if (error) {
        pr_err("snd: card %d: cannot add the control \"%s\": %d\n", card->number, control->id.name, error);
        snd_ctl_free_one(control);
    }

    return error;
}

int snd_ctl_remove(struct snd_card* card, struct snd_kcontrol* control) {
    mutex_lock(&card->controls_lock);
    remove_locked(card, control);
    mutex_unlock(&card->controls_lock);

    return 0;
}

void snd_ctl_notify(struct snd_card* card, u32 mask, const struct snd_ctl_elem_id* id) {
    struct snd_ctl_file* ctl;
    u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);

    list_for_each_entry(ctl, &card->ctl_files, node) {
        struct ctl_event* event;
        bool known = false;

        if (!ctl->subscribed) continue;

        list_for_each_entry(event, &ctl->events, node) {
            if (event->id.numid == id->numid) {
                event->mask |= mask;
                known = true;
                break;
            }
        }

        if (!known) {
            event = kmalloc(sizeof(*event));

            if (!event) continue;

            event->id = *id;
            event->mask = mask;
            list_add_tail(&event->node, &ctl->events);
        }

        wake_up_poll(&ctl->wait, POLLIN | POLLRDNORM);
    }

    lock_release_irqrestore(&card->ctl_files_lock, flags);
}

int snd_ctl_boolean_mono_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    (void)control;

    info->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
    info->count = 1;
    info->value.integer.max = 1;

    return 0;
}

int snd_ctl_boolean_stereo_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    snd_ctl_boolean_mono_info(control, info);
    info->count = 2;

    return 0;
}

int snd_ctl_enum_info(struct snd_ctl_elem_info* info, u32 channels, u32 items, const cstr names[]) {
    info->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
    info->count = channels;
    info->value.enumerated.items = items;

    if (!items) return 0;

    if (info->value.enumerated.item >= items)
        info->value.enumerated.item = items - 1;

    strncpy(info->value.enumerated.name, names[info->value.enumerated.item], sizeof(info->value.enumerated.name) - 1);

    return 0;
}

// What programs do with them ----------------------------------------------------------------

static int elem_list(struct snd_card* card, struct snd_ctl_elem_list* arg) {
    struct snd_ctl_elem_list list;
    struct snd_kcontrol* control;
    struct snd_ctl_elem_id* ids = NULL;

    if (copy_from_user(&list, arg, sizeof(list))) return -EFAULT;

    if (list.space > 65536)
        list.space = 65536;

    if (list.space) {
        ids = kcalloc(list.space, sizeof(*ids));

        if (!ids) return -ENOMEM;
    }

    u32 skip = list.offset;

    list.used = 0;
    mutex_lock(&card->controls_lock);
    list.count = card->controls_count;

    list_for_each_entry(control, &card->controls, list) {
        for (u32 i = 0; i < control->count && list.used < list.space; i++) {
            if (skip)
                skip--;
            else
                ids[list.used++] = element_id(control, i);
        }
    }

    mutex_unlock(&card->controls_lock);

    int error = copy_to_user(list.pids, ids, list.used * sizeof(*ids)) || copy_to_user(arg, &list, sizeof(list))
              ? -EFAULT : 0;

    kfree(ids);

    return error;
}

static int get_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info, struct snd_ctl_file* ctl) {
    u32 offset = snd_ctl_get_ioff(control, &info->id);
    struct snd_kcontrol_volatile* vd = &control->vd[offset];

    info->access = 0;

    int error = control->info(control, info);

    if (error < 0) return error;

    info->id = element_id(control, offset);
    info->access = vd->access & ~SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK;
    info->owner = vd->owner ? vd->owner->pid : -1;

    if (vd->owner)
        info->access |= SNDRV_CTL_ELEM_ACCESS_LOCK | (vd->owner == ctl ? SNDRV_CTL_ELEM_ACCESS_OWNER : 0);

    return 0;
}

static int elem_info(struct snd_ctl_file* ctl, struct snd_ctl_elem_info* arg) {
    struct snd_ctl_elem_info info;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;

    u32 item = info.value.enumerated.item;

    memset(&info.value, 0, sizeof(info.value));
    info.value.enumerated.item = item;

    mutex_lock(&ctl->card->controls_lock);

    struct snd_kcontrol* control = find_id(ctl->card, &info.id);
    int error = snd_card_gone(ctl->card) ? -ENODEV : control ? get_info(control, &info, ctl) : -ENOENT;

    mutex_unlock(&ctl->card->controls_lock);

    if (error) return error;

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

// Drivers can rely on values between the limits
static int check_values(struct snd_kcontrol* control, const struct snd_ctl_elem_value* value) {
    struct snd_ctl_elem_info info = { .id = value->id };
    int error = control->info(control, &info);

    if (error < 0) return error;

    for (u32 i = 0; i < info.count; i++) {
        bool good = true;

        switch (info.type) {
        case SNDRV_CTL_ELEM_TYPE_BOOLEAN:
            good = i < 128 && value->value.integer[i] >= 0 && value->value.integer[i] <= 1;
            break;
        case SNDRV_CTL_ELEM_TYPE_INTEGER:
            good = i < 128 && value->value.integer[i] >= info.value.integer.min &&
                   value->value.integer[i] <= info.value.integer.max;
            break;
        case SNDRV_CTL_ELEM_TYPE_INTEGER64:
            good = i < 64 && value->value.integer64[i] >= info.value.integer64.min &&
                   value->value.integer64[i] <= info.value.integer64.max;
            break;
        case SNDRV_CTL_ELEM_TYPE_ENUMERATED:
            good = i < 128 && value->value.enumerated[i] < info.value.enumerated.items;
            break;
        }

        if (!good) return -EINVAL;
    }

    return 0;
}

static int do_read(struct snd_ctl_file* ctl, struct snd_ctl_elem_value* value) {
    struct snd_kcontrol* control = find_id(ctl->card, &value->id);

    if (!control) return -ENOENT;

    u32 offset = snd_ctl_get_ioff(control, &value->id);

    if (!(control->vd[offset].access & SNDRV_CTL_ELEM_ACCESS_READ) || !control->get) return -EPERM;

    value->id = element_id(control, offset);
    memset(&value->value, 0, sizeof(value->value));

    int error = control->get(control, value);

    return error < 0 ? error : 0;
}

static int do_write(struct snd_ctl_file* ctl, struct snd_ctl_elem_value* value) {
    struct snd_kcontrol* control = find_id(ctl->card, &value->id);

    if (!control) return -ENOENT;

    u32 offset = snd_ctl_get_ioff(control, &value->id);
    struct snd_kcontrol_volatile* vd = &control->vd[offset];

    if (!(vd->access & SNDRV_CTL_ELEM_ACCESS_WRITE) || !control->put || (vd->owner && vd->owner != ctl)) return -EPERM;

    value->id = element_id(control, offset);

    int result = check_values(control, value);

    if (!result)
        result = control->put(control, value);
    if (result > 0)
        snd_ctl_notify(ctl->card, SNDRV_CTL_EVENT_MASK_VALUE, &value->id);

    return result < 0 ? result : 0;
}

static int elem_value(struct snd_ctl_file* ctl, struct snd_ctl_elem_value* arg,
                      int (*action)(struct snd_ctl_file*, struct snd_ctl_elem_value*)) {
    struct snd_ctl_elem_value* value = kmalloc(sizeof(*value));

    if (!value) return -ENOMEM;

    int result = copy_from_user(value, arg, sizeof(*value)) ? -EFAULT : 0;

    if (!result) {
        mutex_lock(&ctl->card->controls_lock);
        result = snd_card_gone(ctl->card) ? -ENODEV : action(ctl, value);
        mutex_unlock(&ctl->card->controls_lock);
    }

    if (result >= 0 && copy_to_user(arg, value, sizeof(*value)))
        result = -EFAULT;

    kfree(value);

    return result;
}

static int elem_lock(struct snd_ctl_file* ctl, const struct snd_ctl_elem_id* arg, bool lock) {
    struct snd_ctl_elem_id id;
    int error = 0;

    if (copy_from_user(&id, arg, sizeof(id))) return -EFAULT;

    mutex_lock(&ctl->card->controls_lock);

    struct snd_kcontrol* control = find_id(ctl->card, &id);

    if (control) {
        struct snd_kcontrol_volatile* vd = &control->vd[snd_ctl_get_ioff(control, &id)];

        if (lock)
            error = vd->owner ? -EBUSY : 0;
        else
            error = !vd->owner ? -EINVAL : vd->owner != ctl ? -EPERM : 0;

        if (!error)
            vd->owner = lock ? ctl : NULL;
    } else {
        error = -ENOENT;
    }

    mutex_unlock(&ctl->card->controls_lock);

    return error;
}

static int do_tlv(struct snd_ctl_file* ctl, const struct snd_ctl_tlv* header, u32* data, int op) {
    static const u32 needed[] = { SNDRV_CTL_ELEM_ACCESS_TLV_READ, SNDRV_CTL_ELEM_ACCESS_TLV_WRITE,
                                  SNDRV_CTL_ELEM_ACCESS_TLV_COMMAND };
    struct snd_kcontrol* control = find_numid(ctl->card, header->numid);

    if (!control) return -ENOENT;

    struct snd_ctl_elem_id id = element_id(control, header->numid - control->id.numid);
    struct snd_kcontrol_volatile* vd = &control->vd[id.numid - control->id.numid];

    if (!(vd->access & needed[op]) || !control->tlv.p) return -ENXIO;

    if (vd->access & SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK) {
        if (op != SNDRV_CTL_TLV_OP_READ && vd->owner && vd->owner != ctl) return -EPERM;

        int result = control->tlv.c(control, op, header->length, data);

        if (result > 0)
            snd_ctl_notify(ctl->card, SNDRV_CTL_EVENT_MASK_TLV, &id);

        return result < 0 ? result : 0;
    }

    if (op != SNDRV_CTL_TLV_OP_READ) return -ENXIO;

    u32 size = 8 + control->tlv.p[1];

    if (header->length < size) return -ENOMEM;

    return copy_to_user(data, control->tlv.p, size) ? -EFAULT : 0;
}

static int elem_tlv(struct snd_ctl_file* ctl, struct snd_ctl_tlv* arg, int op) {
    struct snd_ctl_tlv header;

    if (copy_from_user(&header, arg, sizeof(header))) return -EFAULT;
    if (header.length < 8 || !header.numid) return -EINVAL;

    mutex_lock(&ctl->card->controls_lock);

    int result = snd_card_gone(ctl->card) ? -ENODEV : do_tlv(ctl, &header, arg->tlv, op);

    mutex_unlock(&ctl->card->controls_lock);

    return result;
}

// Controls made by programs -----------------------------------------------------------------

static int user_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    const struct user_element* user = control->private_data;
    u32 item = info->value.enumerated.item;

    info->type = user->info.type;
    info->count = user->info.count;
    info->value = user->info.value;

    if (user->info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
        cstr name = user->names;

        if (item >= info->value.enumerated.items)
            item = info->value.enumerated.items - 1;

        for (u32 i = 0; i < item; i++)
            name += strlen(name) + 1;

        info->value.enumerated.item = item;
        strncpy(info->value.enumerated.name, name, sizeof(info->value.enumerated.name) - 1);
    }

    return 0;
}

static int user_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    const struct user_element* user = control->private_data;

    memcpy(&value->value, user->values + snd_ctl_get_ioff(control, &value->id) * user->size, user->size);

    return 0;
}

static int user_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct user_element* user = control->private_data;
    u8* own = user->values + snd_ctl_get_ioff(control, &value->id) * user->size;

    if (!memcmp(own, &value->value, user->size)) return 0;

    memcpy(own, &value->value, user->size);

    return 1;
}

static int user_tlv(struct snd_kcontrol* control, int op, u32 size, u32* tlv) {
    struct user_element* user = control->private_data;

    if (op == SNDRV_CTL_TLV_OP_READ) {
        if (!user->tlv_size) return -ENXIO;
        if (size < user->tlv_size) return -ENOSPC;

        return copy_to_user(tlv, user->tlv, user->tlv_size) ? -EFAULT : 0;
    }

    if (op != SNDRV_CTL_TLV_OP_WRITE) return -ENXIO;
    if (size > MAX_TLV) return -EINVAL;
    if (user->card->user_ctl_size + size > MAX_USER_MEMORY) return -ENOMEM;

    u32* data = kmalloc(size);

    if (!data) return -ENOMEM;

    if (copy_from_user(data, tlv, size)) {
        kfree(data);
        return -EFAULT;
    }

    bool same = user->tlv_size == size && !memcmp(user->tlv, data, size);

    if (same) {
        kfree(data);
        return 0;
    }

    if (!user->tlv) {
        for (u32 i = 0; i < control->count; i++)
            control->vd[i].access |= SNDRV_CTL_ELEM_ACCESS_TLV_READ;

        notify_all(user->card, control, SNDRV_CTL_EVENT_MASK_INFO);
    }

    kfree(user->tlv);
    user->card->user_ctl_size += size - user->tlv_size;
    user->memory += size - user->tlv_size;
    user->tlv = data;
    user->tlv_size = size;

    return 1;
}

static void user_free(struct user_element* user) {
    user->card->user_ctl_size -= user->memory;
    kfree(user->values);
    kfree(user->tlv);
    kfree(user->names);
    kfree(user);
}

static void user_control_free(struct snd_kcontrol* control) {
    user_free(control->private_data);
}

static int read_names(struct user_element* user) {
    u32 length = user->info.value.enumerated.names_length;
    u32 items = user->info.value.enumerated.items;

    if (!items || items > MAX_ITEMS || !length || length > MAX_NAMES) return -EINVAL;

    user->names = kmalloc(length);

    if (!user->names) return -ENOMEM;
    if (copy_from_user(user->names, (void*)user->info.value.enumerated.names_ptr, length)) return -EFAULT;

    cstr name = user->names;
    usize left = length;

    for (u32 i = 0; i < items; i++) {
        usize size = strnlen(name, left);

        if (!size || size >= 64 || size == left) return -EINVAL;

        name += size + 1;
        left -= size + 1;
    }

    user->info.value.enumerated.names_ptr = 0;

    return 0;
}

static int remove_user(struct snd_ctl_file* ctl, struct snd_ctl_elem_id* id) {
    struct snd_kcontrol* control = find_id(ctl->card, id);

    if (!control) return -ENOENT;
    if (!(control->vd[0].access & SNDRV_CTL_ELEM_ACCESS_USER)) return -EINVAL;

    for (u32 i = 0; i < control->count; i++) {
        if (control->vd[i].owner && control->vd[i].owner != ctl) return -EBUSY;
    }

    remove_locked(ctl->card, control);

    return 0;
}

static int add_user(struct snd_ctl_file* ctl, struct snd_ctl_elem_info* info, bool replace) {
    // Of one value, and how many there can be
    static const struct { u32 size, max; } types[] = {
        [SNDRV_CTL_ELEM_TYPE_BOOLEAN]    = { sizeof(long), 128 },
        [SNDRV_CTL_ELEM_TYPE_INTEGER]    = { sizeof(long), 128 },
        [SNDRV_CTL_ELEM_TYPE_ENUMERATED] = { sizeof(u32), 128 },
        [SNDRV_CTL_ELEM_TYPE_BYTES]      = { 1, 512 },
        [SNDRV_CTL_ELEM_TYPE_IEC958]     = { IEC958_SIZE, 1 },
        [SNDRV_CTL_ELEM_TYPE_INTEGER64]  = { sizeof(i64), 64 },
    };
    struct snd_card* card = ctl->card;
    u32 count = info->owner ? info->owner : 1;
    u32 access = info->access ? info->access : SNDRV_CTL_ELEM_ACCESS_READWRITE;

    if (!info->id.name[0] || !memchr(info->id.name, 0, sizeof(info->id.name))) return -EINVAL;
    if (count > MAX_CONTROLS) return -ENOMEM;
    if (info->type < SNDRV_CTL_ELEM_TYPE_BOOLEAN || info->type > SNDRV_CTL_ELEM_TYPE_INTEGER64) return -EINVAL;
    if (!info->count || info->count > types[info->type].max) return -EINVAL;

    if (replace) {
        int error = remove_user(ctl, &info->id);

        if (error) return error;
    }

    access &= SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_INACTIVE | SNDRV_CTL_ELEM_ACCESS_TLV_WRITE;

    if (access & SNDRV_CTL_ELEM_ACCESS_TLV_WRITE)
        access |= SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK;

    struct user_element* user = kzalloc(sizeof(*user));

    if (!user) return -ENOMEM;

    user->info = *info;
    user->card = card;
    user->size = types[info->type].size * info->count;

    if (info->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN)
        user->info.value.integer.min = 0, user->info.value.integer.max = 1, user->info.value.integer.step = 0;

    usize memory = sizeof(*user) + (usize)user->size * count;

    if (info->type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
        memory += info->value.enumerated.names_length;

    int error = memory + card->user_ctl_size > MAX_USER_MEMORY ? -ENOMEM : 0;

    if (!error) {
        user->memory = memory;
        card->user_ctl_size += memory;
        user->values = kzalloc((usize)user->size * count);
        error = !user->values ? -ENOMEM : info->type == SNDRV_CTL_ELEM_TYPE_ENUMERATED ? read_names(user) : 0;
    }

    struct snd_kcontrol_new template = {
        .iface = info->id.iface, .device = info->id.device, .subdevice = info->id.subdevice, .name = info->id.name,
        .index = info->id.index, .access = access | SNDRV_CTL_ELEM_ACCESS_USER, .count = count,
        .info = user_info, .get = user_get, .put = user_put, .tlv.c = user_tlv,
    };
    struct snd_kcontrol* control = error ? NULL : snd_ctl_new1(&template, user);

    if (!control) {
        user_free(user);
        return error ? error : -ENOMEM;
    }

    control->private_free = user_control_free;
    error = add_locked(card, control);

    if (error) {
        snd_ctl_free_one(control);
        return error;
    }

    // Others have to wait until it is set up
    for (u32 i = 0; i < count; i++)
        control->vd[i].owner = ctl;

    notify_all(card, control, SNDRV_CTL_EVENT_MASK_ADD);
    info->id = control->id;

    return 0;
}

static int elem_add(struct snd_ctl_file* ctl, struct snd_ctl_elem_info* arg, bool replace) {
    struct snd_ctl_elem_info info;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;

    mutex_lock(&ctl->card->controls_lock);

    int error = snd_card_gone(ctl->card) ? -ENODEV : add_user(ctl, &info, replace);

    mutex_unlock(&ctl->card->controls_lock);

    if (error) return error;

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int elem_remove(struct snd_ctl_file* ctl, struct snd_ctl_elem_id* arg) {
    struct snd_ctl_elem_id id;

    if (copy_from_user(&id, arg, sizeof(id))) return -EFAULT;

    mutex_lock(&ctl->card->controls_lock);

    int error = remove_user(ctl, &id);

    mutex_unlock(&ctl->card->controls_lock);

    return error;
}

// Files -------------------------------------------------------------------------------------

static int ctl_open(struct inode* inode, struct file* file) {
    (void)inode;

    struct snd_card* card = file->private_data;
    struct snd_ctl_file* ctl = kzalloc(sizeof(*ctl));

    if (!ctl) return -ENOMEM;

    ctl->card = card;
    ctl->pid = current->tgid;
    ctl->prefer_subdevice = -1;
    INIT_LIST_HEAD(&ctl->events);
    init_waitqueue_head(&ctl->wait);

    u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);
    list_add_tail(&ctl->node, &card->ctl_files);
    lock_release_irqrestore(&card->ctl_files_lock, flags);
    file->private_data = ctl;

    return 0;
}

// The caller holds ctl_files_lock
static void drop_events(struct snd_ctl_file* ctl) {
    while (!list_empty(&ctl->events)) {
        struct ctl_event* event = list_entry(ctl->events.next, struct ctl_event, node);

        list_del(&event->node);
        kfree(event);
    }
}

static void ctl_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct snd_ctl_file* ctl = file->private_data;
    struct snd_card* card = ctl->card;
    struct snd_kcontrol* control;
    u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);

    list_del(&ctl->node);
    drop_events(ctl);
    lock_release_irqrestore(&card->ctl_files_lock, flags);

    mutex_lock(&card->controls_lock);

    list_for_each_entry(control, &card->controls, list) {
        for (u32 i = 0; i < control->count; i++) {
            if (control->vd[i].owner == ctl)
                control->vd[i].owner = NULL;
        }
    }

    mutex_unlock(&card->controls_lock);
    kfree(ctl);
    snd_card_unref(card);
}

static ssize_t ctl_read(struct file* file, void* buf, usize count, off_t* pos) {
    (void)pos;

    struct snd_ctl_file* ctl = file->private_data;
    struct snd_card* card = ctl->card;
    struct snd_ctl_event* out = buf;
    usize done = 0;

    if (!ctl->subscribed) return -EBADFD;
    if (count < sizeof(*out)) return -EINVAL;

    for (;;) {
        u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);

        while (!list_empty(&ctl->events) && (done + 1) * sizeof(*out) <= count) {
            struct ctl_event* event = list_entry(ctl->events.next, struct ctl_event, node);

            out[done++] = (struct snd_ctl_event) { SNDRV_CTL_EVENT_ELEM, event->mask, event->id };
            list_del(&event->node);
            kfree(event);
        }

        lock_release_irqrestore(&card->ctl_files_lock, flags);

        if (done) return done * sizeof(*out);
        if (snd_card_gone(card)) return -ENODEV;
        if (file->flags & O_NONBLOCK) return -EAGAIN;

        int error = wait_event_interruptible(ctl->wait, !list_empty(&ctl->events) || snd_card_gone(card));

        if (error) return error;
    }
}

static short ctl_poll(struct file* file, poll_table_t* table) {
    struct snd_ctl_file* ctl = file->private_data;

    poll_wait(file, &ctl->wait, table);

    short mask = snd_card_gone(ctl->card) ? POLLERR | POLLNVAL : 0;

    if (ctl->subscribed && !list_empty(&ctl->events))
        mask |= POLLIN | POLLRDNORM;

    return mask;
}

static int card_info(struct snd_card* card, struct snd_ctl_card_info* arg) {
    struct snd_ctl_card_info info = { .card = card->number };

    strcpy(info.id, card->id);
    strcpy(info.driver, card->driver);
    strcpy(info.name, card->shortname);
    strcpy(info.longname, card->longname);
    strcpy(info.mixername, card->mixername);
    strcpy(info.components, card->components);

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static int subscribe(struct snd_ctl_file* ctl, int* arg) {
    int value;

    if (get_user(value, arg)) return -EFAULT;
    if (value < 0) return put_user((int)ctl->subscribed, arg);

    u64 flags = lock_acquire_irqsave(&ctl->card->ctl_files_lock);

    if (!value)
        drop_events(ctl);

    ctl->subscribed = value;
    lock_release_irqrestore(&ctl->card->ctl_files_lock, flags);

    return 0;
}

static int ctl_ioctl(struct file* file, u64 cmd, void* arg) {
    struct snd_ctl_file* ctl = file->private_data;

    if (snd_card_gone(ctl->card)) return -ENODEV;

    switch (cmd) {
    case SNDRV_CTL_IOCTL_PVERSION:         return put_user((int)SNDRV_CTL_VERSION, (int*)arg);
    case SNDRV_CTL_IOCTL_CARD_INFO:        return card_info(ctl->card, arg);
    case SNDRV_CTL_IOCTL_ELEM_LIST:        return elem_list(ctl->card, arg);
    case SNDRV_CTL_IOCTL_ELEM_INFO:        return elem_info(ctl, arg);
    case SNDRV_CTL_IOCTL_ELEM_READ:        return elem_value(ctl, arg, do_read);
    case SNDRV_CTL_IOCTL_ELEM_WRITE:       return elem_value(ctl, arg, do_write);
    case SNDRV_CTL_IOCTL_ELEM_LOCK:        return elem_lock(ctl, arg, true);
    case SNDRV_CTL_IOCTL_ELEM_UNLOCK:      return elem_lock(ctl, arg, false);
    case SNDRV_CTL_IOCTL_ELEM_ADD:         return elem_add(ctl, arg, false);
    case SNDRV_CTL_IOCTL_ELEM_REPLACE:     return elem_add(ctl, arg, true);
    case SNDRV_CTL_IOCTL_ELEM_REMOVE:      return elem_remove(ctl, arg);
    case SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS: return subscribe(ctl, arg);
    case SNDRV_CTL_IOCTL_TLV_READ:         return elem_tlv(ctl, arg, SNDRV_CTL_TLV_OP_READ);
    case SNDRV_CTL_IOCTL_TLV_WRITE:        return elem_tlv(ctl, arg, SNDRV_CTL_TLV_OP_WRITE);
    case SNDRV_CTL_IOCTL_TLV_COMMAND:      return elem_tlv(ctl, arg, SNDRV_CTL_TLV_OP_CMD);
    case SNDRV_CTL_IOCTL_POWER_STATE:      return put_user((int)SNDRV_CTL_POWER_D0, (int*)arg);
    default:                               return snd_pcm_control_ioctl(ctl->card, &ctl->prefer_subdevice, cmd, arg);
    }
}

int snd_ctl_get_preferred_subdevice(struct snd_card* card) {
    struct snd_ctl_file* ctl;
    int found = -1;
    u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);

    list_for_each_entry(ctl, &card->ctl_files, node) {
        if (ctl->pid == current->tgid && ctl->prefer_subdevice != -1)
            found = ctl->prefer_subdevice;
    }

    lock_release_irqrestore(&card->ctl_files_lock, flags);

    return found;
}

static const struct file_operations ctl_fops = {
    .open = ctl_open, .release = ctl_release, .read = ctl_read, .poll = ctl_poll, .ioctl = ctl_ioctl,
};

static int ctl_dev_register(struct snd_device* device) {
    struct snd_card* card = device->card;
    char name[16];

    snprintf(name, sizeof(name), "controlC%d", card->number);

    return snd_register_device(SNDRV_MINOR_CONTROL, card, 0, &ctl_fops, card, name, &card->ctl_dev);
}

static void ctl_dev_disconnect(struct snd_device* device) {
    struct snd_card* card = device->card;
    struct snd_ctl_file* ctl;

    snd_unregister_device(card->ctl_dev);
    card->ctl_dev = NULL;

    u64 flags = lock_acquire_irqsave(&card->ctl_files_lock);

    list_for_each_entry(ctl, &card->ctl_files, node)
        wake_up_poll(&ctl->wait, POLLIN | POLLERR | POLLNVAL);

    lock_release_irqrestore(&card->ctl_files_lock, flags);
}

static void ctl_dev_free(struct snd_device* device) {
    while (!list_empty(&device->card->controls))
        snd_ctl_remove(device->card, list_entry(device->card->controls.next, struct snd_kcontrol, list));
}

int snd_ctl_create(struct snd_card* card) {
    static const struct snd_device_ops ops = { ctl_dev_free, ctl_dev_register, ctl_dev_disconnect };

    return snd_device_new(card, SNDRV_DEV_CONTROL, card, &ops);
}
