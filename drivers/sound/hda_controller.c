#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/time/timer.h>
#include "hda.h"

// The controller of High Definition Audio [3, 4]. Commands for the codecs go through a ring
// (CORB), and their answers come back in another one (RIRB). A stream reads or writes a buffer
// in memory, which is described by a list of its periods, and has a number (tag) on the link,
// by which a codec finds it.

#define REG_GCAP      0x00          // 16 bits: how many streams
#define REG_VMIN      0x02
#define REG_VMAJ      0x03
#define REG_GCTL      0x08
#define REG_WAKEEN    0x0C          // 16
#define REG_STATESTS  0x0E          // 16: codecs that are there
#define REG_INTCTL    0x20
#define REG_INTSTS    0x24
#define REG_CORBLBASE 0x40
#define REG_CORBUBASE 0x44
#define REG_CORBWP    0x48          // 16
#define REG_CORBRP    0x4A          // 16
#define REG_CORBCTL   0x4C          // 8
#define REG_CORBSIZE  0x4E          // 8
#define REG_RIRBLBASE 0x50
#define REG_RIRBUBASE 0x54
#define REG_RIRBWP    0x58          // 16
#define REG_RINTCNT   0x5A          // 16
#define REG_RIRBCTL   0x5C          // 8
#define REG_RIRBSTS   0x5D          // 8
#define REG_RIRBSIZE  0x5E          // 8
#define REG_DPLBASE   0x70
#define REG_DPUBASE   0x74

#define GCTL_RUN      0x001
#define GCTL_UNSOL    0x100
#define INT_GLOBAL    0x80000000U
#define INT_CONTROLLER 0x40000000U
#define RING_RESET    0x8000
#define RING_RUN      0x02
#define RIRB_IRQ      0x01
#define RIRB_STATUS   0x05
#define RIRB_UNSOLICITED 0x10

// Of a stream
#define SD_BASE   0x80
#define SD_SIZE   0x20
#define SD_CTL    0x00              // 24 bits
#define SD_STS    0x03              // 8
#define SD_LPIB   0x04              // position
#define SD_CBL    0x08              // length of the buffer
#define SD_LVI    0x0C              // 16: last entry of the list
#define SD_FIFOS  0x10              // 16
#define SD_FORMAT 0x12              // 16
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define SD_RESET  0x01
#define SD_RUN    0x02
#define SD_IRQS   0x1C              // period, FIFO, descriptor
#define SD_PERIOD 0x04
#define SD_PRIORITY 0x040000
#define SD_TAG(t) ((u32)(t) << 20)

#define RING_ENTRIES 256
#define RIRB_OFFSET  2048           // in the same page
#define MAX_STREAMS  30
#define MAX_CODECS   15
#define MAX_UNSOL    64
#define BDL_ENTRIES  256
#define BUFFER_BYTES (256U << 10)
#define ANSWER_MS    1000
#define LATE_TRIES   10             // ms

#define PCI_VENDOR_INTEL  0x8086
#define PCI_VENDOR_ATI    0x1002
#define PCI_VENDOR_AMD    0x1022
#define PCI_VENDOR_NVIDIA 0x10DE

struct bdl_entry { u32 low, high, length, irq; };

struct hda_stream {
    struct hda* hda;
    volatile u8* regs;
    u32 index, tag;
    bool used, running;
    struct snd_pcm_substream* substream;
    struct bdl_entry* bdl;
    u64 bdl_dma;
    u32 buffer_bytes, period_bytes, format;
    u32 late;
    struct timer_list late_timer;
};

struct hda {
    struct pci_dev* pdev;
    struct snd_card* card;
    volatile u8* regs;
    bool irq_registered, pcm_added;

    mutex_t command_mutex;
    spinlock_t lock;                // the rings, INTCTL, and which streams are used
    u32* corb;
    volatile u32* rirb;
    u64 ring_dma;
    u32 rirb_read;
    bool waiting;                   // for an answer
    u32 answer;
    u32 timeouts;                   // in a row

