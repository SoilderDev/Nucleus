#ifndef _SOUND_PCM_H
#define _SOUND_PCM_H

#include <nucleus/sound/core.h>
#include <nucleus/sound/timer.h>
#include <nucleus/util/rcu.h>
#include <nucleus/util/wait.h>

// Streams of samples. A PCM device can play, record or both, and each direction can have
// several substreams, for as many programs. Samples of all channels at one time are a frame.
//
// Both sides share a ring buffer. The program moves appl_ptr when it has written or read
// frames, and the driver tells where the hardware is, which moves hw_ptr. Both run up to
// `boundary`, a multiple of the buffer, so that a full buffer is not mistaken for an empty
// one. After each period, a part of the buffer, the hardware causes an interrupt.

#define SNDRV_PCM_RATE_5512       0x00000001
#define SNDRV_PCM_RATE_8000       0x00000002
#define SNDRV_PCM_RATE_11025      0x00000004
#define SNDRV_PCM_RATE_16000      0x00000008
#define SNDRV_PCM_RATE_22050      0x00000010
#define SNDRV_PCM_RATE_32000      0x00000020
#define SNDRV_PCM_RATE_44100      0x00000040
#define SNDRV_PCM_RATE_48000      0x00000080
#define SNDRV_PCM_RATE_64000      0x00000100
#define SNDRV_PCM_RATE_88200      0x00000200
#define SNDRV_PCM_RATE_96000      0x00000400
#define SNDRV_PCM_RATE_176400     0x00000800
#define SNDRV_PCM_RATE_192000     0x00001000
#define SNDRV_PCM_RATE_352800     0x00002000
#define SNDRV_PCM_RATE_384000     0x00004000
#define SNDRV_PCM_RATE_CONTINUOUS 0x40000000    // any between rate_min and rate_max
#define SNDRV_PCM_RATE_KNOT       0x80000000    // others, with a rule of the driver

#define SNDRV_PCM_FMTBIT(format) (1ULL << (format))

struct snd_pcm_substream;
struct snd_pcm_runtime;

// What the hardware can do
struct snd_pcm_hardware {
    u32 info;                       // SNDRV_PCM_INFO_*
    u64 formats;                    // SNDRV_PCM_FMTBIT()
    u32 rates, rate_min, rate_max;
    u32 channels_min, channels_max;
    usize buffer_bytes_max;
    usize period_bytes_min, period_bytes_max;
    u32 periods_min, periods_max;
    usize fifo_size;
};

enum {
    SNDRV_PCM_TRIGGER_STOP, SNDRV_PCM_TRIGGER_START, SNDRV_PCM_TRIGGER_PAUSE_PUSH, SNDRV_PCM_TRIGGER_PAUSE_RELEASE,
    SNDRV_PCM_TRIGGER_DRAIN,        // only with SNDRV_PCM_INFO_DRAIN_TRIGGER
};

#define SNDRV_PCM_POS_XRUN ((snd_pcm_uframes_t)-1)

// Functions of the driver. trigger, pointer and ack are called with the lock of the stream
// and interrupts off; the others can sleep. STOP can also come after PAUSE_PUSH.
struct snd_pcm_ops {
    int (*open)(struct snd_pcm_substream* substream);       // sets runtime->hw
    int (*close)(struct snd_pcm_substream* substream);
    int (*hw_params)(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params);    // can come again
    int (*hw_free)(struct snd_pcm_substream* substream);    // can come without hw_params
    int (*prepare)(struct snd_pcm_substream* substream);    // back to the start of the buffer
    int (*trigger)(struct snd_pcm_substream* substream, int command);
    int (*sync_stop)(struct snd_pcm_substream* substream);  // waits until it has really stopped
    snd_pcm_uframes_t (*pointer)(struct snd_pcm_substream* substream);  // position in the buffer, in frames
    int (*ack)(struct snd_pcm_substream* substream);        // appl_ptr has moved
};

// Rules between parameters, for example that the buffer has a whole number of periods. A
// rule reduces the possible values of one, using those of up to three others.
struct snd_pcm_hw_rule;
typedef int (*snd_pcm_hw_rule_func_t)(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule);

