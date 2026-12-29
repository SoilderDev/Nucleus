#ifndef _SOUND_INTERNAL_H
#define _SOUND_INTERNAL_H

#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/uaccess.h>
#include <nucleus/fs/poll.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/sound/control.h>
#include <nucleus/sound/pcm.h>
#include <nucleus/time/timer.h>

extern struct device_class sound_class;

// control.c
int snd_ctl_create(struct snd_card* card);
int snd_ctl_get_preferred_subdevice(struct snd_card* card);     // for this process, or -1

// pcm.c
int snd_pcm_control_ioctl(struct snd_card* card, int* prefer_subdevice, u64 cmd, void* arg);
int snd_pcm_info_user(struct snd_pcm_substream* substream, struct snd_pcm_info* arg);
int snd_pcm_attach_substream(struct snd_pcm* pcm, int stream, struct file* file, struct snd_pcm_substream** out);
void snd_pcm_detach_substream(struct snd_pcm_substream* substream);

// pcm_native.c
extern const struct file_operations snd_pcm_fops[SNDRV_PCM_STREAM_COUNT];
void snd_pcm_disconnect_substream(struct snd_pcm_substream* substream);
void snd_pcm_group_init(struct snd_pcm_group* group);
int snd_pcm_start(struct snd_pcm_substream* substream);
int snd_pcm_stop(struct snd_pcm_substream* substream, int state);
int snd_pcm_drain_done(struct snd_pcm_substream* substream);

// pcm_params.c
int snd_pcm_hw_refine(struct snd_pcm_runtime* runtime, struct snd_pcm_hw_params* params);
int snd_pcm_hw_choose(struct snd_pcm_runtime* runtime, struct snd_pcm_hw_params* params);
int snd_pcm_hw_constraints_init(struct snd_pcm_runtime* runtime);
int snd_pcm_hw_constraints_complete(struct snd_pcm_runtime* runtime);

// pcm_lib.c
int snd_pcm_update_hw_ptr(struct snd_pcm_substream* substream, bool in_interrupt);
int snd_pcm_update_state(struct snd_pcm_substream* substream);
int snd_pcm_apply_appl_ptr(struct snd_pcm_substream* substream, snd_pcm_uframes_t appl_ptr);
void snd_pcm_playback_silence(struct snd_pcm_substream* substream, snd_pcm_uframes_t new_hw_ptr);
i64 snd_pcm_now(const struct snd_pcm_runtime* runtime);
// `buf` is one address, or an array of one per channel. Without `user`, it belongs to the kernel.
snd_pcm_sframes_t snd_pcm_lib_xfer(struct snd_pcm_substream* substream, void* buf, bool user, bool interleaved,
                                   snd_pcm_uframes_t frames, bool nonblock);

#endif // _SOUND_INTERNAL_H