    struct { u8 address; u32 response; } unsol[MAX_UNSOL];
    u32 unsol_read, unsol_write;
    struct work_struct unsol_work;

    volatile u32* positions;        // written by the controller, 2 for each stream
    u64 positions_dma;
    u32 stream_count, in_count, out_count;
    struct hda_stream streams[MAX_STREAMS];
    struct hda_codec* codecs[MAX_CODECS];
    struct hda_pcm* pcms[SNDRV_PCM_DEVICES];
};

static u8 read8(struct hda* hda, u32 reg) { return *(hda->regs + reg); }
static u16 read16(struct hda* hda, u32 reg) { return *(volatile u16*)(hda->regs + reg); }
static u32 read32(struct hda* hda, u32 reg) { return *(volatile u32*)(hda->regs + reg); }
static void write8(struct hda* hda, u32 reg, u8 value) { *(hda->regs + reg) = value; }
static void write16(struct hda* hda, u32 reg, u16 value) { *(volatile u16*)(hda->regs + reg) = value; }
static void write32(struct hda* hda, u32 reg, u32 value) { *(volatile u32*)(hda->regs + reg) = value; }

static u16 sd_read16(struct hda_stream* s, u32 reg) { return *(volatile u16*)(s->regs + reg); }
static u32 sd_read32(struct hda_stream* s, u32 reg) { return *(volatile u32*)(s->regs + reg); }
static void sd_write8(struct hda_stream* s, u32 reg, u8 value) { *(s->regs + reg) = value; }
static void sd_write16(struct hda_stream* s, u32 reg, u16 value) { *(volatile u16*)(s->regs + reg) = value; }
static void sd_write32(struct hda_stream* s, u32 reg, u32 value) { *(volatile u32*)(s->regs + reg) = value; }

// The status is in the upper 8 bits, and is cleared by writing ones
static void sd_control(struct hda_stream* s, u32 clear, u32 set) {
    sd_write32(s, SD_CTL, (sd_read32(s, SD_CTL) & 0xFFFFFF & ~clear) | set);
}

#define wait_until(condition, us) \
    ({ \
        u32 left_ = (us) / 10; \
        while (!(condition) && left_) { \
            udelay(10); \
            left_--; \
        } \
        (condition); \
    })

// Commands --------------------------------------------------------------------------------------

// With the lock
static void read_answers(struct hda* hda) {
    write8(hda, REG_RIRBSTS, RIRB_STATUS);

    u32 write = read16(hda, REG_RIRBWP);

    if (write >= RING_ENTRIES) return;      // the device is gone

    while (hda->rirb_read != write) {
        hda->rirb_read = (hda->rirb_read + 1) % RING_ENTRIES;

        u32 response = hda->rirb[hda->rirb_read * 2], from = hda->rirb[hda->rirb_read * 2 + 1];

        if (!(from & RIRB_UNSOLICITED)) {
            hda->answer = response;
            hda->waiting = false;
            continue;
        }

        // A jack has changed. That takes commands, so it is done by a task.
        if (hda->unsol_write - hda->unsol_read == MAX_UNSOL) continue;

        hda->unsol[hda->unsol_write % MAX_UNSOL].address = from & 0xF;
        hda->unsol[hda->unsol_write++ % MAX_UNSOL].response = response;
        schedule_work(&hda->unsol_work);
    }
}

static bool answered(struct hda* hda) {
    u64 flags = lock_acquire_irqsave(&hda->lock);

    read_answers(hda);

    bool done = !hda->waiting;

    lock_release_irqrestore(&hda->lock, flags);

    return done;
}

static bool wait_for_answer(struct hda* hda) {
    // Usually it takes two frames of the link, 42 us
    if (wait_until(answered(hda), 500)) return true;

    u64 end = timer_ticks() + ANSWER_MS;

    while (timer_ticks() < end) {
        timer_sleep_ms(1);

        if (answered(hda)) return true;
    }

    return false;
}

