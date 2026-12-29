#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/arch/io.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/sound/control.h>
#include <nucleus/sound/pcm.h>
#include <nucleus/time/timer.h>

// AC'97, the sound of boards from about 1998 to 2005 with chipsets by Intel, and by NVIDIA and
// AMD, which work the same way. VirtualBox has it, too.
//
// The controller reads a list of 32 pieces of memory, which goes round and round here. The
// codec behind it is always the same: a mixer with fixed registers.

// Registers of a stream, at 0x00 for recording and 0x10 for playing
#define REG_BDBAR 0x00
#define REG_CIV   0x04              // the piece it works on
#define REG_LVI   0x05              // stops after this one
#define REG_SR    0x06              // 16 bits
#define REG_PICB  0x08              // 16: samples that are left of the piece
#define REG_CR    0x0B
#define REG_CONTROL 0x2C
#define REG_STATUS  0x30
#define REG_CAS     0x34            // somebody uses the codec

#define SR_HALTED  0x01
#define SR_EVENTS  0x1C             // last piece, a piece is over, FIFO error
#define CR_RUN     0x01
#define CR_RESET   0x02
#define CR_IRQS    0x18             // of pieces and errors
#define CONTROL_COLD 0x02           // 0 resets the codec
#define CONTROL_WARM 0x04
#define CONTROL_OFF  0x08
#define STATUS_READY 0x100
#define STATUS_STREAMS 0x60         // recording, playing
#define STATUS_TIMEOUT 0x8000

// Registers of the codec
#define AC97_RESET       0x00
#define AC97_MASTER      0x02
#define AC97_HEADPHONE   0x04
#define AC97_MIC         0x0E
#define AC97_LINE        0x10
#define AC97_CD          0x12
#define AC97_AUX         0x16
#define AC97_PCM         0x18
#define AC97_REC_SELECT  0x1A
#define AC97_REC_GAIN    0x1C
#define AC97_POWER       0x26
#define AC97_EXTENDED_ID 0x28
#define AC97_EXTENDED    0x2A
#define AC97_DAC_RATE    0x2C
#define AC97_ADC_RATE    0x32
#define AC97_VENDOR1     0x7C
#define AC97_VENDOR2     0x7E
#define AC97_MUTE        0x8000
#define AC97_VRA         0x0001     // rates other than 48000
#define AC97_POWER_READY 0x000F

#define PIECES       32
#define PIECE_IRQ    0x80000000U
#define BUFFER_BYTES (128U << 10)
#define READY_MS     1000

enum { CAPTURE, PLAYBACK };

struct piece { u32 address, length; };

struct ac97_stream {
    struct snd_pcm_substream* substream;
    struct piece* list;
    u64 list_dma;
    u32 base;
    u32 period_bytes, periods;
};

struct ac97_volume {
    cstr name;
    u8 reg, max;                    // the registers count down from the loudest
    bool playback, mono;
};

struct ac97 {
    struct pci_dev* pdev;
    struct snd_card* card;
    volatile u8 *codec_mem, *bus_mem;       // or ports
    u16 codec_port, bus_port;
    mutex_t mutex;                          // the codec
    bool irq_registered, variable_rate;
    struct ac97_stream streams[2];
};

static const struct ac97_volume volumes[] = {
    { "Master", AC97_MASTER, 31, true, false }, { "Headphone", AC97_HEADPHONE, 31, true, false },
    { "PCM", AC97_PCM, 31, true, false }, { "Line", AC97_LINE, 31, true, false }, { "CD", AC97_CD, 31, true, false },
    { "Aux", AC97_AUX, 31, true, false }, { "Mic", AC97_MIC, 31, true, true },
    { "Capture", AC97_REC_GAIN, 15, false, false },
};

// Access ------------------------------------------------------------------------------------------

static u8 bus_read8(struct ac97* ac, u32 reg) { return ac->bus_mem ? ac->bus_mem[reg] : inb(ac->bus_port + reg); }

static u16 bus_read16(struct ac97* ac, u32 reg) {
    return ac->bus_mem ? *(volatile u16*)(ac->bus_mem + reg) : inw(ac->bus_port + reg);
}

static u32 bus_read32(struct ac97* ac, u32 reg) {
    return ac->bus_mem ? *(volatile u32*)(ac->bus_mem + reg) : inl(ac->bus_port + reg);
}

