#include <nucleus/mem/dma.h>
#include <nucleus/mem/pmm.h>
#include "internal.h"

// PCM devices, their substreams, and what /proc/asound says about them

static mutex_t pcms_lock = MUTEX_INIT;
static LIST_HEAD(pcms);                 // registered ones, sorted by card and device

// For programs ------------------------------------------------------------------------------

static void fill_info(struct snd_pcm_substream* substream, struct snd_pcm_info* info) {
    struct snd_pcm* pcm = substream->pcm;

    *info = (struct snd_pcm_info) {
        .card = pcm->card->number, .device = pcm->device, .stream = substream->stream,
        .subdevice = substream->number, .dev_class = pcm->dev_class, .dev_subclass = pcm->dev_subclass,
        .subdevices_count = substream->pstr->substream_count,
        .subdevices_avail = substream->pstr->substream_count - substream->pstr->substream_opened,
    };
    strncpy(info->id, pcm->id, sizeof(info->id) - 1);
    strncpy(info->name, pcm->name, sizeof(info->name) - 1);
    strncpy(info->subname, substream->name, sizeof(info->subname) - 1);
}

int snd_pcm_info_user(struct snd_pcm_substream* substream, struct snd_pcm_info* arg) {
    struct snd_pcm_info info;

    fill_info(substream, &info);

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static struct snd_pcm* find_pcm(struct snd_card* card, int device) {
    struct snd_pcm* pcm;

    list_for_each_entry(pcm, &pcms, list) {
        if (pcm->card == card && pcm->device == device) return pcm;
    }

    return NULL;
}

static struct snd_pcm_substream* find_substream(struct snd_pcm_str* str, u32 number) {
    struct snd_pcm_substream* substream = str->substream;

    while (substream && (u32)substream->number != number)
        substream = substream->next;

    return substream;
}

static int next_device(struct snd_card* card, int* arg) {
    struct snd_pcm* pcm;
    int device, found = -1;

    if (get_user(device, arg)) return -EFAULT;

    mutex_lock(&pcms_lock);

    list_for_each_entry(pcm, &pcms, list) {
        if (pcm->card == card && pcm->device > device && found < 0)
            found = pcm->device;
    }

    mutex_unlock(&pcms_lock);

    return put_user(found, arg);
}

static int control_info(struct snd_card* card, struct snd_pcm_info* arg) {
    struct snd_pcm_info info;
    int result = -ENXIO;

    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;
    if (info.stream != SNDRV_PCM_STREAM_PLAYBACK && info.stream != SNDRV_PCM_STREAM_CAPTURE) return -EINVAL;

    mutex_lock(&pcms_lock);

    struct snd_pcm* pcm = find_pcm(card, info.device);

    if (pcm && pcm->streams[info.stream].substream_count) {
        struct snd_pcm_substream* substream = find_substream(&pcm->streams[info.stream], info.subdevice);

        result = -ENXIO;

        if (substream) {
            fill_info(substream, &info);
            result = 0;
        }
    } else if (pcm) {
        result = -ENOENT;
    }

    mutex_unlock(&pcms_lock);

    if (result) return result;

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

// Those of the control device that are about PCM devices
int snd_pcm_control_ioctl(struct snd_card* card, int* prefer_subdevice, u64 cmd, void* arg) {
    switch (cmd) {
    case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE:      return next_device(card, arg);
    case SNDRV_CTL_IOCTL_PCM_INFO:             return control_info(card, arg);
    case SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE: return get_user(*prefer_subdevice, (int*)arg);
    default:                                   return -ENOTTY;
    }
}

// Timers: the periods of a stream ----------------------------------------------------------

static void add_timer(struct snd_pcm_substream* substream) {
    struct snd_pcm* pcm = substream->pcm;
    struct snd_timer* timer = kzalloc(sizeof(*timer));

    if (!timer) return;

    timer->tmr_class = SNDRV_TIMER_CLASS_PCM;
    timer->card = pcm->card;
    timer->tmr_device = pcm->device;
    timer->tmr_subdevice = substream->number << 1 | substream->stream;
    timer->private_data = substream;
    snprintf(timer->id, sizeof(timer->id), "PCM %s %d-%d-%d", substream->stream ? "capture" : "playback",
             pcm->card->number, pcm->device, substream->number);
    strcpy(timer->name, timer->id);

    if (snd_timer_register(timer) < 0) {
        kfree(timer);
        return;
    }

    substream->timer = timer;
}

static void remove_timer(struct snd_pcm_substream* substream) {
    struct snd_timer* timer = substream->timer;

    if (!timer) return;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    substream->timer = NULL;
    snd_pcm_stream_unlock_irqrestore(substream, flags);
    snd_timer_unregister(timer);
    kfree(timer);
}

// /proc/asound -----------------------------------------------------------------------------

static cstr const state_names[] = {
    "OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED", "SUSPENDED", "DISCONNECTED",
};

static void show_info(struct seq_file* m, void* data) {
    struct snd_pcm_substream* substream = data;
    struct snd_pcm_info info;

    fill_info(substream, &info);
    seq_printf(m, "card: %d\ndevice: %u\nsubdevice: %u\nstream: %s\nid: %s\nname: %s\nsubname: %s\n", info.card,
               info.device, info.subdevice, info.stream ? "CAPTURE" : "PLAYBACK", info.id, info.name, info.subname);
    seq_printf(m, "class: %d\nsubclass: %d\nsubdevices_count: %u\nsubdevices_avail: %u\n", info.dev_class,
               info.dev_subclass, info.subdevices_count, info.subdevices_avail);
}

// Returns the runtime with open_mutex if the stream has parameters
static struct snd_pcm_runtime* lock_runtime(struct seq_file* m, struct snd_pcm_substream* substream) {
    mutex_lock(&substream->pcm->open_mutex);

    struct snd_pcm_runtime* runtime = substream->runtime;

    if (runtime) {
        mutex_lock(&runtime->buffer_mutex);

        if (runtime->state != SNDRV_PCM_STATE_OPEN) return runtime;

        mutex_unlock(&runtime->buffer_mutex);
    }

    seq_puts(m, runtime ? "no setup\n" : "closed\n");
    mutex_unlock(&substream->pcm->open_mutex);

    return NULL;
}

static void unlock_runtime(struct snd_pcm_substream* substream) {
    mutex_unlock(&substream->runtime->buffer_mutex);
    mutex_unlock(&substream->pcm->open_mutex);
}

static void show_hw_params(struct seq_file* m, void* data) {
    static cstr const names[] = { "MMAP_INTERLEAVED", "MMAP_NONINTERLEAVED", "MMAP_COMPLEX", "RW_INTERLEAVED",
                                  "RW_NONINTERLEAVED" };
    struct snd_pcm_runtime* runtime = lock_runtime(m, data);

    if (!runtime) return;

    seq_printf(m, "access: %s\nformat: %s\nsubformat: STD\nchannels: %u\nrate: %u (%u/%u)\n", names[runtime->access],
               snd_pcm_format_name(runtime->format), runtime->channels, runtime->rate, runtime->rate_num,
               runtime->rate_den);
    seq_printf(m, "period_size: %lu\nbuffer_size: %lu\n", runtime->period_size, runtime->buffer_size);
    unlock_runtime(data);
}

static void show_sw_params(struct seq_file* m, void* data) {
    struct snd_pcm_runtime* runtime = lock_runtime(m, data);

    if (!runtime) return;

    seq_printf(m, "tstamp_mode: %s\nperiod_step: %u\navail_min: %lu\n",
               runtime->tstamp_mode == SNDRV_PCM_TSTAMP_ENABLE ? "ENABLE" : "NONE", runtime->period_step,
               runtime->control->avail_min);
    seq_printf(m, "start_threshold: %lu\nstop_threshold: %lu\nsilence_threshold: %lu\nsilence_size: %lu\n",
               runtime->start_threshold, runtime->stop_threshold, runtime->silence_threshold, runtime->silence_size);
    seq_printf(m, "boundary: %lu\n", runtime->boundary);
    unlock_runtime(data);
}

static void show_status(struct seq_file* m, void* data) {
    struct snd_pcm_substream* substream = data;
    struct snd_pcm_runtime* runtime = lock_runtime(m, substream);

    if (!runtime) return;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    int state = runtime->state;
    struct snd_timespec trigger = snd_ns_to_timespec(runtime->trigger_time);
    struct snd_timespec now = snd_ns_to_timespec(runtime->tstamp);
    snd_pcm_uframes_t avail = snd_pcm_avail(substream), hw_ptr = runtime->hw_ptr;
    snd_pcm_uframes_t appl_ptr = runtime->control->appl_ptr;
    snd_pcm_sframes_t delay = runtime->delay + (substream->stream ? (snd_pcm_sframes_t)avail
                                                                  : snd_pcm_hw_avail(substream));

    snd_pcm_stream_unlock_irqrestore(substream, flags);

    seq_printf(m, "state: %s\nowner_pid   : %d\n", state_names[state], substream->owner);
    seq_printf(m, "trigger_time: %lld.%09lld\ntstamp      : %lld.%09lld\n", trigger.tv_sec, trigger.tv_nsec,
               now.tv_sec, now.tv_nsec);
    seq_printf(m, "delay       : %ld\navail       : %ld\navail_max   : %ld\n-----\nhw_ptr      : %ld\n", delay, avail,
               runtime->avail_max, hw_ptr);
    seq_printf(m, "appl_ptr    : %ld\n", appl_ptr);
    unlock_runtime(substream);
}

static void add_proc_files(struct snd_pcm_str* str) {
    struct proc_dir_entry* dir;
    struct snd_pcm_substream* substream;
    char name[16];

    snprintf(name, sizeof(name), "pcm%d%c", str->pcm->device, str->stream ? 'c' : 'p');
    dir = proc_mkdir(name, str->pcm->card->proc);

    // Without their directory, the files would end up in /proc
    if (!dir) return;

    proc_create_single_data("info", 0, dir, show_info, str->substream);

    for (substream = str->substream; substream; substream = substream->next) {
        snprintf(name, sizeof(name), "sub%d", substream->number);

        struct proc_dir_entry* sub = proc_mkdir(name, dir);

        if (!sub) return;

        proc_create_single_data("info", 0, sub, show_info, substream);
        proc_create_single_data("hw_params", 0, sub, show_hw_params, substream);
        proc_create_single_data("sw_params", 0, sub, show_sw_params, substream);
        proc_create_single_data("status", 0, sub, show_status, substream);
    }
}

static void show_pcms(struct seq_file* m, void* data) {
    (void)data;

    struct snd_pcm* pcm;

    mutex_lock(&pcms_lock);

    list_for_each_entry(pcm, &pcms, list) {
        seq_printf(m, "%02d-%02d: %s : %s", pcm->card->number, pcm->device, pcm->id, pcm->name);

        if (pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream_count)
            seq_printf(m, " : playback %u", pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream_count);
        if (pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream_count)
            seq_printf(m, " : capture %u", pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream_count);

        seq_putc(m, '\n');
    }

    mutex_unlock(&pcms_lock);
}

// Opening ----------------------------------------------------------------------------------

static void free_runtime(struct snd_pcm_runtime* runtime) {
    // Mappings can still have them
    if (runtime->status)
        pmm_free((void*)runtime->status_phys);
    if (runtime->control)
        pmm_free((void*)runtime->control_phys);

    kfree(runtime);
}

static struct snd_pcm_runtime* new_runtime(void) {
    struct snd_pcm_runtime* runtime = kzalloc(sizeof(*runtime));

    if (!runtime) return NULL;

    runtime->status = dma_alloc_coherent(PAGE_SIZE, DMA_BIT_MASK(64), &runtime->status_phys);
    runtime->control = dma_alloc_coherent(PAGE_SIZE, DMA_BIT_MASK(64), &runtime->control_phys);

    if (!runtime->status || !runtime->control) {
        free_runtime(runtime);
        return NULL;
    }

    init_waitqueue_head(&runtime->sleep);
    init_waitqueue_head(&runtime->tsleep);
    mutex_init(&runtime->buffer_mutex);

    return runtime;
}

// Finds a free one and gives it a runtime. The caller holds open_mutex.
int snd_pcm_attach_substream(struct snd_pcm* pcm, int stream, struct file* file, struct snd_pcm_substream** out) {
    struct snd_pcm_str* str = &pcm->streams[stream];
    int prefer = snd_ctl_get_preferred_subdevice(pcm->card);
    struct snd_pcm_substream* substream;

    if (!str->substream) return -ENODEV;

    if ((pcm->info_flags & SNDRV_PCM_INFO_HALF_DUPLEX) && pcm->streams[!stream].substream_opened) return -EAGAIN;

    // Joins somebody who has it open already
    if (file->flags & O_APPEND) {
        if (prefer < 0 && str->substream_count > 1) return -EINVAL;

        substream = prefer < 0 ? str->substream : find_substream(str, prefer);

        if (!substream) return -ENODEV;
        if (!substream->ref_count) return -EBADFD;

        substream->ref_count++;
        *out = substream;

        return 0;
    }

    for (substream = str->substream; substream; substream = substream->next) {
        if (!substream->ref_count && (prefer == -1 || substream->number == prefer)) break;
    }

    if (!substream) return -EAGAIN;

    struct snd_pcm_runtime* runtime = new_runtime();

    if (!runtime) return -ENOMEM;

    u64 flags = snd_pcm_stream_lock_irqsave(substream);
    substream->runtime = runtime;
    snd_pcm_stream_unlock_irqrestore(substream, flags);

    substream->ref_count = 1;
    substream->owner = current->tgid;
    str->substream_opened++;
    *out = substream;

    return 0;
}

void snd_pcm_detach_substream(struct snd_pcm_substream* substream) {
    struct snd_pcm_runtime* runtime = substream->runtime;
    u64 flags = snd_pcm_stream_lock_irqsave(substream);

    substream->runtime = NULL;
    snd_pcm_stream_unlock_irqrestore(substream, flags);
    substream->ref_count = 0;
    substream->pstr->substream_opened--;
    free_runtime(runtime);
}

// For drivers ------------------------------------------------------------------------------

static void free_buffer(struct snd_pcm_substream* substream) {
    // Page by page, because programs can still have some of them
    for (usize offset = 0; offset < substream->dma_buffer.bytes; offset += PAGE_SIZE)
        pmm_free((void*)(substream->dma_buffer.addr + offset));

    substream->dma_buffer.area = NULL;
    substream->dma_buffer.bytes = 0;
}

int snd_pcm_set_managed_buffer_all(struct snd_pcm* pcm, u64 mask, usize size) {
    size = (size + PAGE_SIZE - 1) & ~(usize)(PAGE_SIZE - 1);

    for (int stream = 0; stream < SNDRV_PCM_STREAM_COUNT; stream++) {
        struct snd_pcm_substream* substream = pcm->streams[stream].substream;

        for (; substream; substream = substream->next) {
            usize bytes = size;

            // A smaller one is better than none
            for (;;) {
                substream->dma_buffer.area = dma_alloc_coherent(bytes, mask, &substream->dma_buffer.addr);

                if (substream->dma_buffer.area || bytes <= PAGE_SIZE) break;

                bytes = (bytes / 2 + PAGE_SIZE - 1) & ~(usize)(PAGE_SIZE - 1);
            }

            if (!substream->dma_buffer.area) return -ENOMEM;

            substream->dma_buffer.bytes = bytes;
        }
    }

    return 0;
}

void snd_pcm_set_ops(struct snd_pcm* pcm, int stream, const struct snd_pcm_ops* ops) {
    struct snd_pcm_substream* substream = pcm->streams[stream].substream;

    for (; substream; substream = substream->next)
        substream->ops = ops;
}

static void pcm_free(struct snd_pcm* pcm) {
    if (pcm->private_free)
        pcm->private_free(pcm);

    for (int stream = 0; stream < SNDRV_PCM_STREAM_COUNT; stream++) {
        while (pcm->streams[stream].substream) {
            struct snd_pcm_substream* substream = pcm->streams[stream].substream;

            pcm->streams[stream].substream = substream->next;
            free_buffer(substream);
            kfree(substream);
        }
    }

    kfree(pcm);
}

static void pcm_dev_free(struct snd_device* device) {
    pcm_free(device->device_data);
}

static void add_to_list(struct snd_pcm* pcm) {
    struct snd_pcm* other;

    mutex_lock(&pcms_lock);

    struct list_head* before = &pcms;

    list_for_each_entry_reverse(other, &pcms, list) {
        if (other->card->number * SNDRV_PCM_DEVICES + other->device <
            pcm->card->number * SNDRV_PCM_DEVICES + pcm->device)
            break;

        before = &other->list;
    }

    list_add_tail(&pcm->list, before);
    mutex_unlock(&pcms_lock);
}

static int pcm_dev_register(struct snd_device* device) {
    struct snd_pcm* pcm = device->device_data;

    for (int stream = 0; stream < SNDRV_PCM_STREAM_COUNT; stream++) {
        struct snd_pcm_str* str = &pcm->streams[stream];
        struct snd_pcm_substream* substream;
        char name[24];

        if (!str->substream_count) continue;

        snprintf(name, sizeof(name), "pcmC%dD%d%c", pcm->card->number, pcm->device, stream ? 'c' : 'p');

        int error = snd_register_device(stream ? SNDRV_MINOR_PCM_CAPTURE : SNDRV_MINOR_PCM_PLAYBACK, pcm->card,
                                        pcm->device, &snd_pcm_fops[stream], pcm, name, &str->dev);

        if (error) {
            snd_unregister_device(pcm->streams[0].dev);
            pcm->streams[0].dev = NULL;
            return error;
        }

        for (substream = str->substream; substream; substream = substream->next)
            add_timer(substream);

        add_proc_files(str);
    }

    add_to_list(pcm);

    return 0;
}

static void pcm_dev_disconnect(struct snd_device* device) {
    struct snd_pcm* pcm = device->device_data;

    mutex_lock(&pcms_lock);
    list_del(&pcm->list);
    mutex_unlock(&pcms_lock);

    for (int stream = 0; stream < SNDRV_PCM_STREAM_COUNT; stream++) {
        struct snd_pcm_substream* substream = pcm->streams[stream].substream;

        snd_unregister_device(pcm->streams[stream].dev);
        pcm->streams[stream].dev = NULL;

        mutex_lock(&pcm->open_mutex);

        for (; substream; substream = substream->next)
            snd_pcm_disconnect_substream(substream);

        mutex_unlock(&pcm->open_mutex);

        for (substream = pcm->streams[stream].substream; substream; substream = substream->next)
            remove_timer(substream);
    }

    wake_up_all(&pcm->open_wait);
}

int snd_pcm_new(struct snd_card* card, cstr id, int device, u32 playback_count, u32 capture_count,
                struct snd_pcm** out) {
    static const struct snd_device_ops ops = { pcm_dev_free, pcm_dev_register, pcm_dev_disconnect };
    u32 counts[] = { playback_count, capture_count };

    if (device < 0 || device >= SNDRV_PCM_DEVICES) return -EINVAL;

    struct snd_pcm* pcm = kzalloc(sizeof(*pcm));

    if (!pcm) return -ENOMEM;

    pcm->card = card;
    pcm->device = device;
    strncpy(pcm->id, id, sizeof(pcm->id) - 1);
    mutex_init(&pcm->open_mutex);
    init_waitqueue_head(&pcm->open_wait);

    for (int stream = 0; stream < SNDRV_PCM_STREAM_COUNT; stream++) {
        struct snd_pcm_str* str = &pcm->streams[stream];
        struct snd_pcm_substream** next = &str->substream;

        str->stream = stream;
        str->pcm = pcm;

        for (u32 i = 0; i < counts[stream]; i++) {
            struct snd_pcm_substream* substream = kzalloc(sizeof(*substream));

            if (!substream) {
                pcm_free(pcm);
                return -ENOMEM;
            }

            substream->pcm = pcm;
            substream->pstr = str;
            substream->number = i;
            substream->stream = stream;
            snprintf(substream->name, sizeof(substream->name), "subdevice #%u", i);
            snd_pcm_group_init(&substream->self_group);
            substream->group = &substream->self_group;
            list_add_tail(&substream->link_list, &substream->self_group.substreams);
            substream->self_group.count = 1;
            str->substream_count++;
            *next = substream;
            next = &substream->next;
        }
    }

    int error = snd_device_new(card, SNDRV_DEV_PCM, pcm, &ops);

    if (error) {
        pcm_free(pcm);
        return error;
    }

    *out = pcm;

    return 0;
}

static int pcm_init(void) {
    proc_create_single_data("pcm", 0, snd_proc_root, show_pcms, NULL);

    return 0;
}

fs_initcall(pcm_init);