u32 hda_command(struct hda_codec* codec, u32 nid, u32 verb, u32 data) {
    struct hda* hda = codec->hda;
    u32 command = (u32)codec->address << 28 | nid << 20 | verb << 8 | data;
    u32 answer = 0;

    mutex_lock(&hda->command_mutex);

    if (hda->timeouts < 3) {
        u64 flags = lock_acquire_irqsave(&hda->lock);
        u32 next = (read16(hda, REG_CORBWP) + 1) % RING_ENTRIES;

        hda->waiting = true;
        hda->corb[next] = command;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        write16(hda, REG_CORBWP, next);
        lock_release_irqrestore(&hda->lock, flags);

        if (wait_for_answer(hda)) {
            answer = hda->answer;
            hda->timeouts = 0;
        } else if (!snd_card_gone(hda->card)) {
            pr_warn("hda %s: no answer to command 0x%08x\n", hda->pdev->dev.name, command);

            if (++hda->timeouts == 3)
                pr_err("hda %s: giving up on the codecs\n", hda->pdev->dev.name);
        }
    }

    mutex_unlock(&hda->command_mutex);

    return answer;
}

static void unsolicited(struct work_struct* work) {
    struct hda* hda = container_of(work, struct hda, unsol_work);

    while (true) {
        u64 flags = lock_acquire_irqsave(&hda->lock);
        bool any = hda->unsol_read != hda->unsol_write;
        u32 at = any ? hda->unsol_read++ % MAX_UNSOL : 0;
        u8 address = hda->unsol[at].address;
        u32 response = hda->unsol[at].response;

        lock_release_irqrestore(&hda->lock, flags);

        if (!any) return;

        struct hda_codec* codec = address < MAX_CODECS ? hda->codecs[address] : NULL;

        if (codec && codec->unsolicited)
            codec->unsolicited(codec, response);
    }
}

// Streams -----------------------------------------------------------------------------------------

static struct hda* to_hda(struct snd_pcm_substream* substream) {
    return ((struct hda_pcm*)substream->private_data)->codec->hda;
}

// The registers for streams are in this order: recording, playing, and those that can do both
static struct hda_stream* take_stream(struct hda* hda, bool playback) {
    struct hda_stream* found = NULL;
    u64 flags = lock_acquire_irqsave(&hda->lock);

    for (u32 i = 0; !found && i < hda->stream_count; i++) {
        bool input = i < hda->in_count, output = !input && i < hda->in_count + hda->out_count;

        if (!hda->streams[i].used && (playback ? !input : !output))
            found = &hda->streams[i];
    }

    if (found)
        found->used = true;

    lock_release_irqrestore(&hda->lock, flags);

    return found;
}

