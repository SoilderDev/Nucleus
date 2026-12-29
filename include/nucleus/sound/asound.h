#ifndef _ASOUND_H
#define _ASOUND_H

#include <nucleus/kernel.h>

// What programs see: the numbers and structures of ALSA in Linux on x86_64

#define SNDRV_PROTOCOL_VERSION(major, minor, sub) ((major) << 16 | (minor) << 8 | (sub))

#define SND_IOC(dir, type, nr, size) ((u32)(dir) << 30 | (u32)(size) << 16 | (type) << 8 | (nr))
#define SND_IO(type, nr)       SND_IOC(0, type, nr, 0)
#define SND_IOW(type, nr, t)   SND_IOC(1, type, nr, sizeof(t))
#define SND_IOR(type, nr, t)   SND_IOC(2, type, nr, sizeof(t))
#define SND_IOWR(type, nr, t)  SND_IOC(3, type, nr, sizeof(t))

struct snd_timespec {
    i64 tv_sec, tv_nsec;
};

// PCM ------------------------------------------------------------------------------------------

#define SNDRV_PCM_VERSION SNDRV_PROTOCOL_VERSION(2, 0, 15)

typedef unsigned long snd_pcm_uframes_t;
typedef signed long snd_pcm_sframes_t;

enum { SNDRV_PCM_CLASS_GENERIC, SNDRV_PCM_CLASS_MULTI, SNDRV_PCM_CLASS_MODEM, SNDRV_PCM_CLASS_DIGITIZER };
enum { SNDRV_PCM_STREAM_PLAYBACK, SNDRV_PCM_STREAM_CAPTURE, SNDRV_PCM_STREAM_COUNT };

enum {
    SNDRV_PCM_ACCESS_MMAP_INTERLEAVED, SNDRV_PCM_ACCESS_MMAP_NONINTERLEAVED, SNDRV_PCM_ACCESS_MMAP_COMPLEX,
    SNDRV_PCM_ACCESS_RW_INTERLEAVED, SNDRV_PCM_ACCESS_RW_NONINTERLEAVED,
};

// LE and BE are the order of the bytes. A number behind it is the size, if not a power of two.
enum {
    SNDRV_PCM_FORMAT_S8, SNDRV_PCM_FORMAT_U8, SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S16_BE,
    SNDRV_PCM_FORMAT_U16_LE, SNDRV_PCM_FORMAT_U16_BE, SNDRV_PCM_FORMAT_S24_LE, SNDRV_PCM_FORMAT_S24_BE,
    SNDRV_PCM_FORMAT_U24_LE, SNDRV_PCM_FORMAT_U24_BE, SNDRV_PCM_FORMAT_S32_LE, SNDRV_PCM_FORMAT_S32_BE,
    SNDRV_PCM_FORMAT_U32_LE, SNDRV_PCM_FORMAT_U32_BE, SNDRV_PCM_FORMAT_FLOAT_LE, SNDRV_PCM_FORMAT_FLOAT_BE,
    SNDRV_PCM_FORMAT_FLOAT64_LE, SNDRV_PCM_FORMAT_FLOAT64_BE, SNDRV_PCM_FORMAT_IEC958_SUBFRAME_LE,
    SNDRV_PCM_FORMAT_IEC958_SUBFRAME_BE, SNDRV_PCM_FORMAT_MU_LAW, SNDRV_PCM_FORMAT_A_LAW,
    SNDRV_PCM_FORMAT_IMA_ADPCM, SNDRV_PCM_FORMAT_MPEG, SNDRV_PCM_FORMAT_GSM, SNDRV_PCM_FORMAT_S20_LE,
    SNDRV_PCM_FORMAT_S20_BE, SNDRV_PCM_FORMAT_U20_LE, SNDRV_PCM_FORMAT_U20_BE, SNDRV_PCM_FORMAT_SPECIAL = 31,
    SNDRV_PCM_FORMAT_S24_3LE, SNDRV_PCM_FORMAT_S24_3BE, SNDRV_PCM_FORMAT_U24_3LE, SNDRV_PCM_FORMAT_U24_3BE,
    SNDRV_PCM_FORMAT_S20_3LE, SNDRV_PCM_FORMAT_S20_3BE, SNDRV_PCM_FORMAT_U20_3LE, SNDRV_PCM_FORMAT_U20_3BE,
    SNDRV_PCM_FORMAT_S18_3LE, SNDRV_PCM_FORMAT_S18_3BE, SNDRV_PCM_FORMAT_U18_3LE, SNDRV_PCM_FORMAT_U18_3BE,
    SNDRV_PCM_FORMAT_G723_24, SNDRV_PCM_FORMAT_G723_24_1B, SNDRV_PCM_FORMAT_G723_40, SNDRV_PCM_FORMAT_G723_40_1B,
    SNDRV_PCM_FORMAT_DSD_U8, SNDRV_PCM_FORMAT_DSD_U16_LE, SNDRV_PCM_FORMAT_DSD_U32_LE,
    SNDRV_PCM_FORMAT_DSD_U16_BE, SNDRV_PCM_FORMAT_DSD_U32_BE, SNDRV_PCM_FORMAT_COUNT,
};

