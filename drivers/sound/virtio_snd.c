#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/virtio.h>
#include <nucleus/mem/dma.h>
#include <nucleus/mem/slab.h>
#include <nucleus/sound/pcm.h>
#include <nucleus/time/timer.h>

// The sound card of virtual machines [5.14]. A queue for commands sets up the streams, and
// their data goes through one queue for each direction. A message has one period of the
// buffer, and comes back when it was played or filled.

#define VIRTIO_SND_R_PCM_INFO       0x0100
#define VIRTIO_SND_R_PCM_SET_PARAMS 0x0101
#define VIRTIO_SND_R_PCM_PREPARE    0x0102
#define VIRTIO_SND_R_PCM_RELEASE    0x0103
#define VIRTIO_SND_R_PCM_START      0x0104
#define VIRTIO_SND_R_PCM_STOP       0x0105
#define VIRTIO_SND_S_OK             0x8000
#define VIRTIO_SND_S_NOT_SUPP       0x8002

#define VIRTIO_SND_D_INPUT 1

struct virtio_snd_config {
    u32 jacks, streams, chmaps;
};

struct virtio_snd_query_info {
    u32 code, start_id, count, size;
};

struct virtio_snd_pcm_info {
    u32 hda_fn_nid, features;
    u64 formats, rates;             // sets of the numbers in the tables below
    u8 direction, channels_min, channels_max, padding[5];
};

struct virtio_snd_pcm_set_params {
    u32 code, stream_id;            // the other commands have only these
    u32 buffer_bytes, period_bytes, features;
    u8 channels, format, rate, padding;
};

struct virtio_snd_pcm_status {
    u32 status, latency_bytes;
};

static const u8 format_table[] = {
    SNDRV_PCM_FORMAT_IMA_ADPCM, SNDRV_PCM_FORMAT_MU_LAW, SNDRV_PCM_FORMAT_A_LAW, SNDRV_PCM_FORMAT_S8,
    SNDRV_PCM_FORMAT_U8, SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_U16_LE, SNDRV_PCM_FORMAT_S18_3LE,
    SNDRV_PCM_FORMAT_U18_3LE, SNDRV_PCM_FORMAT_S20_3LE, SNDRV_PCM_FORMAT_U20_3LE, SNDRV_PCM_FORMAT_S24_3LE,
    SNDRV_PCM_FORMAT_U24_3LE, SNDRV_PCM_FORMAT_S20_LE, SNDRV_PCM_FORMAT_U20_LE, SNDRV_PCM_FORMAT_S24_LE,
    SNDRV_PCM_FORMAT_U24_LE, SNDRV_PCM_FORMAT_S32_LE, SNDRV_PCM_FORMAT_U32_LE, SNDRV_PCM_FORMAT_FLOAT_LE,
    SNDRV_PCM_FORMAT_FLOAT64_LE, SNDRV_PCM_FORMAT_DSD_U8, SNDRV_PCM_FORMAT_DSD_U16_LE, SNDRV_PCM_FORMAT_DSD_U32_LE,
    SNDRV_PCM_FORMAT_IEC958_SUBFRAME_LE,
};

static const u32 rate_table[] = {
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000, 384000,
};

#define FORMATS (sizeof(format_table) / sizeof(format_table[0]))
#define RATES   (sizeof(rate_table) / sizeof(rate_table[0]))

#define MAX_STREAMS     64
#define COMMAND_TIMEOUT 2000        // ms
#define RELEASE_TRIES   6
#define BUFFER_BYTES    (256U << 10)
#define PERIOD_MIN      128
#define PIECES          3           // of a message in a queue

enum { VQ_CONTROL, VQ_EVENT, VQ_TX, VQ_RX, VQ_COUNT };

struct vsnd;

// A command. The device may answer after nobody waits any more, so both sides own it.
struct command {
    u32 owners;
    u32 code, stream;
    struct completion done;
    struct virtio_snd_pcm_set_params request;
    u32 result;
    u8 answer[];                    // behind the result
};

struct message {
    struct message* next;           // in the list of free ones
    struct vstream* stream;
    snd_pcm_uframes_t frames;
    u32 stream_id;                  // what the device sees
    struct virtio_snd_pcm_status status;
};

