#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "nvme.h"

// /dev/nvme0 and the files in /sys

#define NVME_IOCTL_ADMIN_CMD 0xC0484E41
#define NVME_IOCTL_RESET     0x4E44
#define NVME_IOCTL_RESCAN    0x4E46

#define MAX_CONTROLLERS 64

struct nvme_passthru_cmd {
    u8 opcode;
    u8 flags;
    u16 reserved;
    u32 nsid;
    u32 cdw2, cdw3;
    u64 metadata;
    u64 addr;
    u32 metadata_len;
    u32 data_len;
    u32 cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
    u32 timeout_ms;
    u32 result;
};

_Static_assert(sizeof(struct nvme_passthru_cmd) == 72, "bad layout");

static struct nvme* controllers[MAX_CONTROLLERS];

// Any command from a program ----------------------------------------------------

static bool is_allowed(u8 opcode) {
    // These would take the queues away from the driver, or never end
    return opcode != NVME_DELETE_SQ && opcode != NVME_CREATE_SQ && opcode != NVME_DELETE_CQ &&
           opcode != NVME_CREATE_CQ && opcode != NVME_ASYNC_EVENT;
}

static int pass_through(struct nvme* nvme, struct nvme_passthru_cmd* user) {
    struct nvme_passthru_cmd p;

    if (copy_from_user(&p, user, sizeof(p))) return -EFAULT;
    if (p.flags || p.metadata || p.metadata_len || !is_allowed(p.opcode)) return -EINVAL;
    if (p.data_len > nvme->max_sectors * SECTOR_SIZE) return -EINVAL;

    struct nvme_command cmd = {
        .opcode = p.opcode, .nsid = p.nsid, .cdw2 = p.cdw2, .cdw3 = p.cdw3, .cdw10 = p.cdw10, .cdw11 = p.cdw11,
        .cdw12 = p.cdw12, .cdw13 = p.cdw13, .cdw14 = p.cdw14, .cdw15 = p.cdw15,
    };
    u64* pages = NULL;
    void* data = NULL;
    int result = 0;

    if (p.data_len) {
        u64 dma, pages_dma;

        data = dma_alloc_coherent(p.data_len, DMA_BIT_MASK(64), &dma);
        pages = dma_alloc_coherent(NVME_PAGE, DMA_BIT_MASK(64), &pages_dma);

        if (!data || !pages) {
            result = -ENOMEM;
        } else {
            for (u32 at = NVME_PAGE; at < p.data_len; at += NVME_PAGE)
                pages[at / NVME_PAGE - 1] = dma + at;

            cmd.prp1 = dma;
            cmd.prp2 = p.data_len <= NVME_PAGE ? 0 : p.data_len <= 2 * NVME_PAGE ? dma + NVME_PAGE : pages_dma;
        }

        // The lowest bits of the number say in which direction the data goes
        if (!result && (p.opcode & 1) && copy_from_user(data, (void*)p.addr, p.data_len))
            result = -EFAULT;
    }

    if (!result)
        result = nvme_admin(nvme, &cmd, &p.result, p.timeout_ms);

    if (result >= 0) {
        if (data && (p.opcode & 2) && copy_to_user((void*)p.addr, data, p.data_len))
            result = -EFAULT;
        else if (put_user(p.result, &user->result))
            result = -EFAULT;
    }

    if (p.opcode == NVME_FORMAT || p.opcode == NVME_NS_MANAGE || p.opcode == NVME_NS_ATTACH)
        nvme_wake(&nvme->scan_wait, &nvme->scan);

    dma_free_coherent(data, p.data_len);
    dma_free_coherent(pages, NVME_PAGE);

    return result;
}

int nvme_ioctl(struct nvme* nvme, u32 cmd, void* arg) {
    if (cmd != NVME_IOCTL_ADMIN_CMD && cmd != NVME_IOCTL_RESET && cmd != NVME_IOCTL_RESCAN) return -ENOTTY;
    if (!capable(CAP_SYS_ADMIN)) return -EACCES;

    if (cmd == NVME_IOCTL_ADMIN_CMD) return pass_through(nvme, arg);

    if (cmd == NVME_IOCTL_RESET)
        nvme_wake(&nvme->wait, &nvme->reset);
    else
        nvme_wake(&nvme->scan_wait, &nvme->scan);

    return 0;
}

static int nvme_open(struct inode* inode, struct file* file) {
    u32 number = MINOR(inode->rdev);

    file->private_data = number < MAX_CONTROLLERS ? controllers[number] : NULL;

    return file->private_data ? 0 : -ENXIO;
}

static int nvme_dev_ioctl(struct file* file, u64 cmd, void* arg) {
    return nvme_ioctl(file->private_data, cmd, arg);
}

static const struct file_operations nvme_dev_fops = { .open = nvme_open, .ioctl = nvme_dev_ioctl };

// Files of the controller --------------------------------------------------------