#define SNDRV_PCM_INFO_MMAP             0x00000001
#define SNDRV_PCM_INFO_MMAP_VALID       0x00000002  // data can still be changed while it is played
#define SNDRV_PCM_INFO_DOUBLE           0x00000004
#define SNDRV_PCM_INFO_BATCH            0x00000010  // the position moves in large steps
#define SNDRV_PCM_INFO_SYNC_APPLPTR     0x00000020  // the driver has to know when the program goes on
#define SNDRV_PCM_INFO_PERFECT_DRAIN    0x00000040  // the end needs no silence behind it
#define SNDRV_PCM_INFO_INTERLEAVED      0x00000100
#define SNDRV_PCM_INFO_NONINTERLEAVED   0x00000200
#define SNDRV_PCM_INFO_COMPLEX          0x00000400
#define SNDRV_PCM_INFO_BLOCK_TRANSFER   0x00010000
#define SNDRV_PCM_INFO_RESUME           0x00040000
#define SNDRV_PCM_INFO_PAUSE            0x00080000
#define SNDRV_PCM_INFO_HALF_DUPLEX      0x00100000
#define SNDRV_PCM_INFO_JOINT_DUPLEX     0x00200000
#define SNDRV_PCM_INFO_SYNC_START       0x00400000
#define SNDRV_PCM_INFO_NO_PERIOD_WAKEUP 0x00800000
#define SNDRV_PCM_INFO_NO_REWINDS       0x20000000
#define SNDRV_PCM_INFO_DRAIN_TRIGGER    0x40000000  // only for the kernel: trigger() is called for it
#define SNDRV_PCM_INFO_FIFO_IN_FRAMES   0x80000000

enum {
    SNDRV_PCM_STATE_OPEN,           // nothing is set
    SNDRV_PCM_STATE_SETUP,          // has parameters, but has to be prepared
    SNDRV_PCM_STATE_PREPARED,       // ready to start
    SNDRV_PCM_STATE_RUNNING,
    SNDRV_PCM_STATE_XRUN,           // the program was too slow
    SNDRV_PCM_STATE_DRAINING,       // stops when everything is played or read
    SNDRV_PCM_STATE_PAUSED,
    SNDRV_PCM_STATE_SUSPENDED,
    SNDRV_PCM_STATE_DISCONNECTED,   // the device is gone
};

#define SNDRV_PCM_MMAP_OFFSET_DATA        0x00000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_OLD  0x80000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD 0x81000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_NEW  0x82000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW 0x83000000

struct snd_pcm_info {
    u32 device, subdevice;
    int stream, card;
    char id[64], name[80], subname[32];
    int dev_class, dev_subclass;
    u32 subdevices_count, subdevices_avail;
    u8 reserved[80];
};