// The lock of the substream protects what changes while it plays
struct vstream {
    struct vsnd* snd;
    struct virtio_snd_pcm_info info;
    u32 id;
    struct snd_pcm_substream* substream;
    struct snd_pcm_hardware hw;
    struct message* messages;
    struct message* free;
    u32 in_flight;
    wait_queue_head_t idle;         // nothing is in flight
    snd_pcm_uframes_t queued_ptr;   // up to here, the device has the data
    snd_pcm_uframes_t done;         // position in the buffer
    bool prepared, running, drain;
};

struct vqueue {
    spinlock_t lock;
    struct virtqueue* vq;
};

struct vsnd {
    struct virtio_device* vdev;
    struct snd_card* card;
    struct vqueue queues[VQ_COUNT];
    u32 count;
    struct vstream* streams;
};

// Commands ---------------------------------------------------------------------------------

static void put_command(struct command* command) {
    if (!__atomic_sub_fetch(&command->owners, 1, __ATOMIC_ACQ_REL))
        kfree(command);
}

static struct command* new_command(u32 code, u32 stream, usize answer) {
    struct command* command = kzalloc(sizeof(*command) + answer);

    if (!command) return NULL;

    command->owners = 1;
    command->code = command->request.code = code;
    command->stream = command->request.stream_id = stream;
    init_completion(&command->done);

    return command;
}

// In any context
static int send_command(struct vsnd* snd, struct command* command, u32 size, u32 answer) {
    struct vqueue* queue = &snd->queues[VQ_CONTROL];
    struct virtio_buf bufs[] = { { &command->request, size }, { &command->result, sizeof(command->result) + answer } };

    __atomic_add_fetch(&command->owners, 1, __ATOMIC_RELAXED);

    u64 flags = lock_acquire_irqsave(&queue->lock);
    int error = virtqueue_add(queue->vq, bufs, 1, 1, command);

    if (!error)
        virtqueue_kick(queue->vq);

    lock_release_irqrestore(&queue->lock, flags);

    if (error)
        put_command(command);

    return error;
}

// Sends it and waits for the result. The caller still owns the command.
static int do_command(struct vsnd* snd, struct command* command, u32 size, u32 answer) {
    int error = send_command(snd, command, size, answer);

    if (error) return error;

    if (!wait_for_completion_timeout(&command->done, COMMAND_TIMEOUT)) {
        pr_err("virtio_snd: no answer to command %x of stream %u\n", command->code, command->stream);
        return -EIO;
    }

    return command->result == VIRTIO_SND_S_OK ? 0 : command->result == VIRTIO_SND_S_NOT_SUPP ? -EOPNOTSUPP : -EIO;
}

static int simple_command(struct vstream* stream, u32 code) {
    struct command* command = new_command(code, stream->id, 0);

    if (!command) return -ENOMEM;

    int error = do_command(stream->snd, command, 2 * sizeof(u32), 0);

    put_command(command);

    return error;
}

// The same without waiting
static int post_command(struct vstream* stream, u32 code) {
    struct command* command = new_command(code, stream->id, 0);

    if (!command) return -ENOMEM;

    int error = send_command(stream->snd, command, 2 * sizeof(u32), 0);

    put_command(command);

    return error;
}

static void control_done(struct virtqueue* vq) {
    struct vsnd* snd = vq->vdev->priv;
    struct vqueue* queue = &snd->queues[VQ_CONTROL];
    struct command* command;
    u32 length;

    do {
        u64 flags = lock_acquire_irqsave(&queue->lock);
        command = virtqueue_get_buf(vq, &length);
        lock_release_irqrestore(&queue->lock, flags);

        if (command) {
            if (command->result != VIRTIO_SND_S_OK && command->code != VIRTIO_SND_R_PCM_INFO)
                pr_warn("virtio_snd: command %x of stream %u failed: %x\n", command->code, command->stream,
                        command->result);

            complete(&command->done);
            put_command(command);
        }
    } while (command);
}

// Data -------------------------------------------------------------------------------------

static struct vqueue* queue_of(struct vstream* stream) {
    return &stream->snd->queues[stream->substream->stream == SNDRV_PCM_STREAM_PLAYBACK ? VQ_TX : VQ_RX];
}