#define NVME_ATTR(name, format, value)                                                          \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct nvme* nvme = dev_get_drvdata(dev);                                               \
        (void)attr;                                                                             \
        (void)nvme;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

static cstr state_name(struct nvme* nvme) {
    static const cstr names[] = { "resetting", "live", "deleting", "dead" };

    return names[nvme_state(nvme)];
}

NVME_ATTR(model, "%s", nvme->model);
NVME_ATTR(serial, "%s", nvme->serial);
NVME_ATTR(firmware_rev, "%s", nvme->firmware);
NVME_ATTR(cntlid, "%d", nvme->cntlid);
NVME_ATTR(state, "%s", state_name(nvme));
NVME_ATTR(transport, "%s", "pcie");
NVME_ATTR(address, "%s", nvme->pdev->dev.name);
NVME_ATTR(queue_count, "%d", 2);

static ssize_t reset_controller_store(struct device* dev, const struct device_attribute* attr, const char* buf,
                                      usize count) {
    struct nvme* nvme = dev_get_drvdata(dev);

    (void)attr;
    (void)buf;
    nvme_wake(&nvme->wait, &nvme->reset);

    return count;
}

static ssize_t rescan_controller_store(struct device* dev, const struct device_attribute* attr, const char* buf,
                                       usize count) {
    struct nvme* nvme = dev_get_drvdata(dev);

    (void)attr;
    (void)buf;
    nvme_wake(&nvme->scan_wait, &nvme->scan);

    return count;
}

DEVICE_ATTR_WO(reset_controller);
DEVICE_ATTR_WO(rescan_controller);

static const struct attribute* const nvme_attrs[] = {
    &dev_attr_model.attr, &dev_attr_serial.attr, &dev_attr_firmware_rev.attr, &dev_attr_cntlid.attr,
    &dev_attr_state.attr, &dev_attr_transport.attr, &dev_attr_address.attr, &dev_attr_queue_count.attr,
    &dev_attr_reset_controller.attr, &dev_attr_rescan_controller.attr, NULL
};
ATTRIBUTE_GROUPS(nvme);

static struct device_class nvme_class = { .name = "nvme", .mode = 0600, .dev_groups = nvme_groups };

int nvme_add_controller(struct nvme* nvme) {
    static int major;

    if (nvme->number >= MAX_CONTROLLERS) return -ENOSPC;

    if (!major)
        major = register_chrdev(0, "nvme", &nvme_dev_fops, NULL);

    if (major < 0) return major;

    nvme->dev = device_create(&nvme_class, &nvme->pdev->dev, MKDEV(major, nvme->number), nvme, "nvme%d", nvme->number);

    if (!nvme->dev) return -ENOMEM;

    controllers[nvme->number] = nvme;

    return 0;
}

// Files of a disk ----------------------------------------------------------------

static struct nvme_ns* to_ns(struct device* dev) {
    return container_of(dev, struct block_device, dev)->disk->private_data;
}

static bool is_set(const u8* id, u32 size) {
    while (size--) {
        if (id[size]) return true;
    }

    return false;
}

static usize put_hex(char* out, const u8* id, u32 size) {
    for (u32 i = 0; i < size; i++)
        snprintf(out + i * 2, 3, "%02x", id[i]);

    return size * 2;
}

static usize put_uuid(char* out, const u8* id) {
    usize length = 0;

    for (u32 i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[length++] = '-';

        length += put_hex(out + length, id + i, 1);
    }

    return length;
}

static ssize_t nsid_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sysfs_emit(buf, "%u\n", to_ns(dev)->nsid);
}

// A name that no other disk in the world has
static ssize_t wwid_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct nvme_ns* ns = to_ns(dev);
    char id[40];

    (void)attr;

    if (is_set(ns->uuid, 16)) {
        put_uuid(id, ns->uuid);
        return sysfs_emit(buf, "uuid.%s\n", id);
    }

    if (is_set(ns->nguid, 16) || is_set(ns->eui64, 8)) {
        bool long_id = is_set(ns->nguid, 16);

        put_hex(id, long_id ? ns->nguid : ns->eui64, long_id ? 16 : 8);
        return sysfs_emit(buf, "eui.%s\n", id);
    }

    char serial[41], model[81];

    serial[0] = model[0] = '\0';
    put_hex(serial, (const u8*)ns->nvme->serial, strlen(ns->nvme->serial));
    put_hex(model, (const u8*)ns->nvme->model, strlen(ns->nvme->model));

    return sysfs_emit(buf, "nvme.%04x-%s-%s-%08x\n", ns->nvme->vendor, serial, model, ns->nsid);
}

DEVICE_ATTR_RO(nsid);
DEVICE_ATTR_RO(wwid);

void nvme_add_disk_files(struct gendisk* disk) {
    device_create_file(&disk->part0->dev, &dev_attr_nsid);
    device_create_file(&disk->part0->dev, &dev_attr_wwid);
}
