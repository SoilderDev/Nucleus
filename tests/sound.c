#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sound/asound.h>
#include <sound/tlv.h>

// Sound, with the system calls that alsa-lib makes. Only the virtio card of a virtual
// machine is used, never a real one. With two cards, the last one records, because QEMU
// cannot do that while it writes the sound to a file. What is played can be compared afterwards:
//
//   sound --check FILE.wav
//
// To test another kind of card in a virtual machine, set SOUND_DRIVER to the name of its driver
// in /proc/asound/cards, such as HDA-Intel.

#define RATE     48000
#define FRAME    4                      // bytes: 16 bits, stereo
#define SEGMENTS 5                      // recognisable pieces that are played

// The end of a segment is not the end of a period. The driver of Linux cannot play that, so
// for a comparison with it, SOUND_ON_LINUX=1 makes all of them longer. It also
// waits forever if a stream stops right after it got data.
#define LENGTH(segment) (on_linux ? 3840 * ((segment) + 1) : 9000 + (segment) * 777)

typedef struct { int16_t left, right; } frame_t;

static int card = -1, capture_card = -1, on_linux;
static unsigned stream_info;            // SNDRV_PCM_INFO_* of the last stream that was opened
static const char* driver = "virtio-snd";
static char card_id[32];
static char control_path[64], playback_path[64], capture_path[64];

// Helpers ---------------------------------------------------------------------------------

static void find_card(void) {
    char line[256];
    FILE* f = fopen("/proc/asound/cards", "r");

    while (f && fgets(line, sizeof(line), f)) {
        int number;

        char wanted[64];
        snprintf(wanted, sizeof(wanted), "]: %s - ", driver);

        if (strstr(line, wanted) && sscanf(line, "%d", &number) == 1) {
            if (card < 0) {
                card = number;
                sscanf(strchr(line, '[') + 1, "%31[^] ]", card_id);
            }
            capture_card = number;
        }
    }

    if (f) fclose(f);

    snprintf(control_path, sizeof(control_path), "/dev/snd/controlC%d", card);
    snprintf(playback_path, sizeof(playback_path), "/dev/snd/pcmC%dD0p", card);
    snprintf(capture_path, sizeof(capture_path), "/dev/snd/pcmC%dD0c", capture_card);
}

static struct snd_interval* interval(struct snd_pcm_hw_params* p, int var) {
    return &p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static struct snd_mask* mask(struct snd_pcm_hw_params* p, int var) {
    return &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static void any_params(struct snd_pcm_hw_params* p) {
    memset(p, 0, sizeof(*p));
    memset(p->masks, 0xFF, sizeof(p->masks));
    for (unsigned i = 0; i < sizeof(p->intervals) / sizeof(p->intervals[0]); i++) p->intervals[i].max = UINT_MAX;
    p->rmask = ~0U;
    p->info = ~0U;
}

static void set_interval(struct snd_pcm_hw_params* p, int var, unsigned value) {
    *interval(p, var) = (struct snd_interval) { .min = value, .max = value, .integer = 1 };
    p->rmask |= 1U << var;
}

static void set_mask(struct snd_pcm_hw_params* p, int var, unsigned value) {
    memset(mask(p, var), 0, sizeof(struct snd_mask));
    mask(p, var)->bits[value / 32] = 1U << value % 32;
    p->rmask |= 1U << var;
}

static void stereo(struct snd_pcm_hw_params* p, int access, unsigned period, unsigned periods) {
    any_params(p);
    set_mask(p, SNDRV_PCM_HW_PARAM_ACCESS, access);
    set_mask(p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    set_interval(p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    set_interval(p, SNDRV_PCM_HW_PARAM_RATE, RATE);
    set_interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
    set_interval(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, period * periods);
}

static struct snd_pcm_sw_params default_sw(unsigned period, unsigned buffer) {
    return (struct snd_pcm_sw_params) {
        .tstamp_mode = SNDRV_PCM_TSTAMP_ENABLE, .period_step = 1, .avail_min = period, .start_threshold = buffer,
        .stop_threshold = buffer, .proto = SNDRV_PCM_VERSION, .tstamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC,
    };
}

// An open stream with parameters, prepared. It starts when the buffer is full.
static int open_stream(const char* path, int flags, int access, unsigned period, unsigned periods) {
    struct snd_pcm_hw_params hw;
    int fd = open(path, O_RDWR | O_CLOEXEC | flags);
    CHECK(fd >= 0);
    stereo(&hw, access, period, periods);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw));
    stream_info = hw.info;
    struct snd_pcm_sw_params sw = default_sw(period, period * periods);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw));
    CHECK(sw.boundary >= period * periods && sw.boundary % (period * periods) == 0);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    return fd;
}

static int open_playback(int flags) {
    return open_stream(playback_path, flags, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 480, 4);
}

static void settle(void) { if (on_linux) sleep_ms(20); }

static int state_of(int fd) {
    struct snd_pcm_status status;
    memset(&status, 0, sizeof(status));
    return ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &status) ? -1 : (int)status.state;
}

static long write_frames(int fd, const void* data, unsigned long frames) {
    struct snd_xferi xfer = { .buf = (void*)data, .frames = frames };
    return ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer) ? -1 : xfer.result;
}

static long read_frames(int fd, void* data, unsigned long frames) {
    struct snd_xferi xfer = { .buf = data, .frames = frames };
    return ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &xfer) ? -1 : xfer.result;
}

// A piece that --check finds again
static frame_t* make_segment(int segment) {
    frame_t* data = malloc(LENGTH(segment) * sizeof(*data));
    for (int i = 0; i < LENGTH(segment); i++) data[i] = (frame_t) { i + 1, 1000 * (segment + 1) };
    return data;
}