// The parameters of the hardware. Masks are sets of possible values, intervals are ranges.
#define SNDRV_PCM_HW_PARAM_ACCESS       0
#define SNDRV_PCM_HW_PARAM_FORMAT       1
#define SNDRV_PCM_HW_PARAM_SUBFORMAT    2
#define SNDRV_PCM_HW_PARAM_FIRST_MASK   SNDRV_PCM_HW_PARAM_ACCESS
#define SNDRV_PCM_HW_PARAM_LAST_MASK    SNDRV_PCM_HW_PARAM_SUBFORMAT
#define SNDRV_PCM_HW_PARAM_SAMPLE_BITS  8
#define SNDRV_PCM_HW_PARAM_FRAME_BITS   9
#define SNDRV_PCM_HW_PARAM_CHANNELS     10
#define SNDRV_PCM_HW_PARAM_RATE         11
#define SNDRV_PCM_HW_PARAM_PERIOD_TIME  12      // us
#define SNDRV_PCM_HW_PARAM_PERIOD_SIZE  13      // frames
#define SNDRV_PCM_HW_PARAM_PERIOD_BYTES 14
#define SNDRV_PCM_HW_PARAM_PERIODS      15      // of the buffer
#define SNDRV_PCM_HW_PARAM_BUFFER_TIME  16
#define SNDRV_PCM_HW_PARAM_BUFFER_SIZE  17
#define SNDRV_PCM_HW_PARAM_BUFFER_BYTES 18
#define SNDRV_PCM_HW_PARAM_TICK_TIME    19
#define SNDRV_PCM_HW_PARAM_FIRST_INTERVAL SNDRV_PCM_HW_PARAM_SAMPLE_BITS
#define SNDRV_PCM_HW_PARAM_LAST_INTERVAL  SNDRV_PCM_HW_PARAM_TICK_TIME

#define SNDRV_PCM_HW_PARAMS_NORESAMPLE       0x1
#define SNDRV_PCM_HW_PARAMS_NO_PERIOD_WAKEUP 0x4
#define SNDRV_PCM_HW_PARAMS_NO_DRAIN_SILENCE 0x8

struct snd_interval {
    u32 min, max;
    u32 openmin : 1, openmax : 1;   // the end itself is not included
    u32 integer : 1, empty : 1;
};

#define SNDRV_MASK_MAX 256

struct snd_mask {
    u32 bits[SNDRV_MASK_MAX / 32];
};

struct snd_pcm_hw_params {
    u32 flags;
    struct snd_mask masks[SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1];
    struct snd_mask mres[5];
    struct snd_interval intervals[SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1];
    struct snd_interval ires[9];
    u32 rmask;                      // which ones the program has changed
    u32 cmask;                      // and which ones changed because of that
    u32 info, msbits, rate_num, rate_den;
    snd_pcm_uframes_t fifo_size;
    u8 sync[16], reserved[48];
};

struct snd_pcm_sw_params {
    int tstamp_mode;
    u32 period_step, sleep_min;
    snd_pcm_uframes_t avail_min;    // wakes programs when so many frames are there
    snd_pcm_uframes_t xfer_align;
    snd_pcm_uframes_t start_threshold, stop_threshold;
    snd_pcm_uframes_t silence_threshold, silence_size;
    snd_pcm_uframes_t boundary;     // where the pointers start at 0 again
    u32 proto, tstamp_type;
    u8 reserved[56];
};

struct snd_pcm_channel_info {
    u32 channel;
    i64 offset;
    u32 first, step;                // in bits
};

struct snd_pcm_status {
    int state;
    u32 pad1;
    struct snd_timespec trigger_tstamp, tstamp;
    snd_pcm_uframes_t appl_ptr, hw_ptr;
    snd_pcm_sframes_t delay;
    snd_pcm_uframes_t avail, avail_max, overrange;
    int suspended_state;
    u32 audio_tstamp_data;
    struct snd_timespec audio_tstamp, driver_tstamp;
    u32 audio_tstamp_accuracy;
    u8 reserved[52 - 2 * sizeof(struct snd_timespec)];
};

struct snd_pcm_mmap_status {
    int state;
    u32 pad1;
    snd_pcm_uframes_t hw_ptr;
    struct snd_timespec tstamp;
    int suspended_state;
    u32 pad3;
    struct snd_timespec audio_tstamp;
};