static bool queue_message(struct vstream* stream, snd_pcm_uframes_t offset, snd_pcm_uframes_t frames) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;
    struct vqueue* queue = queue_of(stream);
    struct message* message = stream->free;

    if (!message) return false;

    struct virtio_buf data = { runtime->dma_area + frames_to_bytes(runtime, offset), frames_to_bytes(runtime, frames) };
    struct virtio_buf bufs[PIECES] = { { &message->stream_id, sizeof(message->stream_id) }, data,
                                       { &message->status, sizeof(message->status) } };
    u32 out = queue == &stream->snd->queues[VQ_TX] ? 2 : 1;

    message->frames = frames;
    message->status = (struct virtio_snd_pcm_status) { 0 };

    lock_acquire(&queue->lock);

    bool added = !virtqueue_add(queue->vq, bufs, out, PIECES - out, message);

    lock_release(&queue->lock);

    if (added) {
        stream->free = message->next;
        stream->in_flight++;
    }

    return added;
}

// Gives the device all periods that are ready. The part of one is only queued if there is
// nothing else to play, or nothing more will come.
static void queue_periods(struct vstream* stream) {
    struct snd_pcm_runtime* runtime = stream->substream->runtime;
    bool playback = stream->substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
    snd_pcm_uframes_t boundary = runtime->boundary;
    snd_pcm_uframes_t end = runtime->control->appl_ptr;
    bool added = false;

    // Recording can use everything that the program has read
    if (!playback)
        end = (end + runtime->buffer_size) % boundary;

    for (;;) {
        snd_pcm_uframes_t left = (end + boundary - stream->queued_ptr) % boundary;
        snd_pcm_uframes_t offset = stream->queued_ptr % runtime->buffer_size;
        snd_pcm_uframes_t frames = runtime->period_size - offset % runtime->period_size;

        if (!left || left > runtime->buffer_size) break;

        if (left < frames) {
            if (!playback || (stream->in_flight && !stream->drain)) break;

            frames = left;
        }

        if (!queue_message(stream, offset, frames)) break;

        stream->queued_ptr = (stream->queued_ptr + frames) % boundary;
        added = true;
    }

    if (added) {
        struct vqueue* queue = queue_of(stream);

        lock_acquire(&queue->lock);
        virtqueue_kick(queue->vq);
        lock_release(&queue->lock);
    }
}

static void finish_message(struct message* message) {
    struct vstream* stream = message->stream;
    struct snd_pcm_substream* substream = stream->substream;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    struct snd_pcm_runtime* runtime = substream->runtime;
    u32 latency = message->status.latency_bytes;

    message->next = stream->free;
    stream->free = message;
    stream->in_flight--;

    if (stream->running) {
        stream->done = (stream->done + message->frames) % runtime->buffer_size;
        runtime->delay = latency < runtime->dma_bytes ? bytes_to_frames(runtime, latency) : 0;
        queue_periods(stream);
    }

    bool running = stream->running;

    if (!stream->in_flight)
        wake_up_all(&stream->idle);

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    if (running)
        snd_pcm_period_elapsed(substream);
}

static void data_done(struct virtqueue* vq) {
    struct vsnd* snd = vq->vdev->priv;
    struct vqueue* queue = &snd->queues[vq->index];
    struct message* message;
    u32 length;

    do {
        u64 flags = lock_acquire_irqsave(&queue->lock);
        message = virtqueue_get_buf(vq, &length);
        lock_release_irqrestore(&queue->lock, flags);

        if (message)
            finish_message(message);
    } while (message);
}

// Streams ----------------------------------------------------------------------------------