// Full volume, so that the samples stay the same
static void open_mixer(void) {
    static struct snd_ctl_elem_id ids[256];
    struct snd_ctl_elem_list list = { .space = 256, .pids = ids };
    int fd = open(control_path, O_RDWR);
    ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list);

    for (unsigned i = 0; i < list.used; i++) {
        struct snd_ctl_elem_info info = { .id = ids[i] };
        struct snd_ctl_elem_value value = { .id = ids[i] };
        if (!strstr((char*)ids[i].name, "Playback") || ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info)) continue;
        if (info.type != SNDRV_CTL_ELEM_TYPE_INTEGER && info.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN) continue;
        for (unsigned k = 0; k < info.count; k++) value.value.integer.value[k] = info.value.integer.max;
        CHECK(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) >= 0);

        // What was written can be read, and nothing changes the second time
        struct snd_ctl_elem_value again = { .id = ids[i] };
        CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &again));
        CHECK(!memcmp(again.value.integer.value, value.value.integer.value, info.count * sizeof(long)));
        CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &value));
        value.value.integer.value[0] = info.value.integer.max + 1;
        if (info.type == SNDRV_CTL_ELEM_TYPE_INTEGER) FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), EINVAL);
    }

    close(fd);
}

// Files about the cards ---------------------------------------------------------------------

static int has_line(const char* path, const char* text) {
    char line[256];
    int found = 0;
    FILE* f = fopen(path, "r");
    while (f && fgets(line, sizeof(line), f)) found += strstr(line, text) != NULL;
    if (f) fclose(f);
    return found;
}

static void test_files(void) {
    char path[128], text[128];
    struct stat st;

    CHECK(has_line("/proc/asound/version", "Advanced Linux Sound Architecture Driver Version k") == 1);
    snprintf(text, sizeof(text), "[%2d]   : control\n", card);
    CHECK(has_line("/proc/asound/devices", text) == 1);
    snprintf(text, sizeof(text), "[%2d- 0]: digital audio playback\n", card);
    CHECK(has_line("/proc/asound/devices", text) == 1);
    CHECK(has_line("/proc/asound/devices", ": timer\n") == 1);
    snprintf(text, sizeof(text), "%02d-00: ", card);
    CHECK(has_line("/proc/asound/pcm", text) == 1);
    CHECK(has_line("/proc/asound/pcm", " : playback 1 : capture 1\n") >= 1);
    CHECK(has_line("/proc/asound/timers", "system timer") == 1);

    snprintf(path, sizeof(path), "/proc/asound/card%d/pcm0p/info", card);
    CHECK(has_line(path, "stream: PLAYBACK\n") == 1);
    snprintf(path, sizeof(path), "/proc/asound/card%d/pcm0p/sub0/hw_params", card);
    CHECK(has_line(path, "closed\n") == 1);
    snprintf(path, sizeof(path), "/proc/asound/%s", card_id);
    CHECK(!lstat(path, &st) && S_ISLNK(st.st_mode));
    snprintf(path, sizeof(path), "/proc/asound/%s/id", card_id);
    snprintf(text, sizeof(text), "%s\n", card_id);
    CHECK(!stat(path, &st) && S_ISREG(st.st_mode));
    CHECK(has_line(path, text) == 1);
    CHECK(has_line("/proc/devices", "116 alsa\n") == 1);

    CHECK(!stat(control_path, &st) && S_ISCHR(st.st_mode) && st.st_rdev >> 8 == 116);
    snprintf(path, sizeof(path), "/sys/class/sound/controlC%d/dev", card);
    snprintf(text, sizeof(text), "116:%u\n", (unsigned)st.st_rdev & 0xFF);
    CHECK(has_line(path, text) == 1);
    snprintf(path, sizeof(path), "/sys/class/sound/card%d/id", card);
    snprintf(text, sizeof(text), "%s\n", card_id);
    CHECK(has_line(path, text) == 1);
    snprintf(path, sizeof(path), "/sys/class/sound/pcmC%dD0p/pcm_class", card);
    CHECK(has_line(path, "generic\n") == 1);
    snprintf(path, sizeof(path), "/sys/class/sound/controlC%d/pcm_class", card);
    CHECK(access(path, F_OK));
    snprintf(path, sizeof(path), "/sys/class/sound/card%d/device/driver", card);
    CHECK(!stat(path, &st));

    // The directory is listed, too
    DIR* d = opendir("/proc/asound");
    int count = 0;
    for (struct dirent* e; d && (e = readdir(d));) count += !strcmp(e->d_name, "cards") || !strcmp(e->d_name, card_id);
    CHECK(count == 2);
    if (d) closedir(d);
    FAILS(open("/proc/asound/nothing", O_RDONLY), ENOENT);
}

// Controls ---------------------------------------------------------------------------------

static struct snd_ctl_elem_info volume_info(const char* name) {
    struct snd_ctl_elem_info info = {
        .id = { .iface = SNDRV_CTL_ELEM_IFACE_MIXER }, .type = SNDRV_CTL_ELEM_TYPE_INTEGER, .count = 2,
        .access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE,
        .value.integer = { .min = 0, .max = 100 },
    };
    strcpy((char*)info.id.name, name);
    return info;
}

static unsigned count_controls(int fd) {
    struct snd_ctl_elem_list list = { 0 };
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list));
    CHECK(!list.used);
    return list.count;
}

static int next_event(int fd, unsigned event_mask, unsigned numid) {
    struct snd_ctl_event event;
    struct pollfd p = { fd, POLLIN };
    if (poll(&p, 1, 1000) != 1 || read(fd, &event, sizeof(event)) != sizeof(event)) return 0;
    return event.type == SNDRV_CTL_EVENT_ELEM && event.data.elem.mask == event_mask && event.data.elem.id.numid == numid;
}

