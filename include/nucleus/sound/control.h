#ifndef _SOUND_CONTROL_H
#define _SOUND_CONTROL_H

#include <nucleus/sound/core.h>

// Controls: values that programs such as alsamixer show and change. Their names follow
// rules, for example "Master Playback Volume" and "Master Playback Switch".

struct snd_kcontrol;

typedef int (*snd_kcontrol_info_t)(struct snd_kcontrol* control, struct snd_ctl_elem_info* info);
typedef int (*snd_kcontrol_get_t)(struct snd_kcontrol* control, struct snd_ctl_elem_value* value);
// 1 if this has changed something, 0 if not, or an error
typedef int (*snd_kcontrol_put_t)(struct snd_kcontrol* control, struct snd_ctl_elem_value* value);
// `op` is one of the values below; `tlv` belongs to the program
typedef int (*snd_kcontrol_tlv_t)(struct snd_kcontrol* control, int op, u32 size, u32* tlv);

enum { SNDRV_CTL_TLV_OP_READ, SNDRV_CTL_TLV_OP_WRITE, SNDRV_CTL_TLV_OP_CMD };

struct snd_kcontrol_new {
    int iface;                      // SNDRV_CTL_ELEM_IFACE_*
    u32 device, subdevice;
    cstr name;
    u32 index;
    u32 access;                     // 0: can be read and written
    u32 count;                      // of controls that only differ in the index; 0 is one
    snd_kcontrol_info_t info;
    snd_kcontrol_get_t get;
    snd_kcontrol_put_t put;
    union {
        snd_kcontrol_tlv_t c;       // with SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK
        const u32* p;
    } tlv;
    unsigned long private_value;
};

struct snd_ctl_file;

struct snd_kcontrol {
    struct list_head list;
    struct snd_card* card;
    struct snd_ctl_elem_id id;      // of the first one
    u32 count;
    snd_kcontrol_info_t info;
    snd_kcontrol_get_t get;
    snd_kcontrol_put_t put;
    union {
        snd_kcontrol_tlv_t c;
        const u32* p;
    } tlv;
    unsigned long private_value;
    void* private_data;
    void (*private_free)(struct snd_kcontrol* control);
    struct snd_kcontrol_volatile {
        struct snd_ctl_file* owner; // who has locked it
        u32 access;
    } vd[];
};

struct snd_kcontrol* snd_ctl_new1(const struct snd_kcontrol_new* template, void* private_data);
void snd_ctl_free_one(struct snd_kcontrol* control);        // only if it was not added
int snd_ctl_add(struct snd_card* card, struct snd_kcontrol* control);   // frees it if that fails
int snd_ctl_remove(struct snd_card* card, struct snd_kcontrol* control);
// Tells programs about a change. In any context.
void snd_ctl_notify(struct snd_card* card, u32 mask, const struct snd_ctl_elem_id* id);

// Which one of `count` controls is meant
static inline u32 snd_ctl_get_ioff(const struct snd_kcontrol* control, const struct snd_ctl_elem_id* id) {
    return id->numid ? id->numid - control->id.numid : id->index - control->id.index;
}

// info functions for switches and lists
int snd_ctl_boolean_mono_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info);
int snd_ctl_boolean_stereo_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info);
int snd_ctl_enum_info(struct snd_ctl_elem_info* info, u32 channels, u32 items, const cstr names[]);

// Volumes in 1/100 dB: `name` is an array for tlv.p
#define DECLARE_TLV_DB_SCALE(name, min, step, mute) \
    const u32 name[] = { SNDRV_CTL_TLVT_DB_SCALE, 8, (u32)(min), ((step) & 0xFFFF) | ((mute) ? 0x10000 : 0) }
#define DECLARE_TLV_DB_MINMAX(name, min, max) const u32 name[] = { SNDRV_CTL_TLVT_DB_MINMAX, 8, (u32)(min), (u32)(max) }

#endif // _SOUND_CONTROL_H
