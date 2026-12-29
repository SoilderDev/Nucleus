#ifndef _SOUND_TIMER_H
#define _SOUND_TIMER_H

#include <nucleus/sound/core.h>

// /dev/snd/timer: programs wait for the ticks of a clock, such as the periods of a stream.
// dmix in alsa-lib needs it, which mixes the sound of several programs.

struct snd_timer {
    struct list_head list;
    int tmr_class;
    struct snd_card* card;          // NULL for global ones
    int tmr_device, tmr_subdevice;
    char id[64], name[80];
    u64 resolution;                 // ns between two ticks
    int (*start)(struct snd_timer* timer);  // somebody waits; both can be NULL
    void (*stop)(struct snd_timer* timer);
    void* private_data;
    struct list_head instances;     // all that have selected it
    u32 running;
};

int snd_timer_register(struct snd_timer* timer);    // the driver fills in the rest before
void snd_timer_unregister(struct snd_timer* timer);
void snd_timer_interrupt(struct snd_timer* timer, u32 ticks);   // in any context
void snd_timer_notify(struct snd_timer* timer, int event, i64 time);

#endif // _SOUND_TIMER_H