static void test_control(void) {
    struct snd_ctl_card_info info;
    struct snd_pcm_info pcm;
    int value, device = -1;
    int fd = open(control_path, O_RDWR | O_NONBLOCK), other = open(control_path, O_RDWR | O_NONBLOCK);

    CHECK(fd >= 0 && other >= 0);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PVERSION, &value) && value >> 16 == 2);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info));
    CHECK(info.card == card && !strcmp((char*)info.driver, driver) && !strcmp((char*)info.id, card_id));
    CHECK(strcmp(driver, "virtio-snd") || (!strcmp((char*)info.name, "VirtIO SoundCard") && !strncmp((char*)info.longname, "VirtIO SoundCard at ", 20)));
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, (void*)8), EFAULT);
    FAILS(ioctl(fd, _IO('U', 0xEE)), ENOTTY);

    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) && device == 0);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) && device == -1);
    memset(&pcm, 0, sizeof(pcm));
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm) && pcm.card == card && pcm.subdevices_count == 1);
    pcm.subdevice = 7;
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm), ENXIO);
    pcm.device = 5;
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm), ENXIO);
    pcm.stream = 2;
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm), EINVAL);

    // Reading without subscribing
    struct snd_ctl_event event;
    FAILS(read(fd, &event, sizeof(event)), EBADFD);
    value = 1;
    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &value));
    value = -1;
    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &value) && value == 1);
    FAILS(read(other, &event, sizeof(event)), EAGAIN);
    close(fd);
    close(other);
}

static void test_user_controls(void) {
    int fd = open(control_path, O_RDWR), other = open(control_path, O_RDWR | O_NONBLOCK), one = 1;
    unsigned before = count_controls(fd);
    struct snd_ctl_elem_info info = volume_info("Test Playback Volume");
    struct snd_ctl_elem_value value = { 0 }, copy;
    static unsigned tlv[2 + 4], back[2 + 4];

    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &one));
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &info));
    unsigned numid = info.id.numid;
    CHECK(numid && count_controls(fd) == before + 1);
    CHECK(next_event(other, SNDRV_CTL_EVENT_MASK_ADD, numid));
    info = volume_info("Test Playback Volume");
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EBUSY);

    // It belongs to the one who made it, until that says otherwise
    value.id.numid = numid;
    value.value.integer.value[0] = 30;
    value.value.integer.value[1] = 70;
    copy = value;
    FAILS(ioctl(other, SNDRV_CTL_IOCTL_ELEM_WRITE, &copy), EPERM);
    memset(&info, 0, sizeof(info));
    info.id.numid = numid;
    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_ELEM_INFO, &info));
    CHECK((info.access & SNDRV_CTL_ELEM_ACCESS_LOCK) && !(info.access & SNDRV_CTL_ELEM_ACCESS_OWNER));
    CHECK(info.owner == getpid() && info.value.integer.max == 100 && info.count == 2);
    CHECK(!strcmp((char*)info.id.name, "Test Playback Volume"));
    FAILS(ioctl(other, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &info.id), EPERM);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &info.id));
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &info.id), EINVAL);

    // Values. Only a change is an event.
    copy = value;
    CHECK(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &copy) == 0);
    CHECK(next_event(other, SNDRV_CTL_EVENT_MASK_VALUE, numid));
    copy = value;
    CHECK(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &copy) == 0);
    struct snd_ctl_event event;
    FAILS(read(other, &event, sizeof(event)), EAGAIN);
    memset(&copy, 0, sizeof(copy));
    copy.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    strcpy((char*)copy.id.name, "Test Playback Volume");
    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_ELEM_READ, &copy));
    CHECK(copy.id.numid == numid && copy.value.integer.value[0] == 30 && copy.value.integer.value[1] == 70);
    strcpy((char*)copy.id.name, "Nothing");
    copy.id.numid = 0;
    FAILS(ioctl(other, SNDRV_CTL_IOCTL_ELEM_READ, &copy), ENOENT);

    // What the values mean in dB
    tlv[0] = numid;
    tlv[1] = 16;
    tlv[2] = SNDRV_CTL_TLVT_DB_SCALE;
    tlv[3] = 8;
    tlv[4] = (unsigned)-5000;
    tlv[5] = 50;
    memcpy(back, tlv, 8);
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_TLV_READ, back), ENXIO);
    CHECK(ioctl(fd, SNDRV_CTL_IOCTL_TLV_WRITE, tlv) >= 0);
    CHECK(!ioctl(other, SNDRV_CTL_IOCTL_TLV_READ, back) && !memcmp(tlv, back, sizeof(tlv)));

    // Only its owner removes a locked one
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LOCK, &info.id));
    FAILS(ioctl(other, SNDRV_CTL_IOCTL_ELEM_LOCK, &info.id), EBUSY);
    FAILS(ioctl(other, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id), EBUSY);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id));
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id), ENOENT);
    CHECK(count_controls(fd) == before);

    // A list with names, and several at once
    static const char names[] = "Mic\0Line\0CD";
    struct snd_ctl_elem_info list = volume_info("Test Source");
    list.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
    list.count = 1;
    list.owner = 3;
    list.value.enumerated.items = 3;
    list.value.enumerated.names_ptr = (uintptr_t)names;
    list.value.enumerated.names_length = sizeof(names);
    list.access = 0;
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &list) && count_controls(fd) == before + 3);
    memset(&info, 0, sizeof(info));
    info.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    info.id.index = 2;
    strcpy((char*)info.id.name, "Test Source");
    info.value.enumerated.item = 1;
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info));
    CHECK(info.id.numid == list.id.numid + 2 && !strcmp(info.value.enumerated.name, "Line"));
    info.value.enumerated.item = 99;
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) && !strcmp(info.value.enumerated.name, "CD"));
    memset(&copy, 0, sizeof(copy));
    copy.id.numid = info.id.numid;
    copy.value.enumerated.item[0] = 2;
    CHECK(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &copy) == 0);

    struct snd_ctl_elem_id ids[8];
    struct snd_ctl_elem_list some = { .offset = before + 1, .space = 8, .pids = ids };
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &some));
    CHECK(some.used == 2 && some.count == before + 3 && ids[0].index == 1 && ids[1].index == 2);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_ELEM_REMOVE, &list.id) && count_controls(fd) == before);

    // Things that make no sense
    info = volume_info("");
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EINVAL);
    info = volume_info("Test");
    info.count = 0;
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EINVAL);
    info = volume_info("Test");
    info.type = 77;
    FAILS(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EINVAL);
    close(other);
    close(fd);
}

