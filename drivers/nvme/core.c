#include <nucleus/net/netlink.h>
#include "nvme.h"

// What the controller says about itself, and its namespaces. A namespace is what others
// call a disk, and most SSDs have just one.

#define MAX_NAMESPACES 1024         // to look at

#define LOG_CHANGES 0x04
#define EVENT_ERROR  0
#define EVENT_HEALTH 1
#define EVENT_NOTICE 2

static u16 at16(const u8* data, u32 offset) {
    return data[offset] | data[offset + 1] << 8;
}

static u32 at32(const u8* data, u32 offset) {
    return at16(data, offset) | (u32)at16(data, offset + 2) << 16;
}

static u64 at64(const u8* data, u32 offset) {
    return at32(data, offset) | (u64)at32(data, offset + 4) << 32;
}

// Filled up with spaces
static void copy_text(char* out, const u8* text, u32 size) {
    memcpy(out, text, size);

    while (size && (out[size - 1] == ' ' || !out[size - 1]))
        size--;

    out[size] = '\0';

    for (u32 i = 0; i < size; i++) {
        if (out[i] < ' ' || out[i] > '~')
            out[i] = '?';
    }
}

// [5.17.2.1]
int nvme_identify_controller(struct nvme* nvme) {
    struct nvme_command cmd = { .opcode = NVME_IDENTIFY, .cdw10 = NVME_ID_CONTROLLER };
    u8* id = dma_alloc_coherent(NVME_PAGE, DMA_BIT_MASK(64), &cmd.prp1);

    if (!id) return -ENOMEM;

    int result = nvme_admin_locked(nvme, &cmd, NULL, 0);

    // It may still write there. The controller is stopped later, so keep the memory.
    if (result == -ETIMEDOUT) return result;

    if (!result) {
        bool first = !nvme->model[0];
        u32 limit = id[77] && id[77] < 20 ? 8U << id[77] : ~0U;

        nvme->vendor = at16(id, 0);
        copy_text(nvme->serial, id + 4, 20);
        copy_text(nvme->model, id + 24, 40);
        copy_text(nvme->firmware, id + 64, 8);
        nvme->max_sectors = limit < NVME_MAX_BYTES / SECTOR_SIZE ? limit : NVME_MAX_BYTES / SECTOR_SIZE;
        nvme->cntlid = at16(id, 78);
        // In microseconds, but not all say it
        nvme->shutdown_ms = at32(id, 88) / 1000;
        nvme->namespace_events = at32(id, 92) & 1U << 8;
        nvme->namespaces = at32(id, 516);
        nvme->write_cache = id[525] & 1;

        if (first)
            pr_info("nvme nvme%d: %s, firmware %s, NVMe %u.%u, %u requests\n", nvme->number, nvme->model,
                    nvme->firmware, nvme->version >> 16, nvme->version >> 8 & 0xFF, nvme->tags.queue_depth);
    }

    dma_free_coherent(id, NVME_PAGE);

    return result;
}

static int identify(struct nvme* nvme, u8 what, u32 nsid, u8** out) {
    struct nvme_command cmd = { .opcode = NVME_IDENTIFY, .nsid = nsid, .cdw10 = what };

    *out = dma_alloc_coherent(NVME_PAGE, DMA_BIT_MASK(64), &cmd.prp1);
    if (!*out) return -ENOMEM;

    int result = nvme_admin(nvme, &cmd, NULL, 0);

    if (result) {
        dma_free_coherent(*out, NVME_PAGE);
        *out = NULL;
    }

    return result;
}

// Disks ------------------------------------------------------------------------

static int nvme_disk_ioctl(struct block_device* bdev, u32 mode, u32 cmd, void* arg) {
    struct nvme_ns* ns = bdev->disk->private_data;

    (void)mode;

    if (cmd == 0x4E40) return ns->nsid;         // NVME_IOCTL_ID

    return nvme_ioctl(ns->nvme, cmd, arg);
}

static void nvme_free_disk(struct gendisk* disk) {
    kfree(disk->private_data);
}

static const struct block_device_operations nvme_fops = { .ioctl = nvme_disk_ioctl, .free_disk = nvme_free_disk };

// The first number that no other disk has
static u32 choose_instance(struct nvme* nvme) {
    for (u32 number = 1;; number++) {
        struct nvme_ns* ns;
        bool used = false;

        list_for_each_entry(ns, &nvme->disks, node)
            used |= ns->instance == number;

        if (!used) return number;
    }
}