static int hda_open(struct snd_pcm_substream* substream) {
    struct hda_pcm* pcm = substream->private_data;
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct hda* hda = to_hda(substream);
    struct hda_stream* stream = take_stream(hda, substream->stream == SNDRV_PCM_STREAM_PLAYBACK);

    if (!stream) return -EBUSY;

    runtime->hw = (struct snd_pcm_hardware) {
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_PAUSE |
                SNDRV_PCM_INFO_BLOCK_TRANSFER,
        .formats = pcm->streams[substream->stream].formats, .rates = pcm->streams[substream->stream].rates,
        .rate_min = 8000, .rate_max = 192000,
        .channels_min = 2, .channels_max = pcm->streams[substream->stream].channels_max,
        .buffer_bytes_max = BUFFER_BYTES, .period_bytes_min = 128, .period_bytes_max = BUFFER_BYTES / 2,
        .periods_min = 2, .periods_max = 32,
    };
    runtime->private_data = stream;
    stream->substream = substream;

    const struct hda_pcm_ops* ops = pcm->streams[substream->stream].ops;
    int error = ops->open ? ops->open(pcm, substream) : 0;

    // Addresses in the list are multiples of 128
    if (!error)
        error = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
    if (error >= 0)
        error = snd_pcm_hw_constraint_step(runtime, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 128);
    if (error >= 0)
        error = snd_pcm_hw_constraint_step(runtime, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    if (error < 0) {
        stream->used = false;
        return error;
    }

    return 0;
}

static int hda_close(struct snd_pcm_substream* substream) {
    struct hda_pcm* pcm = substream->private_data;
    struct hda_stream* stream = substream->runtime->private_data;
    const struct hda_pcm_ops* ops = pcm->streams[substream->stream].ops;

    if (ops->close)
        ops->close(pcm, substream);

    u64 flags = lock_acquire_irqsave(&stream->hda->lock);

    stream->substream = NULL;
    stream->used = false;
    lock_release_irqrestore(&stream->hda->lock, flags);

    return 0;
}

static int hda_hw_free(struct snd_pcm_substream* substream) {
    struct hda_pcm* pcm = substream->private_data;

    pcm->streams[substream->stream].ops->cleanup(pcm, substream);

    return 0;
}

// The format of a stream, for the controller and the converters [3.7.1]
static u32 stream_format(const struct snd_pcm_runtime* runtime, u32 max_bits) {
    static const struct { u32 rate, bits; } rates[] = {
        { 8000, 0x0500 }, { 11025, 0x4300 }, { 16000, 0x0200 }, { 22050, 0x4100 }, { 32000, 0x0A00 },
        { 44100, 0x4000 }, { 48000, 0 }, { 88200, 0x4800 }, { 96000, 0x0800 }, { 176400, 0x5800 }, { 192000, 0x1800 },
    };
    u32 format = runtime->channels - 1;

    for (u32 i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        if (rates[i].rate == runtime->rate)
            format |= rates[i].bits;
    }

    int width = snd_pcm_format_width(runtime->format);

    if (width == 16) return format | 0x10;
    if (width == 8) return format;

    return format | (max_bits >= 32 ? 0x40 : max_bits >= 24 ? 0x30 : 0x20);
}

static void reset_stream(struct hda_stream* stream) {
    sd_control(stream, SD_RUN | SD_IRQS, 0);
    sd_control(stream, 0, SD_RESET);
    wait_until(sd_read32(stream, SD_CTL) & SD_RESET, 3000);
    sd_control(stream, SD_RESET, 0);

    if (!wait_until(!(sd_read32(stream, SD_CTL) & SD_RESET), 3000))
        pr_warn("hda %s: stream %u stays in reset\n", stream->hda->pdev->dev.name, stream->index);

    stream->hda->positions[stream->index * 2] = 0;
}

static int hda_prepare(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    struct hda_pcm* pcm = substream->private_data;
    struct hda_stream* stream = runtime->private_data;
    u32 period = frames_to_bytes(runtime, runtime->period_size);

    stream->buffer_bytes = frames_to_bytes(runtime, runtime->buffer_size);
    stream->period_bytes = period;
    stream->format = stream_format(runtime, pcm->streams[substream->stream].max_bits);
    reset_stream(stream);

    u32 entries = 0;

    for (u32 at = 0; at < stream->buffer_bytes && entries < BDL_ENTRIES; at += period) {
        u64 address = runtime->dma_addr + at;

        stream->bdl[entries++] = (struct bdl_entry) { address, address >> 32, period, !runtime->no_period_wakeup };
    }

    sd_control(stream, 0xFFFFFF, SD_TAG(stream->tag) | SD_PRIORITY);
    sd_write32(stream, SD_CBL, stream->buffer_bytes);
    sd_write16(stream, SD_FORMAT, stream->format);
    sd_write16(stream, SD_LVI, entries - 1);
    sd_write32(stream, SD_BDPL, stream->bdl_dma);
    sd_write32(stream, SD_BDPU, stream->bdl_dma >> 32);

    return pcm->streams[substream->stream].ops->prepare(pcm, substream, stream->tag, stream->format);
}

static int hda_trigger(struct snd_pcm_substream* substream, int command) {
    struct hda_stream* stream = substream->runtime->private_data;
    struct hda* hda = stream->hda;
    bool start = command == SNDRV_PCM_TRIGGER_START || command == SNDRV_PCM_TRIGGER_PAUSE_RELEASE;

    if (!start && command != SNDRV_PCM_TRIGGER_STOP && command != SNDRV_PCM_TRIGGER_PAUSE_PUSH) return -EINVAL;

    lock_acquire(&hda->lock);

    u32 irqs = read32(hda, REG_INTCTL), bit = 1U << stream->index;

    write32(hda, REG_INTCTL, start ? irqs | bit : irqs & ~bit);
    lock_release(&hda->lock);

    __atomic_store_n(&stream->running, start, __ATOMIC_RELEASE);

    if (start)
        sd_control(stream, 0, SD_RUN | SD_IRQS);
    else
        sd_control(stream, SD_RUN | SD_IRQS, 0);

    return 0;
}

static int hda_sync_stop(struct snd_pcm_substream* substream) {
    struct hda_stream* stream = substream->runtime->private_data;

    if (!wait_until(!(sd_read32(stream, SD_CTL) & SD_RUN), 5000))
        pr_warn("hda %s: stream %u does not stop\n", stream->hda->pdev->dev.name, stream->index);

    del_timer_sync(&stream->late_timer);

    return 0;
}

// What was played is counted at the link. What was recorded has to be in memory, too, which
// only the position in memory says.
static u32 position(struct hda_stream* stream) {
    u32 at = sd_read32(stream, SD_LPIB);

    if (stream->substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
        u32 written = stream->hda->positions[stream->index * 2];

        if (written)
            at = written;
    }

    return at < stream->buffer_bytes ? at : 0;
}

static snd_pcm_uframes_t hda_pointer(struct snd_pcm_substream* substream) {
    return bytes_to_frames(substream->runtime, position(substream->runtime->private_data));
}

// The interrupt can come a little before the position has reached the end of the period
static void period_over(struct hda_stream* stream) {
    struct snd_pcm_substream* substream = stream->substream;

    if (!substream || !__atomic_load_n(&stream->running, __ATOMIC_ACQUIRE)) return;

    if (position(stream) % stream->period_bytes > stream->period_bytes / 2 && stream->late++ < LATE_TRIES) {
        mod_timer(&stream->late_timer, timer_ticks() + 1);
        return;
    }

    stream->late = 0;
    snd_pcm_period_elapsed(substream);
}

static void late_period(struct timer_list* timer) {
    period_over(container_of(timer, struct hda_stream, late_timer));
}

static void hda_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct hda* hda = ctx;
    u32 status = read32(hda, REG_INTSTS);

    (void)frame;

    if (!status || status == ~0U) return;

    for (u32 left = status & ((1U << hda->stream_count) - 1); left; left &= left - 1) {
        struct hda_stream* stream = &hda->streams[__builtin_ctz(left)];
        u8 what = *(stream->regs + SD_STS);

        sd_write8(stream, SD_STS, what & SD_IRQS);

        if (what & SD_PERIOD)
            period_over(stream);
    }

    lock_acquire(&hda->lock);
    read_answers(hda);
    lock_release(&hda->lock);
}