// Parameters -------------------------------------------------------------------------------

static void test_params(void) {
    struct snd_pcm_hw_params hw;
    int value, fd = open(playback_path, O_RDWR | O_NONBLOCK);

    CHECK(fd >= 0);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, &value) && value >> 16 == 2);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_OPEN);

    // alsa-lib does this first
    struct snd_pcm_sync_ptr sync = { 0 };
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) && sync.s.status.state == SNDRV_PCM_STATE_OPEN);

    // Everything that is possible
    any_params(&hw);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw));
    CHECK(hw.info & SNDRV_PCM_INFO_INTERLEAVED && hw.info & SNDRV_PCM_INFO_MMAP);
    CHECK(mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0] & 1U << SNDRV_PCM_FORMAT_S16_LE);
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS)->min <= 2 && interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS)->max >= 2);
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->min <= 44100 && interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->max >= 48000);
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_BYTES)->max >= 65536);

    // What depends on each other follows
    set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    set_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw));
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS)->min == 32 && interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS)->max == 32);
    CHECK(hw.msbits == 16 && (hw.cmask & 1U << SNDRV_PCM_HW_PARAM_FRAME_BITS) && !hw.rmask);

    // A rate in between becomes the possible ones, unless all are
    *interval(&hw, SNDRV_PCM_HW_PARAM_RATE) = (struct snd_interval) { .min = 40000, .max = 47000 };
    hw.rmask = 1U << SNDRV_PCM_HW_PARAM_RATE;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw));
    if (interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->max == 47000) {
        set_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, 44100);
        CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw));
    }
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->min == 44100 && interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->max == 44100);
    CHECK(hw.rate_num == 44100 && hw.rate_den == 1);

    // 10 ms are 441 frames, which only some hardware can do
    set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_TIME, 10000);
    if (!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw)) {
        CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min == 441 && interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->max == 441);
        CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->min == 1764);
    } else {
        CHECK(errno == EINVAL && strcmp(driver, "virtio-snd"));
    }

    // Contradictions
    set_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 200);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw), EINVAL);
    any_params(&hw);
    set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    set_interval(&hw, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 8);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw), EINVAL);

    // The kernel chooses the rest
    any_params(&hw);
    set_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, RATE);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw));
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min == interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->max);
    CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS)->min == interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS)->max);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_SETUP);

    // Again with others, and none
    stereo(&hw, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 1024, 4);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw));
    char path[96];
    snprintf(path, sizeof(path), "/proc/asound/card%d/pcm0p/sub0/hw_params", card);
    CHECK(has_line(path, "period_size: 1024\n") == 1 && has_line(path, "rate: 48000 (48000/1)\n") == 1);
    CHECK(has_line(path, "format: S16_LE\n") == 1 && has_line(path, "access: RW_INTERLEAVED\n") == 1);

    struct snd_pcm_channel_info channel = { .channel = 1 };
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_CHANNEL_INFO, &channel) && channel.first == 16 && channel.step == 32);
    channel.channel = 2;
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_CHANNEL_INFO, &channel), EINVAL);

    struct snd_pcm_sw_params sw = default_sw(1024, 4096);
    sw.avail_min = 0;
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), EINVAL);
    sw = default_sw(1024, 4096);
    sw.silence_size = 10;
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), EINVAL);
    sw = default_sw(1024, 4096);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw));

    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_FREE) && state_of(fd) == SNDRV_PCM_STATE_OPEN);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_HW_FREE), EBADFD);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_PREPARE), EBADFD);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), EBADFD);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_START), EBADFD);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_DROP), EBADFD);
    FAILS(ioctl(fd, _IO('A', 0xEE)), ENOTTY);
    close(fd);
}

// Playing ----------------------------------------------------------------------------------

static void test_play(void) {
    int fd = open_playback(0);
    frame_t* data = make_segment(0);
    int length = LENGTH(0);
    struct snd_pcm_status status = { 0 };

    CHECK(state_of(fd) == SNDRV_PCM_STATE_PREPARED);

    // It starts with a full buffer. Odd pieces, so that they cross the ends.
    CHECK(write_frames(fd, data, 1900) == 1900);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_PREPARED);
    long start = now_ms();
    CHECK(write_frames(fd, data + 1900, 20) == 20);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_RUNNING);

    for (int done = 1920; done < length;) {
        int part = length - done < 777 ? length - done : 777;
        long result = write_frames(fd, data + done, part);
        CHECK(result == part);
        if (result <= 0) break;
        done += result;
    }

    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &status));
    CHECK(status.appl_ptr == (unsigned long)length && status.hw_ptr <= status.appl_ptr && status.avail <= 1920);
    CHECK(status.tstamp.tv_sec || status.tstamp.tv_nsec);

    // The end is not a whole period
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    CHECK(state_of(fd) == SNDRV_PCM_STATE_SETUP);
    long took = now_ms() - start;
    CHECK(took > length * 1000L / RATE - 60 && took < length * 1000L / RATE + 2000);
    free(data);

    // Again, on the same file
    data = make_segment(1);
    length = LENGTH(1);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    CHECK(write_frames(fd, data, length) == length);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    free(data);
    close(fd);
}

static void test_plain_write(void) {
    int fd = open_playback(0);
    frame_t* data = make_segment(2);
    long size = LENGTH(2) * FRAME, done = 0;

    while (done < size) {
        long result = write(fd, (char*)data + done, size - done);
        CHECK(result > 0 && result % FRAME == 0);
        if (result <= 0) break;
        done += result;
    }

    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    FAILS(read(fd, data, 64), EINVAL);
    free(data);
    close(fd);
}