struct snd_pcm_mmap_control {
    snd_pcm_uframes_t appl_ptr, avail_min;
};

#define SNDRV_PCM_SYNC_PTR_HWSYNC    1  // asks the hardware
#define SNDRV_PCM_SYNC_PTR_APPL      2  // reads appl_ptr instead of setting it
#define SNDRV_PCM_SYNC_PTR_AVAIL_MIN 4

struct snd_pcm_sync_ptr {
    u32 flags, pad1;
    union {
        struct snd_pcm_mmap_status status;
        u8 reserved[64];
    } s;
    union {
        struct snd_pcm_mmap_control control;
        u8 reserved[64];
    } c;
};

struct snd_xferi {
    snd_pcm_sframes_t result;
    void* buf;
    snd_pcm_uframes_t frames;
};

struct snd_xfern {
    snd_pcm_sframes_t result;
    void** bufs;
    snd_pcm_uframes_t frames;
};

enum { SNDRV_PCM_TSTAMP_NONE, SNDRV_PCM_TSTAMP_ENABLE };
enum { SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY, SNDRV_PCM_TSTAMP_TYPE_MONOTONIC, SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW };

#define SNDRV_PCM_IOCTL_PVERSION      SND_IOR('A', 0x00, int)
#define SNDRV_PCM_IOCTL_INFO          SND_IOR('A', 0x01, struct snd_pcm_info)
#define SNDRV_PCM_IOCTL_TSTAMP        SND_IOW('A', 0x02, int)
#define SNDRV_PCM_IOCTL_TTSTAMP       SND_IOW('A', 0x03, int)
#define SNDRV_PCM_IOCTL_USER_PVERSION SND_IOW('A', 0x04, int)
#define SNDRV_PCM_IOCTL_HW_REFINE     SND_IOWR('A', 0x10, struct snd_pcm_hw_params)
#define SNDRV_PCM_IOCTL_HW_PARAMS     SND_IOWR('A', 0x11, struct snd_pcm_hw_params)
#define SNDRV_PCM_IOCTL_HW_FREE       SND_IO('A', 0x12)
#define SNDRV_PCM_IOCTL_SW_PARAMS     SND_IOWR('A', 0x13, struct snd_pcm_sw_params)
#define SNDRV_PCM_IOCTL_STATUS        SND_IOR('A', 0x20, struct snd_pcm_status)
#define SNDRV_PCM_IOCTL_DELAY         SND_IOR('A', 0x21, snd_pcm_sframes_t)
#define SNDRV_PCM_IOCTL_HWSYNC        SND_IO('A', 0x22)
#define SNDRV_PCM_IOCTL_SYNC_PTR      SND_IOWR('A', 0x23, struct snd_pcm_sync_ptr)
#define SNDRV_PCM_IOCTL_STATUS_EXT    SND_IOWR('A', 0x24, struct snd_pcm_status)
#define SNDRV_PCM_IOCTL_CHANNEL_INFO  SND_IOR('A', 0x32, struct snd_pcm_channel_info)
#define SNDRV_PCM_IOCTL_PREPARE       SND_IO('A', 0x40)
#define SNDRV_PCM_IOCTL_RESET         SND_IO('A', 0x41)
#define SNDRV_PCM_IOCTL_START         SND_IO('A', 0x42)
#define SNDRV_PCM_IOCTL_DROP          SND_IO('A', 0x43)
#define SNDRV_PCM_IOCTL_DRAIN         SND_IO('A', 0x44)
#define SNDRV_PCM_IOCTL_PAUSE         SND_IOW('A', 0x45, int)
#define SNDRV_PCM_IOCTL_REWIND        SND_IOW('A', 0x46, snd_pcm_uframes_t)
#define SNDRV_PCM_IOCTL_RESUME        SND_IO('A', 0x47)
#define SNDRV_PCM_IOCTL_XRUN          SND_IO('A', 0x48)
#define SNDRV_PCM_IOCTL_FORWARD       SND_IOW('A', 0x49, snd_pcm_uframes_t)
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES SND_IOW('A', 0x50, struct snd_xferi)
#define SNDRV_PCM_IOCTL_READI_FRAMES  SND_IOR('A', 0x51, struct snd_xferi)
#define SNDRV_PCM_IOCTL_WRITEN_FRAMES SND_IOW('A', 0x52, struct snd_xfern)
#define SNDRV_PCM_IOCTL_READN_FRAMES  SND_IOR('A', 0x53, struct snd_xfern)
#define SNDRV_PCM_IOCTL_LINK          SND_IOW('A', 0x60, int)
#define SNDRV_PCM_IOCTL_UNLINK        SND_IO('A', 0x61)