static void bus_write8(struct ac97* ac, u32 reg, u8 value) {
    if (ac->bus_mem)
        ac->bus_mem[reg] = value;
    else
        outb(ac->bus_port + reg, value);
}

static void bus_write16(struct ac97* ac, u32 reg, u16 value) {
    if (ac->bus_mem)
        *(volatile u16*)(ac->bus_mem + reg) = value;
    else
        outw(ac->bus_port + reg, value);
}

static void bus_write32(struct ac97* ac, u32 reg, u32 value) {
    if (ac->bus_mem)
        *(volatile u32*)(ac->bus_mem + reg) = value;
    else
        outl(ac->bus_port + reg, value);
}

// Reading this register takes the codec, and an access gives it back. It is only a hint, so it is
// no error if that takes too long.
static void wait_for_codec(struct ac97* ac) {
    for (int i = 0; i < 100 && bus_read8(ac, REG_CAS) & 1; i++)
        udelay(10);
}

static u16 codec_read(struct ac97* ac, u32 reg) {
    wait_for_codec(ac);

    u16 value = ac->codec_mem ? *(volatile u16*)(ac->codec_mem + reg) : inw(ac->codec_port + reg);
    u32 status = bus_read32(ac, REG_STATUS);

    if (!(status & STATUS_TIMEOUT)) return value;

    bus_write32(ac, REG_STATUS, (status & ~(STATUS_STREAMS | 0x03)) | STATUS_TIMEOUT);

    return 0xFFFF;
}

static void codec_write(struct ac97* ac, u32 reg, u16 value) {
    wait_for_codec(ac);

    if (ac->codec_mem)
        *(volatile u16*)(ac->codec_mem + reg) = value;
    else
        outw(ac->codec_port + reg, value);
}

// Streams -------------------------------------------------------------------------------------------

static struct ac97_stream* to_stream(struct snd_pcm_substream* substream) {
    return &((struct ac97*)substream->private_data)->streams[substream->stream == SNDRV_PCM_STREAM_PLAYBACK];
}

static int ac97_open(struct snd_pcm_substream* substream) {
    struct ac97* ac = substream->private_data;
    struct snd_pcm_runtime* runtime = substream->runtime;

    runtime->hw = (struct snd_pcm_hardware) {
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_PAUSE |
                SNDRV_PCM_INFO_BLOCK_TRANSFER,
        .formats = SNDRV_PCM_FMTBIT(SNDRV_PCM_FORMAT_S16_LE), .rates = SNDRV_PCM_RATE_48000,
        .rate_min = 48000, .rate_max = 48000, .channels_min = 2, .channels_max = 2,
        .buffer_bytes_max = BUFFER_BYTES, .period_bytes_min = 32, .period_bytes_max = BUFFER_BYTES / 2,
        .periods_min = 2, .periods_max = PIECES,
    };

    if (ac->variable_rate) {
        runtime->hw.rates = SNDRV_PCM_RATE_CONTINUOUS;
        runtime->hw.rate_min = 8000;
    }

    int error = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);

    // The list has 32 pieces, which has to be a whole number of rounds
    if (error >= 0)
        error = snd_pcm_hw_constraint_pow2(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
    if (error < 0) return error;

    to_stream(substream)->substream = substream;

    return 0;
}

static int ac97_close(struct snd_pcm_substream* substream) {
    __atomic_store_n(&to_stream(substream)->substream, NULL, __ATOMIC_RELEASE);

    return 0;
}

static int ac97_prepare(struct snd_pcm_substream* substream) {
    struct ac97* ac = substream->private_data;
    struct ac97_stream* stream = to_stream(substream);
    struct snd_pcm_runtime* runtime = substream->runtime;

    stream->period_bytes = frames_to_bytes(runtime, runtime->period_size);
    stream->periods = runtime->periods;
    bus_write8(ac, stream->base + REG_CR, 0);
    bus_write8(ac, stream->base + REG_CR, CR_RESET);

    for (int i = 0; i < 100 && bus_read8(ac, stream->base + REG_CR) & CR_RESET; i++)
        udelay(10);

    for (u32 i = 0; i < PIECES; i++) {
        stream->list[i].address = runtime->dma_addr + i % stream->periods * stream->period_bytes;
        stream->list[i].length = stream->period_bytes / 2 | (runtime->no_period_wakeup ? 0 : PIECE_IRQ);
    }

    bus_write32(ac, stream->base + REG_BDBAR, stream->list_dma);
    bus_write8(ac, stream->base + REG_LVI, PIECES - 1);

    if (!ac->variable_rate) return 0;

    u32 reg = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ? AC97_DAC_RATE : AC97_ADC_RATE;

    mutex_lock(&ac->mutex);
    codec_write(ac, reg, runtime->rate);

    u32 rate = codec_read(ac, reg);

    mutex_unlock(&ac->mutex);

    if (rate != runtime->rate)
        pr_warn("ac97: the codec takes %u Hz instead of %u\n", rate, runtime->rate);

    return 0;
}