static int sync_pointers(int fd, struct snd_pcm_sync_ptr* sync, unsigned flags) {
    sync->flags = flags;
    return ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, sync);
}

// Like alsa-lib does it: the data goes straight into the buffer
static void test_mmap(void) {
    int fd = open_stream(playback_path, 0, SNDRV_PCM_ACCESS_MMAP_INTERLEAVED, 512, 4), started = 0;
    unsigned buffer = 2048, length = LENGTH(3);
    frame_t* data = make_segment(3);
    frame_t* area = mmap(NULL, buffer * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct snd_pcm_sync_ptr sync = { 0 };
    unsigned long appl_ptr = 0;

    CHECK(area != MAP_FAILED);
    if (area == MAP_FAILED) return;
    CHECK(area[0].left == 0 && area[buffer - 1].right == 0);

    // The status can be read, but not changed. The other page only exists if the driver allows it.
    int version = SNDRV_PCM_VERSION, asks = !!(stream_info & SNDRV_PCM_INFO_SYNC_APPLPTR);
    if (asks) CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS_NEW) == MAP_FAILED);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_USER_PVERSION, &version));
    struct snd_pcm_mmap_status* status = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS_NEW);
    CHECK(status != MAP_FAILED && status->state == SNDRV_PCM_STATE_PREPARED);
    struct snd_pcm_mmap_status* writable = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS_NEW);
    CHECK(writable != MAP_FAILED && KILLED(CHILD(writable->state = 77), SIGSEGV));
    munmap(writable, 4096);
    struct snd_pcm_mmap_control* control = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW);
    CHECK((control == MAP_FAILED) == asks);
    if (!asks) CHECK(control->avail_min == 512);
    CHECK(mmap(NULL, 1 << 24, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED);

    while (appl_ptr < length) {
        CHECK(!sync_pointers(fd, &sync, SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN));
        CHECK(sync.c.control.appl_ptr == appl_ptr && sync.s.status.hw_ptr <= appl_ptr);
        unsigned long avail = sync.s.status.hw_ptr + buffer - appl_ptr;

        if (!avail || (started && avail < 512)) {
            struct pollfd p = { fd, POLLOUT };
            CHECK(poll(&p, 1, 2000) == 1 && p.revents == POLLOUT);
            if (p.revents != POLLOUT) break;
            continue;
        }

        if (avail > length - appl_ptr) avail = length - appl_ptr;
        for (unsigned long i = 0; i < avail; i++) area[(appl_ptr + i) % buffer] = data[appl_ptr + i];
        appl_ptr += avail;
        sync.c.control.appl_ptr = appl_ptr;
        CHECK(!sync_pointers(fd, &sync, SNDRV_PCM_SYNC_PTR_AVAIL_MIN));
        if (!started) CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_START));
        started = 1;
    }

    CHECK(status->state == SNDRV_PCM_STATE_RUNNING);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    CHECK(status->state == SNDRV_PCM_STATE_SETUP && (asks ? status->hw_ptr == length : status->hw_ptr >= length));

    // Pointers that make no sense
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    sync.c.control.appl_ptr = ~0UL;
    FAILS(sync_pointers(fd, &sync, SNDRV_PCM_SYNC_PTR_AVAIL_MIN), EINVAL);
    sync.c.control.appl_ptr = buffer * 3;
    if (asks) FAILS(sync_pointers(fd, &sync, SNDRV_PCM_SYNC_PTR_AVAIL_MIN), EINVAL);

    // The memory stays when the file is closed
    munmap(status, 4096);
    if (!asks) munmap(control, 4096);
    close(fd);
    area[7].left = 7;
    CHECK(area[7].left == 7);
    munmap(area, buffer * FRAME);
    free(data);
}

static void test_pause(void) {
    int fd = open_playback(0);
    frame_t* data = make_segment(4);
    int length = LENGTH(4);
    struct snd_pcm_status status = { 0 }, later = { 0 };

    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 1), EBADFD);
    CHECK(write_frames(fd, data, 4000) == 4000);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 1));
    CHECK(state_of(fd) == SNDRV_PCM_STATE_PAUSED);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 1), EBADFD);
    sleep_ms(60);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &status));
    sleep_ms(120);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &later));
    CHECK(status.hw_ptr == later.hw_ptr && later.state == SNDRV_PCM_STATE_PAUSED);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 0));
    CHECK(state_of(fd) == SNDRV_PCM_STATE_RUNNING);
    CHECK(write_frames(fd, data + 4000, length - 4000) == length - 4000);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));

    // Dropped while it is paused
    memset(data, 0, length * FRAME);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    CHECK(write_frames(fd, data, 1920) == 1920);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 1));
    settle();
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DROP) && state_of(fd) == SNDRV_PCM_STATE_SETUP);
    free(data);
    close(fd);
}

// From here on, everything that is played is silent