static const struct snd_pcm_ops hda_ops = {
    .open = hda_open, .close = hda_close, .hw_free = hda_hw_free, .prepare = hda_prepare, .trigger = hda_trigger,
    .sync_stop = hda_sync_stop, .pointer = hda_pointer,
};

int hda_add_pcm(const struct hda_pcm* template, cstr name, int device) {
    struct hda* hda = template->codec->hda;

    // Another codec may have the number
    while (device < SNDRV_PCM_DEVICES && hda->pcms[device])
        device++;
    if (device >= SNDRV_PCM_DEVICES) return -ENOSPC;

    struct hda_pcm* pcm = kmalloc(sizeof(*pcm));

    if (!pcm) return -ENOMEM;

    *pcm = *template;
    hda->pcms[device] = pcm;

    int error = snd_pcm_new(hda->card, name, device, pcm->streams[0].ops ? 1 : 0, pcm->streams[1].ops ? 1 : 0,
                            &pcm->pcm);

    if (error) return error;

    strncpy(pcm->pcm->name, name, sizeof(pcm->pcm->name) - 1);

    for (int direction = 0; direction < SNDRV_PCM_STREAM_COUNT; direction++) {
        if (!pcm->streams[direction].ops) continue;

        pcm->pcm->streams[direction].substream->private_data = pcm;
        snd_pcm_set_ops(pcm->pcm, direction, &hda_ops);
    }

    return snd_pcm_set_managed_buffer_all(pcm->pcm, DMA_BIT_MASK(32), BUFFER_BYTES);
}