static int vsnd_open(struct snd_pcm_substream* substream) {
    struct vstream* stream = substream->private_data;

    substream->runtime->hw = stream->hw;

    return snd_pcm_hw_constraint_integer(substream->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
}

static bool wait_until_idle(struct vstream* stream, u32 ms) {
    wait_entry_t entry;

    init_wait_entry(&entry);
    add_wait_queue(&stream->idle, &entry);

    if (__atomic_load_n(&stream->in_flight, __ATOMIC_ACQUIRE))
        wait_sleep(&entry.woken, timer_ticks() + ms * TIMER_HZ / 1000);

    remove_wait_queue(&stream->idle, &entry);

    return !__atomic_load_n(&stream->in_flight, __ATOMIC_ACQUIRE);
}

// Makes the device return all messages
static int vsnd_sync_stop(struct snd_pcm_substream* substream) {
    struct vstream* stream = substream->private_data;

    if (!stream->prepared) return 0;

    stream->prepared = false;

    int error = simple_command(stream, VIRTIO_SND_R_PCM_RELEASE);

    // The queues are independent: QEMU can look at a message only after the command, and
    // then keeps it until the next one
    for (int i = 0; !wait_until_idle(stream, 10 << i) && i < RELEASE_TRIES; i++) {
        simple_command(stream, VIRTIO_SND_R_PCM_PREPARE);
        error = simple_command(stream, VIRTIO_SND_R_PCM_RELEASE);
    }

    if (stream->in_flight) {
        pr_err("virtio_snd: stream %u did not return %u messages\n", stream->id, stream->in_flight);
        error = -EIO;
    }

    return error;
}

static int vsnd_hw_params(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params) {
    struct vstream* stream = substream->private_data;
    struct command* command = new_command(VIRTIO_SND_R_PCM_SET_PARAMS, stream->id, 0);

    if (!command) return -ENOMEM;

    command->request.buffer_bytes = params_buffer_bytes(params);
    command->request.period_bytes = params_period_bytes(params);
    command->request.channels = params_channels(params);

    for (u32 i = 0; i < FORMATS; i++) {
        if (format_table[i] == params_format(params))
            command->request.format = i;
    }

    for (u32 i = 0; i < RATES; i++) {
        if (rate_table[i] == params_rate(params))
            command->request.rate = i;
    }

    int error = vsnd_sync_stop(substream);

    if (!error)
        error = do_command(stream->snd, command, sizeof(command->request), 0);

    put_command(command);

    return error;
}

static int vsnd_hw_free(struct snd_pcm_substream* substream) {
    return vsnd_sync_stop(substream);
}

static int vsnd_prepare(struct snd_pcm_substream* substream) {
    struct vstream* stream = substream->private_data;

    // The old messages would mix up the new ones
    if (stream->in_flight) return -EIO;

    stream->queued_ptr = stream->done = 0;
    stream->drain = false;

    int error = simple_command(stream, VIRTIO_SND_R_PCM_PREPARE);

    if (!error)
        stream->prepared = true;

    return error;
}

static int vsnd_trigger(struct snd_pcm_substream* substream, int command) {
    struct vstream* stream = substream->private_data;

    switch (command) {
    case SNDRV_PCM_TRIGGER_START:
    case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
        stream->running = true;
        queue_periods(stream);

        int error = post_command(stream, VIRTIO_SND_R_PCM_START);

        stream->running = !error;
        return error;
    case SNDRV_PCM_TRIGGER_STOP:
    case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
        if (!stream->running) return 0;

        stream->running = false;
        return post_command(stream, VIRTIO_SND_R_PCM_STOP);
    case SNDRV_PCM_TRIGGER_DRAIN:
        stream->drain = true;
        queue_periods(stream);
        return 0;
    default:
        return -EINVAL;
    }
}

static snd_pcm_uframes_t vsnd_pointer(struct snd_pcm_substream* substream) {
    return ((struct vstream*)substream->private_data)->done;
}

static int vsnd_ack(struct snd_pcm_substream* substream) {
    struct vstream* stream = substream->private_data;

    if (stream->running)
        queue_periods(stream);

    return 0;
}

static const struct snd_pcm_ops vsnd_ops = {
    .open = vsnd_open, .hw_params = vsnd_hw_params, .hw_free = vsnd_hw_free, .prepare = vsnd_prepare,
    .trigger = vsnd_trigger, .sync_stop = vsnd_sync_stop, .pointer = vsnd_pointer, .ack = vsnd_ack,
};

// The card ---------------------------------------------------------------------------------

static int read_streams(struct vsnd* snd) {
    usize size = snd->count * sizeof(struct virtio_snd_pcm_info);
    struct command* command = new_command(VIRTIO_SND_R_PCM_INFO, 0, size);

    if (!command) return -ENOMEM;

    struct virtio_snd_query_info* query = (struct virtio_snd_query_info*)&command->request;

    *query = (struct virtio_snd_query_info) { VIRTIO_SND_R_PCM_INFO, 0, snd->count, sizeof(struct virtio_snd_pcm_info) };

    int error = do_command(snd, command, sizeof(*query), size);

    for (u32 i = 0; !error && i < snd->count; i++)
        memcpy(&snd->streams[i].info, command->answer + i * sizeof(struct virtio_snd_pcm_info),
               sizeof(struct virtio_snd_pcm_info));

    put_command(command);

    return error;
}

static int describe_stream(struct vstream* stream, u32 periods_max) {
    const struct virtio_snd_pcm_info* info = &stream->info;
    struct snd_pcm_hardware* hw = &stream->hw;

    *hw = (struct snd_pcm_hardware) {
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_BATCH | SNDRV_PCM_INFO_PAUSE |
                SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_SYNC_APPLPTR |
                SNDRV_PCM_INFO_NO_REWINDS | SNDRV_PCM_INFO_DRAIN_TRIGGER,
        .rate_min = UINT32_MAX, .channels_min = info->channels_min, .channels_max = info->channels_max,
        .buffer_bytes_max = BUFFER_BYTES, .period_bytes_min = PERIOD_MIN, .period_bytes_max = BUFFER_BYTES / 2,
        .periods_min = 2, .periods_max = periods_max,
    };

    for (u32 i = 0; i < FORMATS; i++) {
        if (info->formats >> i & 1)
            hw->formats |= SNDRV_PCM_FMTBIT(format_table[i]);
    }

    for (u32 i = 0; i < RATES; i++) {
        if (!(info->rates >> i & 1)) continue;

        hw->rates |= snd_pcm_rate_to_rate_bit(rate_table[i]);

        if (rate_table[i] < hw->rate_min)
            hw->rate_min = rate_table[i];
        if (rate_table[i] > hw->rate_max)
            hw->rate_max = rate_table[i];
    }

    if (!hw->formats || !hw->rates || !hw->channels_min || hw->channels_min > hw->channels_max) return -EINVAL;

    // One more than periods, for a part of one
    u32 count = periods_max + 1;

    stream->messages = kcalloc(count, sizeof(*stream->messages));

    if (!stream->messages) return -ENOMEM;

    for (u32 i = 0; i < count; i++) {
        stream->messages[i].stream = stream;
        stream->messages[i].stream_id = stream->id;
        stream->messages[i].next = stream->free;
        stream->free = &stream->messages[i];
    }

    return 0;
}

static bool is_input(const struct vstream* stream) {
    return stream->info.direction == VIRTIO_SND_D_INPUT;
}

// Those that belong together are a PCM device
static int make_pcm(struct vsnd* snd, u32 nid, int device) {
    struct snd_pcm* pcm;
    u32 counts[SNDRV_PCM_STREAM_COUNT] = { 0 };

    for (u32 i = 0; i < snd->count; i++) {
        if (snd->streams[i].info.hda_fn_nid == nid)
            counts[is_input(&snd->streams[i])]++;
    }

    char name[24];

    snprintf(name, sizeof(name), "VirtIO PCM %d", device);

    int error = snd_pcm_new(snd->card, name, device, counts[0], counts[1], &pcm);

    if (error) return error;

    strcpy(pcm->name, name);

    for (int direction = 0; direction < SNDRV_PCM_STREAM_COUNT; direction++) {
        struct snd_pcm_substream* substream = pcm->streams[direction].substream;

        snd_pcm_set_ops(pcm, direction, &vsnd_ops);

        for (u32 i = 0; i < snd->count; i++) {
            struct vstream* stream = &snd->streams[i];

            if (stream->info.hda_fn_nid != nid || is_input(stream) != direction) continue;

            stream->substream = substream;
            substream->private_data = stream;
            substream = substream->next;
        }
    }

    return snd_pcm_set_managed_buffer_all(pcm, DMA_BIT_MASK(64), BUFFER_BYTES);
}

static int make_pcms(struct vsnd* snd) {
    u32 directions[SNDRV_PCM_STREAM_COUNT] = { 0 };
    int device = 0;

    for (u32 i = 0; i < snd->count; i++)
        directions[is_input(&snd->streams[i])]++;

    for (u32 i = 0; i < snd->count; i++) {
        struct vstream* stream = &snd->streams[i];
        bool input = is_input(stream);

        // All streams share the queue, and each has to find room for its messages
        u32 room = virtqueue_get_vring_size(snd->queues[input ? VQ_RX : VQ_TX].vq) / PIECES / directions[input];

        if (room < 3) return -ENOSPC;

        int error = describe_stream(stream, room - 1);

        if (error) return error;
    }

    for (u32 i = 0; i < snd->count; i++) {
        if (snd->streams[i].substream) continue;

        int error = make_pcm(snd, snd->streams[i].info.hda_fn_nid, device++);

        if (error) return error;
    }

    return 0;
}

static void vsnd_card_free(struct snd_card* card) {
    struct vsnd* snd = card->private_data;

    for (u32 i = 0; snd->streams && i < snd->count; i++)
        kfree(snd->streams[i].messages);

    kfree(snd->streams);
}

static void stop_device(struct vsnd* snd) {
    struct virtio_device* vdev = snd->vdev;
    struct command* command;

    vdev->config->reset(vdev);

    // What it had belongs to us again
    while (snd->queues[VQ_CONTROL].vq && (command = virtqueue_detach_unused_buf(snd->queues[VQ_CONTROL].vq)))
        put_command(command);

    vdev->config->del_vqs(vdev);
}

static int vsnd_probe(struct virtio_device* vdev) {
    static const struct virtqueue_info queues[VQ_COUNT] = {
        { "control", control_done }, { "event", NULL }, { "tx", data_done }, { "rx", data_done },
    };
    struct virtqueue* vqs[VQ_COUNT];
    struct snd_card* card;
    u32 count;

    virtio_cread(vdev, struct virtio_snd_config, streams, &count);

    if (!count || count > MAX_STREAMS) {
        pr_err("virtio_snd: %u streams, which does not work\n", count);
        return -EINVAL;
    }

    int error = snd_card_new(&vdev->dev, -1, NULL, sizeof(struct vsnd), &card);

    if (error) return error;

    struct vsnd* snd = card->private_data;

    snd->vdev = vdev;
    snd->card = card;
    snd->count = count;
    snd->streams = kcalloc(count, sizeof(*snd->streams));
    card->private_free = vsnd_card_free;
    vdev->priv = snd;
    strcpy(card->driver, "virtio-snd");
    strcpy(card->shortname, "VirtIO SoundCard");
    snprintf(card->longname, sizeof(card->longname), "VirtIO SoundCard at %s", vdev->dev.name);

    error = snd->streams ? vdev->config->find_vqs(vdev, VQ_COUNT, vqs, queues) : -ENOMEM;

    if (error) {
        snd_card_free(card);
        return error;
    }

    for (u32 i = 0; i < VQ_COUNT; i++)
        snd->queues[i].vq = vqs[i];

    for (u32 i = 0; i < count; i++) {
        snd->streams[i].snd = snd;
        snd->streams[i].id = i;
        init_waitqueue_head(&snd->streams[i].idle);
    }

    virtio_device_ready(vdev);
    error = read_streams(snd);

    if (!error)
        error = make_pcms(snd);
    if (!error)
        error = snd_card_register(card);

    if (error) {
        snd_card_disconnect(card);
        stop_device(snd);
        snd_card_free(card);
        return error;
    }

    return 0;
}

static void vsnd_remove(struct virtio_device* vdev) {
    struct vsnd* snd = vdev->priv;
    struct snd_card* card = snd->card;

    // Programs can keep their files, but these do not lead here any more
    snd_card_disconnect(card);
    stop_device(snd);
    snd_card_free_when_closed(card);
}

static const struct virtio_device_id vsnd_ids[] = { { VIRTIO_ID_SOUND, VIRTIO_ID_ANY }, { 0, 0 } };

static struct virtio_driver vsnd_driver = {
    .driver = { .name = "virtio_snd" },
    .id_table = vsnd_ids,
    .probe = vsnd_probe,
    .remove = vsnd_remove,
};

static int vsnd_init(void) {
    return register_virtio_driver(&vsnd_driver);
}

device_initcall(vsnd_init);