static int ac97_trigger(struct snd_pcm_substream* substream, int command) {
    struct ac97* ac = substream->private_data;
    u32 reg = to_stream(substream)->base + REG_CR;

    switch (command) {
    case SNDRV_PCM_TRIGGER_START:
    case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
        bus_write8(ac, reg, CR_RUN | CR_IRQS);
        return 0;
    case SNDRV_PCM_TRIGGER_STOP:
    case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
        bus_write8(ac, reg, 0);
        return 0;
    default:
        return -EINVAL;
    }
}

static int ac97_sync_stop(struct snd_pcm_substream* substream) {
    struct ac97* ac = substream->private_data;

    for (int i = 0; i < 500 && !(bus_read16(ac, to_stream(substream)->base + REG_SR) & SR_HALTED); i++)
        udelay(10);

    return 0;
}

static snd_pcm_uframes_t ac97_pointer(struct snd_pcm_substream* substream) {
    struct ac97* ac = substream->private_data;
    struct ac97_stream* stream = to_stream(substream);
    u32 piece, left;

    // Both have to be from the same moment
    for (int i = 0; i < 10; i++) {
        piece = bus_read8(ac, stream->base + REG_CIV);
        left = bus_read16(ac, stream->base + REG_PICB) * 2;

        if (piece == bus_read8(ac, stream->base + REG_CIV)) break;
    }

    // It goes round forever: the end is always the piece before
    bus_write8(ac, stream->base + REG_LVI, (piece - 1) % PIECES);

    u32 at = piece % stream->periods * stream->period_bytes;

    if (left <= stream->period_bytes)
        at += stream->period_bytes - left;

    return bytes_to_frames(substream->runtime, at % (stream->period_bytes * stream->periods));
}

static void ac97_interrupt(interrupt_frame_t* frame, void* ctx) {
    struct ac97* ac = ctx;

    (void)frame;

    for (int i = 0; i < 2; i++) {
        struct ac97_stream* stream = &ac->streams[i];
        u16 status = bus_read16(ac, stream->base + REG_SR);

        if (status == 0xFFFF || !(status & SR_EVENTS)) continue;

        bus_write16(ac, stream->base + REG_SR, status & SR_EVENTS);

        struct snd_pcm_substream* substream = __atomic_load_n(&stream->substream, __ATOMIC_ACQUIRE);

        if (substream)
            snd_pcm_period_elapsed(substream);
    }
}

static const struct snd_pcm_ops ac97_ops = {
    .open = ac97_open, .close = ac97_close, .prepare = ac97_prepare, .trigger = ac97_trigger,
    .sync_stop = ac97_sync_stop, .pointer = ac97_pointer,
};

// Controls ---------------------------------------------------------------------------------------------

#define CONTROL_AC97(control)   ((struct ac97*)(control)->private_data)
#define CONTROL_VOLUME(control) (&volumes[(control)->private_value])

static int volume_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
    info->count = CONTROL_VOLUME(control)->mono ? 1 : 2;
    info->value.integer.max = CONTROL_VOLUME(control)->max;

    return 0;
}

static int volume_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    const struct ac97_volume* volume = CONTROL_VOLUME(control);
    struct ac97* ac = CONTROL_AC97(control);

    mutex_lock(&ac->mutex);

    u32 reg = codec_read(ac, volume->reg);

    mutex_unlock(&ac->mutex);

    // The volume for recording is the only one that counts up
    for (u32 i = 0; i < 2; i++) {
        u32 step = (volume->mono || i ? reg : reg >> 8) & volume->max;

        value->value.integer[i] = volume->playback ? volume->max - step : step;
    }

    return 0;
}