// Positions of channels, for "Channel Map" controls
enum {
    SNDRV_CHMAP_UNKNOWN, SNDRV_CHMAP_NA, SNDRV_CHMAP_MONO, SNDRV_CHMAP_FL, SNDRV_CHMAP_FR, SNDRV_CHMAP_RL,
    SNDRV_CHMAP_RR, SNDRV_CHMAP_FC, SNDRV_CHMAP_LFE, SNDRV_CHMAP_SL, SNDRV_CHMAP_SR, SNDRV_CHMAP_RC,
};

// Timers ------------------------------------------------------------------------------------------

#define SNDRV_TIMER_VERSION SNDRV_PROTOCOL_VERSION(2, 0, 7)

enum {
    SNDRV_TIMER_CLASS_NONE = -1, SNDRV_TIMER_CLASS_SLAVE, SNDRV_TIMER_CLASS_GLOBAL, SNDRV_TIMER_CLASS_CARD,
    SNDRV_TIMER_CLASS_PCM,
};

#define SNDRV_TIMER_GLOBAL_SYSTEM 0
#define SNDRV_TIMER_FLG_SLAVE     1

struct snd_timer_id {
    int dev_class, dev_sclass, card, device, subdevice;
};

struct snd_timer_ginfo {
    struct snd_timer_id tid;
    u32 flags;
    int card;
    char id[64], name[80];
    unsigned long reserved0, resolution, resolution_min, resolution_max;
    u32 clients;
    u8 reserved[32];
};

struct snd_timer_gstatus {
    struct snd_timer_id tid;
    unsigned long resolution, resolution_num, resolution_den;
    u8 reserved[32];
};

struct snd_timer_select {
    struct snd_timer_id id;
    u8 reserved[32];
};

struct snd_timer_info {
    u32 flags;
    int card;
    char id[64], name[80];
    unsigned long reserved0, resolution;
    u8 reserved[64];
};

#define SNDRV_TIMER_PSFLG_AUTO        1
#define SNDRV_TIMER_PSFLG_EXCLUSIVE   2
#define SNDRV_TIMER_PSFLG_EARLY_EVENT 4

struct snd_timer_params {
    u32 flags, ticks, queue_size, reserved0, filter;
    u8 reserved[60];
};

struct snd_timer_status {
    struct snd_timespec tstamp;
    u32 resolution, lost, overrun, queue;
    u8 reserved[64];
};

struct snd_timer_read {
    u32 resolution, ticks;
};

enum {
    SNDRV_TIMER_EVENT_RESOLUTION, SNDRV_TIMER_EVENT_TICK, SNDRV_TIMER_EVENT_START, SNDRV_TIMER_EVENT_STOP,
    SNDRV_TIMER_EVENT_CONTINUE, SNDRV_TIMER_EVENT_PAUSE, SNDRV_TIMER_EVENT_EARLY, SNDRV_TIMER_EVENT_SUSPEND,
    SNDRV_TIMER_EVENT_RESUME,
    // The same of the stream that the timer belongs to
    SNDRV_TIMER_EVENT_MSTART = SNDRV_TIMER_EVENT_START + 10, SNDRV_TIMER_EVENT_MSTOP, SNDRV_TIMER_EVENT_MCONTINUE,
    SNDRV_TIMER_EVENT_MPAUSE, SNDRV_TIMER_EVENT_MSUSPEND = SNDRV_TIMER_EVENT_SUSPEND + 10,
    SNDRV_TIMER_EVENT_MRESUME,
};