static void test_states(void) {
    static frame_t silence[8192];
    int fd = open_playback(O_NONBLOCK);
    long delay = -1;

    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_START), EPIPE);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &delay) && delay == 0);
    struct pollfd p = { fd, POLLOUT };
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);

    // As much as fits
    CHECK(write_frames(fd, silence, 8192) == 1920);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_RUNNING);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &delay) && delay > 0 && delay < 48000);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_START), EBADFD);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_PREPARE), EBUSY);
    struct snd_pcm_hw_params hw;
    stereo(&hw, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 480, 4);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw), EBADFD);

    // Nobody writes: it runs dry
    int waited = 0;
    while (state_of(fd) == SNDRV_PCM_STATE_RUNNING && waited++ < 300) sleep_ms(10);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_XRUN);
    FAILS(write_frames(fd, silence, 100), EPIPE);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &delay), EPIPE);
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLERR));
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) && state_of(fd) == SNDRV_PCM_STATE_PREPARED);

    // Without waiting, draining only begins
    CHECK(write_frames(fd, silence, 1920) == 1920);
    FAILS(ioctl(fd, SNDRV_PCM_IOCTL_DRAIN), EAGAIN);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_DRAINING);
    FAILS(write_frames(fd, silence, 100), EBADFD);
    waited = 0;
    while (state_of(fd) == SNDRV_PCM_STATE_DRAINING && waited++ < 300) sleep_ms(10);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_SETUP);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));

    // Draining with less than the threshold starts it
    fcntl(fd, F_SETFL, 0);
    CHECK(write_frames(fd, silence, on_linux ? 960 : 700) > 0);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_PREPARED);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) && state_of(fd) == SNDRV_PCM_STATE_SETUP);

    // Nothing at all
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) && state_of(fd) == SNDRV_PCM_STATE_SETUP);

    // Moving the pointer. The device has got the data already, so not back.
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    CHECK(write_frames(fd, silence, 1000) == 1000);
    unsigned long frames = 300;
    unsigned back = stream_info & SNDRV_PCM_INFO_NO_REWINDS ? 0 : 300;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_REWIND, &frames) && frames == back);
    frames = 5000;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_FORWARD, &frames) && frames == 920 + back);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_XRUN) == 0 && state_of(fd) == SNDRV_PCM_STATE_PREPARED);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_START));
    settle();
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_XRUN) && state_of(fd) == SNDRV_PCM_STATE_XRUN);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DROP) && state_of(fd) == SNDRV_PCM_STATE_SETUP);

    // Bad memory
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    FAILS(write_frames(fd, (void*)8, 100), EFAULT);
    CHECK(ioctl(fd, SNDRV_PCM_IOCTL_RESUME) == -1 && (errno == ENOSYS || errno == EBADFD));
    close(fd);
}

// The hardware goes on until the end of the period, and must not find old samples there
static void test_drain(void) {
    int fd = open_stream(playback_path, 0, SNDRV_PCM_ACCESS_MMAP_INTERLEAVED, 1024, 8);
    frame_t* area = mmap(NULL, 8192 * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(area != MAP_FAILED);
    for (int i = 0; i < 8192; i++) area[i] = (frame_t) { 0, i < 700 ? 0 : 7 };

    struct snd_pcm_sync_ptr sync = { .flags = SNDRV_PCM_SYNC_PTR_AVAIL_MIN };
    sync.c.control.appl_ptr = 700;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync));
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) && state_of(fd) == SNDRV_PCM_STATE_SETUP);
    int silent = 0;
    while (silent < 8192 && !area[silent].right) silent++;
    // The virtio card gets the exact length
    CHECK(!strcmp(driver, "virtio-snd") || silent >= 2048);
    munmap(area, 8192 * FRAME);
    close(fd);
}

static void test_signal(void) {
    static frame_t silence[96000];
    int fd = open_playback(0);
    set_handler(SIGALRM, handler, 0);
    got[SIGALRM] = 0;
    ualarm(150000, 0);

    // What was written until then counts
    long result = write_frames(fd, silence, 96000);
    CHECK(got[SIGALRM] == 1 && result >= 1920 && result < 48000);
    close(fd);
}

static void test_sharing(void) {
    static frame_t silence[1920];
    int fd = open_playback(0);
    FAILS(open(playback_path, O_RDWR | O_NONBLOCK), EBUSY);

    // The same stream for two
    int second = open(playback_path, O_RDWR | O_NONBLOCK | O_APPEND);
    CHECK(second >= 0 && state_of(second) == SNDRV_PCM_STATE_PREPARED);
    CHECK(write_frames(second, silence, 1920) == 1920 && state_of(fd) == SNDRV_PCM_STATE_RUNNING);
    close(fd);
    CHECK(state_of(second) == SNDRV_PCM_STATE_RUNNING || state_of(second) == SNDRV_PCM_STATE_XRUN);

    // open() waits until it is free
    long start = now_ms();
    pid_t pid = fork();
    if (!pid) {
        close(second);
        int third = open(playback_path, O_RDWR);
        _exit(third >= 0 && now_ms() - start >= 140 ? 0 : 1);
    }
    sleep_ms(150);
    close(second);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && EXITED(status, 0));
    FAILS(open(playback_path, O_RDWR | O_NONBLOCK | O_APPEND), EBADFD);
}

// Recording --------------------------------------------------------------------------------

static void test_capture(void) {
    static frame_t data[RATE];
    int fd = open_stream(capture_path, 0, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 480, 4);
    struct snd_pcm_sw_params sw = default_sw(480, 1920);
    sw.start_threshold = 1;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw));

    // Reading starts it, and takes as long as the sound
    long start = now_ms();
    CHECK(read_frames(fd, data, 9600) == 9600);
    long took = now_ms() - start;
    CHECK(took > 140 && took < 2200);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_RUNNING);
    CHECK(read(fd, data, 1920) == 1920);
    struct pollfd p = { fd, POLLIN };
    CHECK(poll(&p, 1, 1000) == 1 && p.revents == POLLIN);

    // What was recorded can still be read after the end
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    int state = state_of(fd);
    CHECK(state == SNDRV_PCM_STATE_DRAINING || state == SNDRV_PCM_STATE_SETUP);
    if (state == SNDRV_PCM_STATE_DRAINING) {
        long rest = on_linux ? 1 : read_frames(fd, data, 48000);
        CHECK(rest > 0 && rest <= 1920);
        CHECK(on_linux || state_of(fd) == SNDRV_PCM_STATE_SETUP);
    }

    // Nobody reads
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) && !ioctl(fd, SNDRV_PCM_IOCTL_START));
    int waited = 0;
    while (state_of(fd) == SNDRV_PCM_STATE_RUNNING && waited++ < 300) sleep_ms(10);
    CHECK(state_of(fd) == SNDRV_PCM_STATE_XRUN);
    FAILS(read_frames(fd, data, 100), EPIPE);
    close(fd);
}