struct snd_pcm_hw_rule {
    int var;
    int deps[4];                    // up to one that is -1
    snd_pcm_hw_rule_func_t func;
    const void* private_data;
};

#define SND_PCM_MAX_RULES 48

struct snd_pcm_hw_constraints {
    struct snd_mask masks[SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1];
    struct snd_interval intervals[SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1];
    u32 rules_num;
    struct snd_pcm_hw_rule rules[SND_PCM_MAX_RULES];
};

struct snd_pcm_hw_constraint_list {
    u32 count;
    const u32* list;                // in ascending order
};

// An open stream
struct snd_pcm_runtime {
    // Pages that programs can map. The status is only a copy for them, because they may
    // write to it. appl_ptr is theirs, and can have any value.
    struct snd_pcm_mmap_status* status;
    struct snd_pcm_mmap_control* control;
    u64 status_phys, control_phys;

    int state;                          // SNDRV_PCM_STATE_*
    snd_pcm_uframes_t hw_ptr;
    i64 tstamp;                         // when that was read
    snd_pcm_uframes_t avail_max, twake, overrange;
    snd_pcm_uframes_t hw_ptr_base;      // hw_ptr at the start of the buffer
    u64 hw_ptr_time;                    // ns of the last look
    snd_pcm_sframes_t delay;            // frames behind the buffer, set by the driver
    i64 trigger_time;

    int access, format, subformat;
    u32 rate, channels;
    snd_pcm_uframes_t period_size, buffer_size, min_align;
    u32 periods, sample_bits, frame_bits;
    u32 info, rate_num, rate_den;
    bool no_period_wakeup, no_drain_silence;

    int tstamp_mode, tstamp_type;
    u32 period_step;
    snd_pcm_uframes_t start_threshold, stop_threshold, silence_threshold, silence_size;
    snd_pcm_uframes_t boundary;
    snd_pcm_uframes_t silence_start, silence_filled;

    wait_queue_head_t sleep;            // poll() and drain
    wait_queue_head_t tsleep;           // read and write
    mutex_t buffer_mutex;               // changes of the parameters
    int buffer_accessing;               // copies that are running, or -1: the buffer changes
    bool stop_operating;                // the hardware may still be busy

    struct snd_pcm_hardware hw;
    struct snd_pcm_hw_constraints hw_constraints;
    void* private_data;                 // for the driver

    u8* dma_area;
    u64 dma_addr;
    usize dma_bytes;                    // that are in use
};

// Streams that start and stop together share a group, and then its lock is that of all
struct snd_pcm_group {
    spinlock_t lock;
    struct list_head substreams;
    u32 count;
    struct rcu_head rcu;
};

struct snd_pcm_substream {
    struct snd_pcm* pcm;
    struct snd_pcm_str* pstr;
    void* private_data;                 // for the driver
    int number, stream;
    char name[32];
    const struct snd_pcm_ops* ops;
    struct snd_pcm_runtime* runtime;    // NULL while it is closed
    struct snd_pcm_substream* next;

    struct {
        u8* area;
        u64 addr;
        usize bytes;
    } dma_buffer;

    struct snd_pcm_group self_group;
    struct snd_pcm_group* group;
    struct list_head link_list;

    struct snd_timer* timer;
    bool hw_opened;
    u32 ref_count;                      // files, which can share a stream with O_APPEND
    pid_t owner;
};

struct snd_pcm_str {
    int stream;
    struct snd_pcm* pcm;
    u32 substream_count, substream_opened;
    struct snd_pcm_substream* substream;
    struct device* dev;
};

struct snd_pcm {
    struct list_head list;
    struct snd_card* card;
    int device;
    char id[64], name[80];
    u32 info_flags;                     // SNDRV_PCM_INFO_HALF_DUPLEX
    int dev_class, dev_subclass;
    struct snd_pcm_str streams[SNDRV_PCM_STREAM_COUNT];
    mutex_t open_mutex;                 // protects all pointers to a runtime
    wait_queue_head_t open_wait;
    void* private_data;
    void (*private_free)(struct snd_pcm* pcm);
};

// For drivers --------------------------------------------------------------------------------

int snd_pcm_new(struct snd_card* card, cstr id, int device, u32 playback_count, u32 capture_count,
                struct snd_pcm** out);