struct snd_timer_tread {
    int event;
    u32 pad1;
    struct snd_timespec tstamp;
    u32 val, pad2;
};

#define SNDRV_TIMER_IOCTL_PVERSION    SND_IOR('T', 0x00, int)
#define SNDRV_TIMER_IOCTL_NEXT_DEVICE SND_IOWR('T', 0x01, struct snd_timer_id)
#define SNDRV_TIMER_IOCTL_TREAD       SND_IOW('T', 0x02, int)
#define SNDRV_TIMER_IOCTL_GINFO       SND_IOWR('T', 0x03, struct snd_timer_ginfo)
#define SNDRV_TIMER_IOCTL_GSTATUS     SND_IOWR('T', 0x05, struct snd_timer_gstatus)
#define SNDRV_TIMER_IOCTL_SELECT      SND_IOW('T', 0x10, struct snd_timer_select)
#define SNDRV_TIMER_IOCTL_INFO        SND_IOR('T', 0x11, struct snd_timer_info)
#define SNDRV_TIMER_IOCTL_PARAMS      SND_IOW('T', 0x12, struct snd_timer_params)
#define SNDRV_TIMER_IOCTL_STATUS      SND_IOR('T', 0x14, struct snd_timer_status)
#define SNDRV_TIMER_IOCTL_START       SND_IO('T', 0xA0)
#define SNDRV_TIMER_IOCTL_STOP        SND_IO('T', 0xA1)
#define SNDRV_TIMER_IOCTL_CONTINUE    SND_IO('T', 0xA2)
#define SNDRV_TIMER_IOCTL_PAUSE       SND_IO('T', 0xA3)
#define SNDRV_TIMER_IOCTL_TREAD64     SND_IOW('T', 0xA4, int)

// Controls: volumes, switches and so on -------------------------------------------------------------

#define SNDRV_CTL_VERSION SNDRV_PROTOCOL_VERSION(2, 0, 9)

struct snd_ctl_card_info {
    int card, pad;
    char id[16], driver[16], name[32], longname[80], reserved[16], mixername[80], components[128];
};

enum {
    SNDRV_CTL_ELEM_TYPE_NONE, SNDRV_CTL_ELEM_TYPE_BOOLEAN, SNDRV_CTL_ELEM_TYPE_INTEGER,
    SNDRV_CTL_ELEM_TYPE_ENUMERATED, SNDRV_CTL_ELEM_TYPE_BYTES, SNDRV_CTL_ELEM_TYPE_IEC958,
    SNDRV_CTL_ELEM_TYPE_INTEGER64,
};

enum {
    SNDRV_CTL_ELEM_IFACE_CARD, SNDRV_CTL_ELEM_IFACE_HWDEP, SNDRV_CTL_ELEM_IFACE_MIXER, SNDRV_CTL_ELEM_IFACE_PCM,
    SNDRV_CTL_ELEM_IFACE_RAWMIDI, SNDRV_CTL_ELEM_IFACE_TIMER, SNDRV_CTL_ELEM_IFACE_SEQUENCER,
};

#define SNDRV_CTL_ELEM_ACCESS_READ          0x001
#define SNDRV_CTL_ELEM_ACCESS_WRITE         0x002
#define SNDRV_CTL_ELEM_ACCESS_READWRITE     0x003
#define SNDRV_CTL_ELEM_ACCESS_VOLATILE      0x004   // can change without a message
#define SNDRV_CTL_ELEM_ACCESS_TLV_READ      0x010
#define SNDRV_CTL_ELEM_ACCESS_TLV_WRITE     0x020
#define SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE 0x030
#define SNDRV_CTL_ELEM_ACCESS_TLV_COMMAND   0x040
#define SNDRV_CTL_ELEM_ACCESS_INACTIVE      0x100
#define SNDRV_CTL_ELEM_ACCESS_LOCK          0x200
#define SNDRV_CTL_ELEM_ACCESS_OWNER         0x400
#define SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK  0x10000000
#define SNDRV_CTL_ELEM_ACCESS_USER          0x20000000