// Both directions start and stop together
static void test_link(void) {
    static frame_t data[1920];
    int out = open_playback(0), in = open_stream(capture_path, 0, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 480, 4);

    FAILS(ioctl(out, SNDRV_PCM_IOCTL_UNLINK), EALREADY);
    FAILS(ioctl(out, SNDRV_PCM_IOCTL_LINK, 0), EBADFD);
    CHECK(!ioctl(in, SNDRV_PCM_IOCTL_LINK, out));
    FAILS(ioctl(in, SNDRV_PCM_IOCTL_LINK, out), EALREADY);
    CHECK(write_frames(out, data, 1000) == 1000);
    CHECK(!ioctl(in, SNDRV_PCM_IOCTL_START));
    CHECK(state_of(in) == SNDRV_PCM_STATE_RUNNING && state_of(out) == SNDRV_PCM_STATE_RUNNING);
    settle();
    CHECK(!ioctl(out, SNDRV_PCM_IOCTL_DROP));
    CHECK(state_of(in) == SNDRV_PCM_STATE_SETUP && state_of(out) == SNDRV_PCM_STATE_SETUP);
    CHECK(!ioctl(in, SNDRV_PCM_IOCTL_PREPARE));
    CHECK(state_of(in) == SNDRV_PCM_STATE_PREPARED && state_of(out) == SNDRV_PCM_STATE_PREPARED);
    CHECK(!ioctl(out, SNDRV_PCM_IOCTL_UNLINK));
    CHECK(!ioctl(in, SNDRV_PCM_IOCTL_START));
    CHECK(state_of(in) == SNDRV_PCM_STATE_RUNNING && state_of(out) == SNDRV_PCM_STATE_PREPARED);
    settle();
    CHECK(!ioctl(in, SNDRV_PCM_IOCTL_DROP) && !ioctl(in, SNDRV_PCM_IOCTL_PREPARE));

    // Closed while it is linked
    CHECK(!ioctl(out, SNDRV_PCM_IOCTL_LINK, in));
    close(out);
    CHECK(state_of(in) == SNDRV_PCM_STATE_PREPARED);
    close(in);
}

// Timers -----------------------------------------------------------------------------------

static int open_timer(int class, int device, int subdevice) {
    struct snd_timer_select select = {
        .id = { .dev_class = class, .card = class == SNDRV_TIMER_CLASS_PCM ? card : -1, .device = device, .subdevice = subdevice },
    };
    int one = 1, fd = open("/dev/snd/timer", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_TREAD, &one));
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_SELECT, &select));
    return fd;
}

static void test_timer(void) {
    int fd = open("/dev/snd/timer", O_RDWR | O_NONBLOCK);
    struct snd_timer_id id = { .dev_class = -1 };
    struct snd_timer_params params = { .flags = SNDRV_TIMER_PSFLG_AUTO, .ticks = 20, .queue_size = 64 };
    struct snd_timer_tread event;
    struct snd_timer_info info;
    int version;

    CHECK(fd >= 0);
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_PVERSION, &version) && version >> 16 == 2);
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_NEXT_DEVICE, &id));
    CHECK(id.dev_class == SNDRV_TIMER_CLASS_GLOBAL && id.device == SNDRV_TIMER_GLOBAL_SYSTEM);
    FAILS(ioctl(fd, SNDRV_TIMER_IOCTL_START), EBADFD);
    FAILS(ioctl(fd, SNDRV_TIMER_IOCTL_PARAMS, &params), EBADFD);
    close(fd);

    fd = open_timer(SNDRV_TIMER_CLASS_GLOBAL, SNDRV_TIMER_GLOBAL_SYSTEM, 0);
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_INFO, &info) && !strcmp((char*)info.id, "system"));
    long tick = info.resolution;
    CHECK(tick >= 1000000 && tick <= 10000000);
    params.queue_size = 5;
    FAILS(ioctl(fd, SNDRV_TIMER_IOCTL_PARAMS, &params), EINVAL);
    params.queue_size = 64;
    params.filter = 1 << SNDRV_TIMER_EVENT_TICK | 1 << SNDRV_TIMER_EVENT_START | 1 << SNDRV_TIMER_EVENT_STOP;
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_PARAMS, &params));
    FAILS(read(fd, &event, sizeof(event)), EAGAIN);

    long start = now_ms(), ticks = 0;
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_START));
    CHECK(read(fd, &event, sizeof(event)) == sizeof(event) && event.event == SNDRV_TIMER_EVENT_START);

    while (ticks < 100) {
        struct pollfd p = { fd, POLLIN };
        CHECK(poll(&p, 1, 2000) == 1);
        if (read(fd, &event, sizeof(event)) != sizeof(event)) break;
        CHECK(event.event == SNDRV_TIMER_EVENT_TICK && event.val >= 20);
        ticks += event.val;
    }

    long took = now_ms() - start, expected = ticks * tick / 1000000;
    CHECK(took >= expected - 10 && took < expected + 1000);
    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_STOP));
    sleep_ms(50);
    while (read(fd, &event, sizeof(event)) > 0) { }
    CHECK(event.event == SNDRV_TIMER_EVENT_STOP);
    close(fd);
}

// The periods of a stream as a clock, which dmix uses
static void test_pcm_timer(void) {
    static frame_t silence[RATE];
    int fd = open_timer(SNDRV_TIMER_CLASS_PCM, 0, SNDRV_PCM_STREAM_PLAYBACK);
    struct snd_timer_params params = { .flags = SNDRV_TIMER_PSFLG_AUTO, .ticks = 1, .filter = 1 << SNDRV_TIMER_EVENT_TICK };
    struct snd_timer_tread event;
    int ticks = 0, pcm = open_playback(0);

    CHECK(!ioctl(fd, SNDRV_TIMER_IOCTL_PARAMS, &params) && !ioctl(fd, SNDRV_TIMER_IOCTL_START));
    CHECK(write_frames(pcm, silence, 9600) == 9600);
    CHECK(!ioctl(pcm, SNDRV_PCM_IOCTL_DRAIN));
    while (read(fd, &event, sizeof(event)) == sizeof(event)) ticks += event.val;
    CHECK(ticks >= 18 && ticks <= 20);
    close(pcm);
    close(fd);
}