// The controller ------------------------------------------------------------------------------------

static bool reset_controller(struct hda* hda) {
    write16(hda, REG_STATESTS, 0x7FFF);
    write32(hda, REG_GCTL, 0);

    if (!wait_until(!(read32(hda, REG_GCTL) & GCTL_RUN), 100000)) return false;

    timer_sleep_ms(1);
    write32(hda, REG_GCTL, GCTL_RUN);

    if (!wait_until(read32(hda, REG_GCTL) & GCTL_RUN, 100000)) return false;

    // The codecs need 521 us to say that they are there [4.3]
    timer_sleep_ms(2);

    return true;
}

static void start_rings(struct hda* hda) {
    write8(hda, REG_CORBCTL, 0);
    write8(hda, REG_RIRBCTL, 0);
    wait_until(!((read8(hda, REG_CORBCTL) | read8(hda, REG_RIRBCTL)) & RING_RUN), 2000);

    write8(hda, REG_CORBSIZE, 2);
    write32(hda, REG_CORBLBASE, hda->ring_dma);
    write32(hda, REG_CORBUBASE, hda->ring_dma >> 32);
    write16(hda, REG_CORBWP, 0);
    write16(hda, REG_CORBRP, RING_RESET);

    // Some, such as those of NVIDIA, clear the bit on their own
    wait_until(read16(hda, REG_CORBRP) & RING_RESET, 100);
    write16(hda, REG_CORBRP, 0);
    wait_until(!(read16(hda, REG_CORBRP) & RING_RESET), 1000);

    write8(hda, REG_RIRBSIZE, 2);
    write32(hda, REG_RIRBLBASE, hda->ring_dma + RIRB_OFFSET);
    write32(hda, REG_RIRBUBASE, (hda->ring_dma + RIRB_OFFSET) >> 32);
    write16(hda, REG_RIRBWP, RING_RESET);
    write16(hda, REG_RINTCNT, 1);
    hda->rirb_read = 0;

    write8(hda, REG_CORBCTL, RING_RUN);
    write8(hda, REG_RIRBCTL, RING_RUN | RIRB_IRQ);
    write32(hda, REG_GCTL, read32(hda, REG_GCTL) | GCTL_UNSOL);
}

static void pci_update8(struct pci_dev* pdev, u8 offset, u8 mask, u8 value) {
    u32 shift = (offset & 3) * 8, reg = pci_read32(pdev->address, offset & ~3);

    pci_write32(pdev->address, offset & ~3, (reg & ~((u32)mask << shift)) | (u32)value << shift);
}

// The controller has to look into the caches of the CPU when it reads memory
static void set_up_snooping(struct pci_dev* pdev) {
    switch (pdev->vendor) {
    case PCI_VENDOR_ATI:
    case PCI_VENDOR_AMD:
        pci_update8(pdev, 0x42, 0x07, 0x02);
        break;
    case PCI_VENDOR_NVIDIA:
        pci_update8(pdev, 0x4E, 0x0F, 0x0F);
        pci_update8(pdev, 0x4D, 0x01, 0x01);
        pci_update8(pdev, 0x4C, 0x01, 0x01);
        break;
    case PCI_VENDOR_INTEL:
        pci_update8(pdev, 0x44, 0x07, 0x00);        // the usual priority on the bus
        break;
    }
}