void snd_pcm_set_ops(struct snd_pcm* pcm, int stream, const struct snd_pcm_ops* ops);
// Allocates the buffer of every substream: memory for devices, in one piece, that can reach
// addresses up to `mask`. runtime->dma_area and dma_addr are set by hw_params.
int snd_pcm_set_managed_buffer_all(struct snd_pcm* pcm, u64 mask, usize size);

// A period is over. In an interrupt, or anywhere else, but without the lock of the stream.
void snd_pcm_period_elapsed(struct snd_pcm_substream* substream);
void snd_pcm_stop_xrun(struct snd_pcm_substream* substream);

u64 snd_pcm_stream_lock_irqsave(struct snd_pcm_substream* substream);
void snd_pcm_stream_unlock_irqrestore(struct snd_pcm_substream* substream, u64 flags);

int snd_pcm_hw_rule_add(struct snd_pcm_runtime* runtime, int var, snd_pcm_hw_rule_func_t func,
                        const void* private_data, int dep1, int dep2, int dep3);
int snd_pcm_hw_constraint_minmax(struct snd_pcm_runtime* runtime, int var, u32 min, u32 max);
int snd_pcm_hw_constraint_integer(struct snd_pcm_runtime* runtime, int var);
int snd_pcm_hw_constraint_list(struct snd_pcm_runtime* runtime, int var, const struct snd_pcm_hw_constraint_list* list);
int snd_pcm_hw_constraint_step(struct snd_pcm_runtime* runtime, int var, unsigned long step);
int snd_pcm_hw_constraint_pow2(struct snd_pcm_runtime* runtime, int var);

int snd_interval_refine(struct snd_interval* i, const struct snd_interval* other);

static inline struct snd_mask* hw_param_mask(struct snd_pcm_hw_params* params, int var) {
    return &params->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static inline struct snd_interval* hw_param_interval(struct snd_pcm_hw_params* params, int var) {
    return &params->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

// Values that are chosen, in hw_params()
u32 params_format(struct snd_pcm_hw_params* params);

static inline u32 params_channels(struct snd_pcm_hw_params* params) {
    return hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS)->min;
}

static inline u32 params_rate(struct snd_pcm_hw_params* params) {
    return hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE)->min;
}

static inline u32 params_period_bytes(struct snd_pcm_hw_params* params) {
    return hw_param_interval(params, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->min;
}

static inline u32 params_buffer_bytes(struct snd_pcm_hw_params* params) {
    return hw_param_interval(params, SNDRV_PCM_HW_PARAM_BUFFER_BYTES)->min;
}

int snd_pcm_format_width(int format);               // bits that matter, or an error
int snd_pcm_format_physical_width(int format);      // and in memory
cstr snd_pcm_format_name(int format);
void snd_pcm_format_set_silence(int format, void* data, usize samples);
u32 snd_pcm_rate_to_rate_bit(u32 rate);
u32 snd_pcm_rate_bit_to_rate(u32 bit);

static inline usize frames_to_bytes(const struct snd_pcm_runtime* runtime, snd_pcm_uframes_t frames) {
    return frames * runtime->frame_bits / 8;
}

static inline snd_pcm_uframes_t bytes_to_frames(const struct snd_pcm_runtime* runtime, usize bytes) {
    return bytes * 8 / runtime->frame_bits;
}

// Free frames in the buffer when playing, or those that can be read when recording
static inline snd_pcm_uframes_t snd_pcm_avail(const struct snd_pcm_substream* substream) {
    const struct snd_pcm_runtime* runtime = substream->runtime;
    snd_pcm_sframes_t avail = runtime->hw_ptr - runtime->control->appl_ptr;

    if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
        avail += runtime->buffer_size;
    if (avail < 0)
        avail += runtime->boundary;
    else if ((snd_pcm_uframes_t)avail >= runtime->boundary)
        avail -= runtime->boundary;

    return avail;
}

// The rest of the buffer, which is up to the hardware
static inline snd_pcm_sframes_t snd_pcm_hw_avail(const struct snd_pcm_substream* substream) {
    return substream->runtime->buffer_size - snd_pcm_avail(substream);
}

#endif // _SOUND_PCM_H