// Several threads use one file at once. Nothing special is expected, except that all of it
// ends and the stream still works.
static volatile int stop_stress;

static void* stress(void* arg) {
    static frame_t silence[4800];
    int fd = ((int*)arg)[0], what = ((int*)arg)[1];
    struct snd_pcm_status status;
    struct snd_pcm_hw_params hw;
    struct snd_pcm_sw_params sw = default_sw(480, 1920);

    for (unsigned i = 0; !stop_stress; i++) {
        switch (what) {
        case 0: write_frames(fd, silence, 100 + i % 3000); break;
        case 1: ioctl(fd, SNDRV_PCM_IOCTL_PREPARE); break;
        case 2: ioctl(fd, i % 2 ? SNDRV_PCM_IOCTL_DROP : SNDRV_PCM_IOCTL_START); sleep_ms(i % 7); break;
        case 3: ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &status); break;
        case 4:
            stereo(&hw, SNDRV_PCM_ACCESS_RW_INTERLEAVED, i % 2 ? 480 : 256, 4);
            if (!ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw)) ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw);
            sleep_ms(3);
            break;
        case 5: ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, i % 2); sleep_ms(2); break;
        case 6: ioctl(fd, SNDRV_PCM_IOCTL_LINK, ((int*)arg)[2]); sleep_ms(1); ioctl(fd, SNDRV_PCM_IOCTL_UNLINK); break;
        }
    }

    return NULL;
}

static void test_stress(void) {
    static frame_t silence[1920];
    int in = open_stream(capture_path, O_NONBLOCK, SNDRV_PCM_ACCESS_RW_INTERLEAVED, 480, 4);
    int fd = open_playback(O_NONBLOCK), args[7][3];
    pthread_t threads[7];

    stop_stress = 0;
    for (int i = 0; i < 7 && !on_linux; i++) {
        args[i][0] = fd, args[i][1] = i, args[i][2] = in;
        CHECK(!pthread_create(&threads[i], NULL, stress, args[i]));
    }
    if (on_linux) return;
    sleep_ms(1500);
    stop_stress = 1;
    for (int i = 0; i < 7; i++) pthread_join(threads[i], NULL);
    close(in);
    close(fd);

    // Closed in the middle of everything
    for (int i = 0; i < 20; i++) {
        fd = open_playback(0);
        write_frames(fd, silence, 1920);
        if (i % 2) sleep_ms(i);
        close(fd);
    }

    fd = open_playback(0);
    CHECK(write_frames(fd, silence, 1920) == 1920 && !ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    close(fd);
}

// Comparing --------------------------------------------------------------------------------

// All segments have to be there once, complete and in order. Silence between two frames only
// means that the machine was too slow. Some cards of QEMU forget the last milliseconds when a
// stream stops: SOUND_LOST is how many frames may be missing at the end of a segment, or at a pause.
static int check_file(const char* path) {
    int fd = open(path, O_RDONLY), segment = -1, position = 0, gaps = 0, silent = 1, others = 0;
    int allowed = getenv("SOUND_LOST") ? atoi(getenv("SOUND_LOST")) : 0, lost = 0;
    struct stat st;

    if (fd < 0 || fstat(fd, &st) || st.st_size <= 44) { printf("%s: no sound\n", path); return 1; }
    frame_t* data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);

    for (long i = 11; i < st.st_size / FRAME; i++) {
        if (!data[i].left && !data[i].right) { silent = 1; continue; }

        if (segment >= 0 && data[i].left == 1 && position >= LENGTH(segment) - allowed) {
            lost += LENGTH(segment) - position;
            position = LENGTH(segment);
        }

        // Or when it pauses
        if (segment >= 0 && data[i].right == 1000 * (segment + 1) && data[i].left > position + 1 &&
            data[i].left <= position + 1 + allowed) {
            lost += data[i].left - 1 - position;
            position = data[i].left - 1;
        }

        if (segment < 0 || position == LENGTH(segment)) {
            segment++;
            position = 0;
            silent = 0;
        }

        if (segment >= SEGMENTS || data[i].right != 1000 * (segment + 1) || data[i].left != position + 1) {
            if (others++ < 5)
                printf("frame %ld is %d, %d instead of %d, %d\n", i, data[i].left, data[i].right, position + 1, 1000 * (segment + 1));
            continue;
        }

        gaps += silent;
        silent = 0;
        position++;
    }

    int good = segment == SEGMENTS - 1 && position >= LENGTH(segment) - allowed && !others;
    if (lost) printf("%d frames were lost by the card\n", lost);
    printf("%d of %d segments, %d wrong frames, %d gaps: %s\n", segment + 1, SEGMENTS, others, gaps, good ? "good" : "BAD");
    return !good;
}

int main(int argc, char** argv) {
    static const struct test all[] = {
        { "files", test_files }, { "control", test_control }, { "user controls", test_user_controls },
        { "params", test_params }, { "play", test_play }, { "plain write", test_plain_write }, { "mmap", test_mmap },
        { "pause", test_pause }, { "states", test_states }, { "drain", test_drain }, { "signal", test_signal }, { "sharing", test_sharing },
        { "capture", test_capture }, { "link", test_link }, { "timer", test_timer }, { "pcm timer", test_pcm_timer },
        { "stress", test_stress },
    };

    on_linux = getenv("SOUND_ON_LINUX") != NULL;
    if (getenv("SOUND_DRIVER")) driver = getenv("SOUND_DRIVER");

    if (argc == 3 && !strcmp(argv[1], "--check")) return check_file(argv[2]);

    find_card();

    if (card < 0) {
        printf("sound: skipped, there is no %s card\n", driver);
        return 0;
    }

    open_mixer();

    return run_tests(all, sizeof(all) / sizeof(all[0]), argc, argv);
}