static int update(struct ac97* ac, u32 reg, u16 mask, u16 bits) {
    mutex_lock(&ac->mutex);

    u16 before = codec_read(ac, reg), after = (before & ~mask) | bits;

    if (before != after)
        codec_write(ac, reg, after);

    mutex_unlock(&ac->mutex);

    return before != after;
}

static int volume_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    const struct ac97_volume* volume = CONTROL_VOLUME(control);
    const long* wanted = value->value.integer;
    u32 steps[2] = { 0 };

    for (u32 i = 0; i < (volume->mono ? 1 : 2); i++) {
        if (wanted[i] < 0 || wanted[i] > volume->max) return -EINVAL;

        steps[i] = volume->playback ? volume->max - wanted[i] : wanted[i];
    }

    if (volume->mono) return update(CONTROL_AC97(control), volume->reg, volume->max, steps[0]);

    return update(CONTROL_AC97(control), volume->reg, volume->max << 8 | volume->max, steps[0] << 8 | steps[1]);
}

static int switch_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct ac97* ac = CONTROL_AC97(control);

    mutex_lock(&ac->mutex);
    value->value.integer[0] = !(codec_read(ac, CONTROL_VOLUME(control)->reg) & AC97_MUTE);
    mutex_unlock(&ac->mutex);

    return 0;
}

static int switch_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    return update(CONTROL_AC97(control), CONTROL_VOLUME(control)->reg, AC97_MUTE,
                  value->value.integer[0] ? 0 : AC97_MUTE);
}

static int source_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    static const cstr names[] = { "Mic", "CD", "Video", "Aux", "Line", "Mix", "Mix Mono", "Phone" };

    (void)control;

    return snd_ctl_enum_info(info, 1, 8, names);
}

static int source_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct ac97* ac = CONTROL_AC97(control);

    mutex_lock(&ac->mutex);
    value->value.enumerated[0] = codec_read(ac, AC97_REC_SELECT) & 7;
    mutex_unlock(&ac->mutex);

    return 0;
}

static int source_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    u32 source = value->value.enumerated[0];

    if (source > 7) return -EINVAL;

    return update(CONTROL_AC97(control), AC97_REC_SELECT, 0x0707, source << 8 | source);
}

static int add_control(struct ac97* ac, const struct snd_kcontrol_new* template) {
    struct snd_kcontrol* control = snd_ctl_new1(template, ac);

    return control ? snd_ctl_add(ac->card, control) : -ENOMEM;
}

static int add_controls(struct ac97* ac) {
    static const DECLARE_TLV_DB_SCALE(master_scale, -4650, 150, 0);
    static const DECLARE_TLV_DB_SCALE(input_scale, -3450, 150, 0);
    static const DECLARE_TLV_DB_SCALE(capture_scale, 0, 150, 0);
    char name[44];

    for (u32 i = 0; i < sizeof(volumes) / sizeof(volumes[0]); i++) {
        const struct ac97_volume* volume = &volumes[i];

        // What does not exist does not keep a value
        codec_write(ac, volume->reg, AC97_MUTE | 0x0505);

        u16 value = codec_read(ac, volume->reg);

        if (value != (AC97_MUTE | 0x0505) && value != (AC97_MUTE | 0x0005)) continue;

        // 0 dB. Inputs are only heard if somebody wants to.
        u16 initial = volume->reg == AC97_PCM ? 0x0808 : volume->reg == AC97_REC_GAIN ? 0 : volume->reg <= AC97_HEADPHONE ?
                      0x0909 : AC97_MUTE | (volume->mono ? 0x0008 : 0x0808);

        codec_write(ac, volume->reg, initial);
        snprintf(name, sizeof(name), "%s%s Volume", volume->name, volume->playback ? " Playback" : "");

        struct snd_kcontrol_new template = {
            .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = name, .private_value = i,
            .access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READ,
            .info = volume_info, .get = volume_get, .put = volume_put,
            .tlv.p = !volume->playback ? capture_scale : volume->reg <= AC97_HEADPHONE ? master_scale : input_scale,
        };
        int error = add_control(ac, &template);

        if (error) return error;

        snprintf(name, sizeof(name), "%s%s Switch", volume->name, volume->playback ? " Playback" : "");
        template.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        template.info = snd_ctl_boolean_mono_info;
        template.get = switch_get;
        template.put = switch_put;
        template.tlv.p = NULL;
        error = add_control(ac, &template);

        if (error) return error;
    }

    struct snd_kcontrol_new source = {
        .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Capture Source", .access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
        .info = source_info, .get = source_get, .put = source_put,
    };

    codec_write(ac, AC97_REC_SELECT, 0);

    return add_control(ac, &source);
}