#define SNDRV_CTL_POWER_D0 0

struct snd_ctl_elem_id {
    u32 numid;                      // finds it as well as all the others together
    int iface;
    u32 device, subdevice;
    char name[44];
    u32 index;
};

struct snd_ctl_elem_list {
    u32 offset, space, used, count;
    struct snd_ctl_elem_id* pids;
    u8 reserved[50];
};

struct snd_ctl_elem_info {
    struct snd_ctl_elem_id id;
    int type;
    u32 access, count;
    pid_t owner;
    union {
        struct {
            long min, max, step;
        } integer;
        struct {
            i64 min, max, step;
        } integer64;
        struct {
            u32 items, item;
            char name[64];
            u64 names_ptr;
            u32 names_length;
        } enumerated;
        u8 reserved[128];
    } value;
    u8 reserved[64];
};

struct snd_ctl_elem_value {
    struct snd_ctl_elem_id id;
    u32 indirect;
    union {
        long integer[128];
        i64 integer64[64];
        u32 enumerated[128];
        u8 bytes[512];
    } value;
    u8 reserved[128];
};

// Further information about a control: a type, a length in bytes, and the data
struct snd_ctl_tlv {
    u32 numid, length;
    u32 tlv[];
};

#define SNDRV_CTL_TLVT_DB_SCALE        1
#define SNDRV_CTL_TLVT_DB_MINMAX       4
#define SNDRV_CTL_TLVT_DB_MINMAX_MUTE  5
#define SNDRV_CTL_TLVT_CHMAP_FIXED     0x101
#define SNDRV_CTL_TLVT_CONTAINER       0

#define SNDRV_CTL_EVENT_ELEM 0
#define SNDRV_CTL_EVENT_MASK_VALUE  0x1
#define SNDRV_CTL_EVENT_MASK_INFO   0x2
#define SNDRV_CTL_EVENT_MASK_ADD    0x4
#define SNDRV_CTL_EVENT_MASK_TLV    0x8
#define SNDRV_CTL_EVENT_MASK_REMOVE 0xFFFFFFFF

struct snd_ctl_event {
    int type;
    u32 mask;
    struct snd_ctl_elem_id id;
};

#define SNDRV_CTL_IOCTL_PVERSION             SND_IOR('U', 0x00, int)
#define SNDRV_CTL_IOCTL_CARD_INFO            SND_IOR('U', 0x01, struct snd_ctl_card_info)
#define SNDRV_CTL_IOCTL_ELEM_LIST            SND_IOWR('U', 0x10, struct snd_ctl_elem_list)
#define SNDRV_CTL_IOCTL_ELEM_INFO            SND_IOWR('U', 0x11, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_READ            SND_IOWR('U', 0x12, struct snd_ctl_elem_value)
#define SNDRV_CTL_IOCTL_ELEM_WRITE           SND_IOWR('U', 0x13, struct snd_ctl_elem_value)
#define SNDRV_CTL_IOCTL_ELEM_LOCK            SND_IOW('U', 0x14, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_ELEM_UNLOCK          SND_IOW('U', 0x15, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS     SND_IOWR('U', 0x16, int)
#define SNDRV_CTL_IOCTL_ELEM_ADD             SND_IOWR('U', 0x17, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_REPLACE         SND_IOWR('U', 0x18, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_REMOVE          SND_IOWR('U', 0x19, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_TLV_READ             SND_IOWR('U', 0x1A, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_TLV_WRITE            SND_IOWR('U', 0x1B, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_TLV_COMMAND          SND_IOWR('U', 0x1C, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE      SND_IOR('U', 0x30, int)
#define SNDRV_CTL_IOCTL_PCM_INFO             SND_IOWR('U', 0x31, struct snd_pcm_info)
#define SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE SND_IOW('U', 0x32, int)
#define SNDRV_CTL_IOCTL_POWER_STATE          SND_IOR('U', 0xD1, int)

#endif // _ASOUND_H