static int set_up_streams(struct hda* hda) {
    u32 caps = read16(hda, REG_GCAP);

    hda->out_count = caps >> 12 & 0xF;
    hda->in_count = caps >> 8 & 0xF;
    hda->stream_count = hda->in_count + hda->out_count + (caps >> 3 & 0x1F);

    if (!hda->stream_count) return -ENODEV;
    if (hda->stream_count > MAX_STREAMS)
        hda->stream_count = MAX_STREAMS;

    for (u32 i = 0; i < hda->stream_count; i++) {
        struct hda_stream* stream = &hda->streams[i];

        stream->hda = hda;
        stream->index = i;
        stream->regs = hda->regs + SD_BASE + i * SD_SIZE;
        // Those for playing and recording have numbers of their own, if there are many
        stream->tag = hda->stream_count <= 15 || i < hda->in_count ? i + 1 : (i - hda->in_count) % 15 + 1;
        stream->bdl = dma_alloc_coherent(BDL_ENTRIES * sizeof(struct bdl_entry), DMA_BIT_MASK(32), &stream->bdl_dma);
        timer_setup(&stream->late_timer, late_period);

        if (!stream->bdl) return -ENOMEM;
    }

    hda->positions = dma_alloc_coherent(PAGE_SIZE, DMA_BIT_MASK(32), &hda->positions_dma);

    return hda->positions ? 0 : -ENOMEM;
}

static void hda_card_free(struct snd_card* card) {
    struct hda* hda = card->private_data;

    for (u32 i = 0; i < SNDRV_PCM_DEVICES; i++)
        kfree(hda->pcms[i]);
}

static void stop_hardware(struct hda* hda) {
    write32(hda, REG_INTCTL, 0);

    for (u32 i = 0; i < hda->stream_count; i++)
        sd_control(&hda->streams[i], SD_RUN | SD_IRQS, 0);

    write8(hda, REG_CORBCTL, 0);
    write8(hda, REG_RIRBCTL, 0);
    write32(hda, REG_DPLBASE, 0);
    wait_until(!((read8(hda, REG_CORBCTL) | read8(hda, REG_RIRBCTL)) & RING_RUN), 2000);
    write32(hda, REG_GCTL, 0);
    wait_until(!(read32(hda, REG_GCTL) & GCTL_RUN), 1000);
    pci_clear_master(hda->pdev);
}

// Nobody uses the hardware any more. The card can still be open.
static void release_hardware(struct hda* hda) {
    cancel_work_sync(&hda->unsol_work);

    for (u32 i = 0; i < MAX_CODECS; i++) {
        struct hda_codec* codec = hda->codecs[i];

        hda->codecs[i] = NULL;

        if (codec)
            hda_codec_free(codec);
    }

    if (hda->regs)
        stop_hardware(hda);
    if (hda->irq_registered)
        irq_unregister(pci_irq_vector(hda->pdev, 0), hda_interrupt, hda);

    cancel_work_sync(&hda->unsol_work);
    pci_free_irq_vectors(hda->pdev);

    for (u32 i = 0; i < hda->stream_count; i++) {
        del_timer_sync(&hda->streams[i].late_timer);

        if (hda->streams[i].bdl)
            dma_free_coherent(hda->streams[i].bdl, BDL_ENTRIES * sizeof(struct bdl_entry));
    }

    if (hda->positions)
        dma_free_coherent((void*)hda->positions, PAGE_SIZE);
    if (hda->corb)
        dma_free_coherent(hda->corb, PAGE_SIZE);
    if (hda->regs)
        iounmap((void*)hda->regs);
}

static int start(struct hda* hda) {
    struct pci_dev* pdev = hda->pdev;
    struct pci_area* area = &pdev->areas[0];

    hda->regs = ioremap(area->start, area->end - area->start + 1);
    hda->corb = dma_alloc_coherent(PAGE_SIZE, DMA_BIT_MASK(32), &hda->ring_dma);

    if (!hda->regs || !hda->corb) return -ENOMEM;

    hda->rirb = (volatile u32*)((u8*)hda->corb + RIRB_OFFSET);
    set_up_snooping(pdev);

    if (!reset_controller(hda)) {
        pr_err("hda %s: the controller cannot be reset\n", pdev->dev.name);
        return -EIO;
    }

    int error = set_up_streams(hda);

    if (error) return error;

    if (pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES) < 1 ||
        !irq_register(pci_irq_vector(pdev, 0), hda_interrupt, hda, "snd_hda"))
        return -EIO;

    hda->irq_registered = true;
    write32(hda, REG_DPUBASE, hda->positions_dma >> 32);
    write32(hda, REG_DPLBASE, (u32)hda->positions_dma | 1);
    start_rings(hda);
    write32(hda, REG_INTCTL, INT_GLOBAL | INT_CONTROLLER);

    return 0;
}