// The card ------------------------------------------------------------------------------------------------

static bool wait_ready(struct ac97* ac) {
    for (u32 i = 0; i < READY_MS; i++) {
        if (bus_read32(ac, REG_STATUS) & STATUS_READY) return true;

        timer_sleep_ms(1);
    }

    return false;
}

static int start_codec(struct ac97* ac) {
    u32 control = bus_read32(ac, REG_CONTROL) & ~(CONTROL_OFF | CONTROL_WARM);

    // Out of the cold reset, or a warm one if it is not in there
    bus_write32(ac, REG_CONTROL, control | CONTROL_COLD | (control & CONTROL_COLD ? CONTROL_WARM : 0));

    if (!wait_ready(ac)) {
        bus_write32(ac, REG_CONTROL, control & ~CONTROL_COLD);
        timer_sleep_ms(1);
        bus_write32(ac, REG_CONTROL, control | CONTROL_COLD);

        if (!wait_ready(ac)) {
            pr_err("ac97 %s: there is no codec\n", ac->pdev->dev.name);
            return -ENODEV;
        }
    }

    codec_write(ac, AC97_RESET, 0);
    codec_write(ac, AC97_POWER, 0);

    for (u32 i = 0; i < READY_MS && (codec_read(ac, AC97_POWER) & AC97_POWER_READY) != AC97_POWER_READY; i++)
        timer_sleep_ms(1);

    if (codec_read(ac, AC97_EXTENDED_ID) & AC97_VRA) {
        codec_write(ac, AC97_EXTENDED, codec_read(ac, AC97_EXTENDED) | AC97_VRA);
        ac->variable_rate = codec_read(ac, AC97_EXTENDED) & AC97_VRA;
    }

    snprintf(ac->card->mixername, sizeof(ac->card->mixername), "AC97 codec %04x%04x", codec_read(ac, AC97_VENDOR1),
             codec_read(ac, AC97_VENDOR2));

    return 0;
}

static int map_registers(struct ac97* ac) {
    struct pci_area* areas = ac->pdev->areas;

    // Newer ones have both
    if (areas[2].flags & IORESOURCE_MEM && areas[3].flags & IORESOURCE_MEM && areas[2].start && areas[3].start) {
        ac->codec_mem = ioremap(areas[2].start, areas[2].end - areas[2].start + 1);
        ac->bus_mem = ioremap(areas[3].start, areas[3].end - areas[3].start + 1);

        return ac->codec_mem && ac->bus_mem ? 0 : -ENOMEM;
    }

    ac->codec_port = areas[0].start;
    ac->bus_port = areas[1].start;

    return areas[0].flags & IORESOURCE_IO && areas[1].flags & IORESOURCE_IO ? 0 : -ENODEV;
}

static void stop_hardware(struct ac97* ac) {
    for (int i = 0; i < 2; i++)
        bus_write8(ac, ac->streams[i].base + REG_CR, 0);

    pci_clear_master(ac->pdev);
}

static void release_hardware(struct ac97* ac) {
    if (ac->irq_registered) {
        stop_hardware(ac);
        irq_unregister(pci_irq_vector(ac->pdev, 0), ac97_interrupt, ac);
    }

    pci_free_irq_vectors(ac->pdev);

    for (int i = 0; i < 2; i++) {
        if (ac->streams[i].list)
            dma_free_coherent(ac->streams[i].list, PIECES * sizeof(struct piece));
    }

    if (ac->codec_mem)
        iounmap((void*)ac->codec_mem);
    if (ac->bus_mem)
        iounmap((void*)ac->bus_mem);
}

static int start(struct ac97* ac) {
    int error = map_registers(ac);

    if (error) return error;

    for (int i = 0; i < 2; i++) {
        ac->streams[i].base = i * 0x10;
        ac->streams[i].list = dma_alloc_coherent(PIECES * sizeof(struct piece), DMA_BIT_MASK(32),
                                                 &ac->streams[i].list_dma);

        if (!ac->streams[i].list) return -ENOMEM;
    }

    error = start_codec(ac);

    if (error) return error;

    if (pci_alloc_irq_vectors(ac->pdev, 1, 1, PCI_IRQ_ALL_TYPES) < 1 ||
        !irq_register(pci_irq_vector(ac->pdev, 0), ac97_interrupt, ac, "snd_intel8x0"))
        return -EIO;

    ac->irq_registered = true;

    return 0;
}