static void remove_namespace(struct nvme_ns* ns) {
    struct gendisk* disk = ns->disk;

    pr_info("%s: removed\n", disk->disk_name);
    list_del(&ns->node);
    del_gendisk(disk);
    put_disk(disk);                 // frees ns with the last user
}

static void read_uuid(struct nvme_ns* ns) {
    u8* names;

    if (ns->nvme->version < NVME_VERSION(1, 3) || identify(ns->nvme, NVME_ID_NAMES, ns->nsid, &names)) return;

    // Each has a type, a length and two bytes that mean nothing
    for (u32 at = 0; at + 20 <= NVME_PAGE && names[at + 1]; at += 4 + names[at + 1]) {
        if (names[at] == 3 && names[at + 1] == 16)
            memcpy(ns->uuid, names + at + 4, 16);
    }

    dma_free_coherent(names, NVME_PAGE);
}

static void add_namespace(struct nvme* nvme, u32 nsid, const u8* id, u8 shift, u64 sectors) {
    struct nvme_ns* ns = kzalloc(sizeof(*ns));
    struct gendisk* disk = ns ? blk_mq_alloc_disk(&nvme->tags, ns) : NULL;

    if (!disk) {
        kfree(ns);
        return;
    }

    ns->nvme = nvme;
    ns->nsid = nsid;
    ns->shift = shift;
    ns->disk = disk;
    ns->instance = choose_instance(nvme);
    memcpy(ns->nguid, id + 104, sizeof(ns->nguid));
    memcpy(ns->eui64, id + 120, sizeof(ns->eui64));
    read_uuid(ns);

    snprintf(disk->disk_name, sizeof(disk->disk_name), "nvme%dn%u", nvme->number, ns->instance);
    disk->fops = &nvme_fops;
    disk->private_data = ns;
    disk->write_cache = nvme->write_cache;
    disk->rotational = false;
    disk->limits = (struct queue_limits) {
        .logical_block_size = 1U << shift, .physical_block_size = 1U << shift, .max_sectors = nvme->max_sectors,
        .max_segments = BIO_MAX_VECS, .virt_boundary_mask = NVME_PAGE - 1,
    };
    disk->part0->read_only = id[99] & 1;
    set_capacity(disk, sectors);
    list_add_tail(&ns->node, &nvme->disks);

    pr_info("%s: %llu %u-byte blocks, %llu MiB%s\n", disk->disk_name, sectors >> (shift - SECTOR_SHIFT), 1U << shift,
            sectors >> 11, disk->part0->read_only ? ", read-only" : "");

    int error = device_add_disk(nvme->dev, disk);

    if (error) {
        pr_err("%s: cannot be added: %d\n", disk->disk_name, error);
        list_del(&ns->node);
        put_disk(disk);
        return;
    }

    nvme_add_disk_files(disk);
}

// Returns false if there is no such namespace [NVM Command Set 4.1.5.1]
static bool check_namespace(struct nvme* nvme, u32 nsid, struct nvme_ns* ns) {
    u8* id;
    int result = identify(nvme, NVME_ID_NAMESPACE, nsid, &id);

    if (result > 0) return NVME_STATUS(result) != NVME_BAD_NAMESPACE;
    if (result) return true;        // after a reset, we look again

    u8 format = (id[26] & 0xF) | (id[26] >> 1 & 0x30);
    u32 layout = at32(id, 128 + format * 4);
    u8 shift = layout >> 16;
    u64 blocks = at64(id, 0);
    bool usable = shift >= SECTOR_SHIFT && shift <= 12 && !(layout & 0xFFFF) &&
                  blocks <= ~0ULL >> (shift - SECTOR_SHIFT);
    u64 sectors = usable ? blocks << (shift - SECTOR_SHIFT) : 0;

    if (blocks && !usable)
        pr_warn("nvme nvme%d: namespace %u has blocks of 2^%d bytes with %d more, which is not supported\n",
                nvme->number, nsid, shift, layout & 0xFFFF);

    // Another one with the same number
    if (ns && (!usable || !blocks || ns->shift != shift || memcmp(ns->nguid, id + 104, sizeof(ns->nguid)) ||
               memcmp(ns->eui64, id + 120, sizeof(ns->eui64)))) {
        remove_namespace(ns);
        ns = NULL;
    }

    if (ns && ns->disk->part0->nr_sectors != sectors) {
        pr_info("%s: %llu MiB instead of %llu MiB\n", ns->disk->disk_name, sectors >> 11,
                ns->disk->part0->nr_sectors >> 11);
        set_capacity(ns->disk, sectors);
#ifdef CONFIG_NETLINK
        kobject_uevent(&ns->disk->part0->dev, "change");
#endif
    }

    if (!ns && usable && blocks)
        add_namespace(nvme, nsid, id, shift, sectors);

    dma_free_coherent(id, NVME_PAGE);

    return blocks != 0;
}