static int find_codecs(struct hda* hda) {
    u32 mask = read16(hda, REG_STATESTS) & 0x7FFF;
    int found = 0;

    for (u32 i = 0; i < MAX_CODECS; i++) {
        if (!(mask >> i & 1)) continue;

        struct hda_codec* codec = hda_codec_new(hda, hda->card, i);

        if (!codec) continue;

        hda->codecs[i] = codec;

        int error = hda_codec_setup(codec);

        if (error)
            pr_warn("hda %s: codec %u (%s) does not work (%d)\n", hda->pdev->dev.name, i, codec->name, error);
        else
            found++;
    }

    return found ? 0 : -ENODEV;
}

static cstr card_name(const struct pci_dev* pdev) {
    switch (pdev->vendor) {
    case PCI_VENDOR_INTEL: return "HDA Intel";
    case PCI_VENDOR_NVIDIA: return "HDA NVidia";
    case PCI_VENDOR_ATI: return "HDA ATI HDMI";
    case PCI_VENDOR_AMD: return "HD-Audio Generic";
    default: return "HD-Audio";
    }
}

static int hda_probe(struct pci_dev* pdev) {
    struct snd_card* card;

    if (!(pdev->areas[0].flags & IORESOURCE_MEM)) return -ENODEV;

    int error = snd_card_new(&pdev->dev, -1, NULL, sizeof(struct hda), &card);

    if (error) return error;

    struct hda* hda = card->private_data;

    hda->pdev = pdev;
    hda->card = card;
    card->private_free = hda_card_free;
    mutex_init(&hda->command_mutex);
    lock_init(&hda->lock);
    init_work(&hda->unsol_work, unsolicited);
    strcpy(card->driver, "HDA-Intel");
    strcpy(card->shortname, card_name(pdev));

    pci_enable_device(pdev);
    pci_set_master(pdev);
    error = start(hda);

    if (!error)
        snprintf(card->longname, sizeof(card->longname), "%s at 0x%lx irq %u", card->shortname, pdev->areas[0].start,
                 pci_irq_vector(pdev, 0));
    if (!error)
        error = find_codecs(hda);
    if (!error)
        error = snd_card_register(card);

    if (error) {
        snd_card_disconnect(card);
        release_hardware(hda);
        snd_card_free(card);
        return error;
    }

    for (u32 i = 0; i < MAX_CODECS; i++) {
        if (hda->codecs[i])
            hda_codec_add_files(hda->codecs[i]);
    }

    dev_set_drvdata(&pdev->dev, hda);

    return 0;
}

static void hda_remove(struct pci_dev* pdev) {
    struct hda* hda = dev_get_drvdata(&pdev->dev);
    struct snd_card* card = hda->card;

    snd_card_disconnect(card);
    release_hardware(hda);
    snd_card_free_when_closed(card);
}

static void hda_shutdown(struct pci_dev* pdev) {
    struct hda* hda = dev_get_drvdata(&pdev->dev);

    if (!hda) return;

    snd_card_disconnect(hda->card);
    cancel_work_sync(&hda->unsol_work);

    for (u32 i = 0; i < MAX_CODECS; i++) {
        if (hda->codecs[i] && hda->codecs[i]->quiet)
            hda->codecs[i]->quiet(hda->codecs[i]);
    }

    stop_hardware(hda);
    pr_info("hda %s: shut down\n", pdev->dev.name);
}

static const struct pci_device_id hda_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x040300, 0xFFFF00 }, { 0, 0, 0, 0 },
};

static struct pci_driver hda_driver = {
    .name = "snd_hda_intel", .id_table = hda_ids, .probe = hda_probe, .remove = hda_remove, .shutdown = hda_shutdown,
};

static int hda_init(void) {
    return pci_register_driver(&hda_driver);
}

device_initcall(hda_init);