static int add_streams(struct ac97* ac) {
    struct snd_pcm* pcm;
    int error = snd_pcm_new(ac->card, "Intel ICH", 0, 1, 1, &pcm);

    if (error) return error;

    strcpy(pcm->name, "Intel ICH");

    for (int i = 0; i < SNDRV_PCM_STREAM_COUNT; i++) {
        pcm->streams[i].substream->private_data = ac;
        snd_pcm_set_ops(pcm, i, &ac97_ops);
    }

    return snd_pcm_set_managed_buffer_all(pcm, DMA_BIT_MASK(32), BUFFER_BYTES);
}

static int ac97_probe(struct pci_dev* pdev) {
    struct snd_card* card;
    int error = snd_card_new(&pdev->dev, -1, NULL, sizeof(struct ac97), &card);

    if (error) return error;

    struct ac97* ac = card->private_data;

    ac->pdev = pdev;
    ac->card = card;
    mutex_init(&ac->mutex);
    strcpy(card->driver, "ICH");
    strcpy(card->shortname, pdev->vendor == 0x8086 ? "Intel ICH" : pdev->vendor == 0x10DE ? "NVidia nForce" : "AMD AC97");
    pci_enable_device(pdev);
    pci_set_master(pdev);
    error = start(ac);

    if (!error)
        snprintf(card->longname, sizeof(card->longname), "%s with %s at irq %u", card->shortname, card->mixername,
                 pci_irq_vector(pdev, 0));
    if (!error)
        error = add_streams(ac);
    if (!error)
        error = add_controls(ac);
    if (!error)
        error = snd_card_register(card);

    if (error) {
        snd_card_disconnect(card);
        release_hardware(ac);
        snd_card_free(card);
        return error;
    }

    dev_set_drvdata(&pdev->dev, ac);

    return 0;
}

static void ac97_remove(struct pci_dev* pdev) {
    struct ac97* ac = dev_get_drvdata(&pdev->dev);
    struct snd_card* card = ac->card;

    snd_card_disconnect(card);
    release_hardware(ac);
    snd_card_free_when_closed(card);
}

static void ac97_shutdown(struct pci_dev* pdev) {
    struct ac97* ac = dev_get_drvdata(&pdev->dev);

    if (!ac) return;

    snd_card_disconnect(ac->card);
    stop_hardware(ac);
    pr_info("ac97 %s: shut down\n", pdev->dev.name);
}

static const struct pci_device_id ac97_ids[] = {
    { 0x8086, 0x2415, 0, 0 }, { 0x8086, 0x2425, 0, 0 }, { 0x8086, 0x2445, 0, 0 }, { 0x8086, 0x2485, 0, 0 },
    { 0x8086, 0x24C5, 0, 0 }, { 0x8086, 0x24D5, 0, 0 }, { 0x8086, 0x25A6, 0, 0 }, { 0x8086, 0x266E, 0, 0 },
    { 0x8086, 0x27DE, 0, 0 }, { 0x8086, 0x2698, 0, 0 }, { 0x8086, 0x7195, 0, 0 },
    { 0x10DE, 0x01B1, 0, 0 }, { 0x10DE, 0x006A, 0, 0 }, { 0x10DE, 0x0059, 0, 0 }, { 0x10DE, 0x008A, 0, 0 },
    { 0x10DE, 0x00DA, 0, 0 }, { 0x10DE, 0x00EA, 0, 0 }, { 0x10DE, 0x003A, 0, 0 }, { 0x10DE, 0x026B, 0, 0 },
    { 0x1022, 0x7445, 0, 0 }, { 0x1022, 0x746D, 0, 0 }, { 0, 0, 0, 0 },
};

static struct pci_driver ac97_driver = {
    .name = "snd_intel8x0", .id_table = ac97_ids, .probe = ac97_probe, .remove = ac97_remove, .shutdown = ac97_shutdown,
};

static int ac97_init(void) {
    return pci_register_driver(&ac97_driver);
}

device_initcall(ac97_init);