static struct nvme_ns* find_namespace(struct nvme* nvme, u32 nsid) {
    struct nvme_ns* ns;

    list_for_each_entry(ns, &nvme->disks, node) {
        if (ns->nsid == nsid) return ns;
    }

    return NULL;
}

static void look_at(struct nvme* nvme, u32 nsid) {
    if (!check_namespace(nvme, nsid, find_namespace(nvme, nsid))) {
        struct nvme_ns* ns = find_namespace(nvme, nsid);

        if (ns)
            remove_namespace(ns);
    }
}

// Those in between are not there. `to` is the first one that is not meant.
static void remove_range(struct nvme* nvme, u32 from, u64 to) {
    struct nvme_ns* ns;
    struct nvme_ns* next;

    list_for_each_entry_safe(ns, next, &nvme->disks, node) {
        if (ns->nsid >= from && ns->nsid < to)
            remove_namespace(ns);
    }
}

static void scan_namespaces(struct nvme* nvme) {
    u32 last = 0;
    u8* list;

    if (nvme_state(nvme) == NVME_DEAD) {
        remove_range(nvme, 0, ~0ULL);
        return;
    }

    if (nvme->version >= NVME_VERSION(1, 1)) {
        int result;

        // Each list has up to 1024, in order
        while (!(result = identify(nvme, NVME_ID_LIST, last, &list))) {
            u32 i, nsid = 0;

            for (i = 0; i < NVME_PAGE / 4; i++) {
                nsid = at32(list, i * 4);

                if (nsid <= last) break;

                remove_range(nvme, last + 1, nsid);
                look_at(nvme, nsid);
                last = nsid;
            }

            dma_free_coherent(list, NVME_PAGE);

            if (i < NVME_PAGE / 4) {
                remove_range(nvme, last + 1, ~0ULL);
                return;
            }
        }

        if (result < 0 || last) return;
    }

    for (u32 nsid = 1; nsid <= nvme->namespaces && nsid <= MAX_NAMESPACES; nsid++)
        look_at(nvme, nsid);
}

// Events -----------------------------------------------------------------------

static void handle_event(struct nvme* nvme) {
    u32 info = __atomic_load_n(&nvme->event_info, __ATOMIC_ACQUIRE);
    u8 type = info & 7, detail = info >> 8, log = info >> 16;
    struct nvme_command cmd = { .opcode = NVME_GET_LOG, .nsid = NVME_ALL };
    u32 size = log == LOG_CHANGES ? NVME_PAGE : 512;
    void* data = dma_alloc_coherent(NVME_PAGE, DMA_BIT_MASK(64), &cmd.prp1);

    if (type == EVENT_HEALTH)
        pr_warn("nvme nvme%d: warning about its health: %s\n", nvme->number, detail == 0 ? "it is not reliable" :
                detail == 1 ? "temperature" : detail == 2 ? "few spare blocks are left" : "other");
    else if (type == EVENT_ERROR)
        pr_warn("nvme nvme%d: reports error %d\n", nvme->number, detail);

    // It says nothing new about the same thing until this was read
    if (data && log) {
        cmd.cdw10 = log | (size / 4 - 1) << 16;
        nvme_admin(nvme, &cmd, NULL, 0);
    }

    dma_free_coherent(data, NVME_PAGE);
    nvme_ask_event(nvme);

    if (type == EVENT_NOTICE)
        nvme_wake(&nvme->scan_wait, &nvme->scan);
}

// Has its own thread because it waits for transfers, for which the other one may have to
// reset the controller
int nvme_scan_thread(void* arg) {
    struct nvme* nvme = arg;

    for (;;) {
        if (wait_event_interruptible(nvme->scan_wait, nvme_asked(&nvme->scan) || nvme_asked(&nvme->event))) continue;

        if (nvme_take(&nvme->event))
            handle_event(nvme);

        if (nvme_take(&nvme->scan)) {
            scan_namespaces(nvme);
            nvme_wake(&nvme->ready_wait, &nvme->ready);
        }
    }

    return 0;
}
