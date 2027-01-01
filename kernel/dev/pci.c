#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/dev/pci.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/time/timer.h>

#define PCI_ID         0x00
#define PCI_HEADER     0x0C         // the type is in the third byte
#define PCI_SUBSYSTEM  0x2C
#define PCI_BUSES      0x18         // of a bridge
#define PCI_ROM_NORMAL 0x30
#define PCI_ROM_BRIDGE 0x38
#define PCI_CAPS       0x34
#define PCI_IRQ        0x3C

#define STATUS_CAPS (1U << 20)      // in the upper half of PCI_COMMAND
#define PM_STATE    4               // in the capability
#define PM_D3_DELAY 10              // ms

#define CONFIG_SIZE 256
#define CONFIG_PUBLIC 64            // what everybody may read

#define BRIDGE_BARS 2

#define PCI_CLASS_VGA 0x0300        // without the interface

static struct pci_driver* to_pci_driver(struct device_driver* drv) {
    return container_of(drv, struct pci_driver, driver);
}

// Files in /sys ---------------------------------------------------------------------

#define PCI_ATTR(name, format, value)                                                           \
    static ssize_t name##_show(struct device* dev, const struct device_attribute* attr, char* buf) { \
        struct pci_dev* pdev = to_pci_dev(dev);                                                 \
        (void)attr;                                                                             \
        return sysfs_emit(buf, format "\n", value);                                             \
    }                                                                                           \
    DEVICE_ATTR_RO(name)

PCI_ATTR(vendor, "0x%04x", pdev->vendor);
PCI_ATTR(device, "0x%04x", pdev->device);
PCI_ATTR(subsystem_vendor, "0x%04x", pdev->subsystem_vendor);
PCI_ATTR(subsystem_device, "0x%04x", pdev->subsystem_device);
PCI_ATTR(class, "0x%06x", pdev->class);
PCI_ATTR(revision, "0x%02x", pdev->revision);
PCI_ATTR(irq, "%u", pci_irq_vector(pdev, 0));
PCI_ATTR(enable, "%u", !!(pci_read32(pdev->address, PCI_COMMAND) & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY)));

static int print_modalias(struct pci_dev* pdev, char* buf, usize size) {
    return snprintf(buf, size, "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X", pdev->vendor, pdev->device,
                    pdev->subsystem_vendor, pdev->subsystem_device, pdev->class >> 16, pdev->class >> 8 & 0xFF,
                    pdev->class & 0xFF);
}

static ssize_t modalias_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    char text[80];

    (void)attr;
    print_modalias(to_pci_dev(dev), text, sizeof(text));

    return sysfs_emit(buf, "%s\n", text);
}

static ssize_t resource_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    struct pci_dev* pdev = to_pci_dev(dev);
    int length = 0;

    (void)attr;

    for (int i = 0; i < PCI_AREAS; i++)
        length += sysfs_emit_at(buf, length, "0x%016llx 0x%016llx 0x%016llx\n", pdev->areas[i].start,
                                pdev->areas[i].end, (u64)pdev->areas[i].flags);

    return length;
}

// The graphics card with the picture of the bootloader. Programs such as Xorg use it if there are several.
static struct pci_dev* boot_vga;

static ssize_t boot_vga_show(struct device* dev, const struct device_attribute* attr, char* buf) {
    (void)attr;

    return sysfs_emit(buf, "%u\n", to_pci_dev(dev) == boot_vga);
}

static ssize_t config_read(struct file* file, struct kobject* kobj, const struct bin_attribute* attr, char* buf,
                           off_t offset, usize count) {
    struct pci_dev* pdev = to_pci_dev(kobj_to_dev(kobj));
    usize limit = capable(CAP_SYS_ADMIN) ? CONFIG_SIZE : CONFIG_PUBLIC;
    usize done = 0;

    (void)file;
    (void)attr;

    for (; done < count && offset + done < limit; done++) {
        u32 at = offset + done;

        buf[done] = pci_read32(pdev->address, at & ~3U) >> at % 4 * 8;
    }

    return done;
}

DEVICE_ATTR_RO(modalias);
DEVICE_ATTR_RO(resource);
DEVICE_ATTR_RO(boot_vga);

static const struct bin_attribute config_attr = {
    .attr = { "config", 0444 }, .size = CONFIG_SIZE, .read = config_read,
};

static const struct attribute* const pci_attrs[] = {
    &dev_attr_vendor.attr, &dev_attr_device.attr, &dev_attr_subsystem_vendor.attr, &dev_attr_subsystem_device.attr,
    &dev_attr_class.attr, &dev_attr_revision.attr, &dev_attr_irq.attr, &dev_attr_enable.attr,
    &dev_attr_modalias.attr, &dev_attr_resource.attr, &dev_attr_boot_vga.attr, NULL
};
static const struct bin_attribute* const pci_bin_attrs[] = { &config_attr, NULL };

static bool is_vga(const struct pci_dev* pdev) {
    return pdev->class >> 8 == PCI_CLASS_VGA;
}

static mode_t pci_attr_visible(struct kobject* kobj, const struct attribute* attr, int index) {
    (void)index;

    return attr == &dev_attr_boot_vga.attr && !is_vga(to_pci_dev(kobj_to_dev(kobj))) ? 0 : attr->mode;
}

static const struct attribute_group pci_group = {
    .is_visible = pci_attr_visible, .attrs = pci_attrs, .bin_attrs = pci_bin_attrs,
};
static const struct attribute_group* const pci_groups[] = { &pci_group, NULL };

static usize pci_uevent(struct device* dev, char* buf, usize size) {
    struct pci_dev* pdev = to_pci_dev(dev);
    char modalias[80];
    usize pos = uevent_add(buf, 0, size, "PCI_CLASS=%X", pdev->class);

    print_modalias(pdev, modalias, sizeof(modalias));
    pos = uevent_add(buf, pos, size, "PCI_ID=%04X:%04X", pdev->vendor, pdev->device);
    pos = uevent_add(buf, pos, size, "PCI_SUBSYS_ID=%04X:%04X", pdev->subsystem_vendor, pdev->subsystem_device);
    pos = uevent_add(buf, pos, size, "PCI_SLOT_NAME=%s", dev->name);

    return uevent_add(buf, pos, size, "MODALIAS=%s", modalias);
}

// Drivers -----------------------------------------------------------------------------

static bool pci_match(struct device* dev, struct device_driver* drv) {
    struct pci_dev* pdev = to_pci_dev(dev);

    for (const struct pci_device_id* id = to_pci_driver(drv)->id_table; id->vendor; id++) {
        if ((id->vendor == PCI_ANY_ID || id->vendor == pdev->vendor) &&
            (id->device == PCI_ANY_ID || id->device == pdev->device) &&
            (pdev->class & id->class_mask) == id->class)
            return true;
    }

    return false;
}

static struct bus_type pci_bus = {
    .name = "pci", .match = pci_match, .dev_groups = pci_groups, .uevent = pci_uevent,
};

static int pci_probe(struct device* dev) {
    return to_pci_driver(dev->driver)->probe(to_pci_dev(dev));
}

static void pci_remove(struct device* dev) {
    struct pci_driver* driver = to_pci_driver(dev->driver);

    if (driver->remove)
        driver->remove(to_pci_dev(dev));
}

static void pci_shutdown(struct device* dev) {
    struct pci_driver* driver = to_pci_driver(dev->driver);

    if (driver->shutdown)
        driver->shutdown(to_pci_dev(dev));
}

int pci_register_driver(struct pci_driver* driver) {
    driver->driver = (struct device_driver) {
        .name = driver->name, .bus = &pci_bus, .probe = pci_probe, .remove = pci_remove,
        .shutdown = pci_shutdown,
    };

    return driver_register(&driver->driver);
}

// For drivers -------------------------------------------------------------------------

u8 pci_find_capability(struct pci_dev* pdev, u8 id) {
    if (!(pci_read32(pdev->address, PCI_COMMAND) & STATUS_CAPS)) return 0;

    u8 at = pci_read32(pdev->address, PCI_CAPS) & 0xFC;

    // Limited, in case a broken device has a loop
    for (int i = 0; at && i < CONFIG_SIZE / 4; i++) {
        u32 header = pci_read32(pdev->address, at);

        if ((header & 0xFF) == id) return at;

        at = header >> 8 & 0xFC;
    }

    return 0;
}

// The upper half of the register has bits that are cleared by writing 1
static void set_command(struct pci_dev* pdev, u32 bits) {
    u32 command = pci_read32(pdev->address, PCI_COMMAND) & 0xFFFF;

    pci_write32(pdev->address, PCI_COMMAND, command | bits);
}

void pci_enable_device(struct pci_dev* pdev) {
    u8 pm = pci_find_capability(pdev, PCI_CAP_ID_PM);
    u32 state = pm ? pci_read32(pdev->address, pm + PM_STATE) : 0;

    if (state & 3) {
        u32 saved[PCI_BARS];

        // Waking up can reset it
        for (int i = 0; i < PCI_BARS; i++)
            saved[i] = pci_read32(pdev->address, PCI_BAR0 + i * 4);

        pci_write32(pdev->address, pm + PM_STATE, state & 0x7FFC);
        timer_sleep_ms(PM_D3_DELAY);

        for (int i = 0; i < PCI_BARS; i++)
            pci_write32(pdev->address, PCI_BAR0 + i * 4, saved[i]);
    }

    u32 bits = 0;

    for (int i = 0; i < PCI_BARS; i++)
        bits |= pdev->areas[i].flags & IORESOURCE_IO ? PCI_COMMAND_IO
              : pdev->areas[i].flags & IORESOURCE_MEM ? PCI_COMMAND_MEMORY : 0;

    set_command(pdev, bits);
}

void pci_set_master(struct pci_dev* pdev) {
    set_command(pdev, PCI_COMMAND_MASTER);
}

void pci_clear_master(struct pci_dev* pdev) {
    u32 command = pci_read32(pdev->address, PCI_COMMAND) & 0xFFFF;

    pci_write32(pdev->address, PCI_COMMAND, command & ~PCI_COMMAND_MASTER);
}

// The first screen of the bootloader is in the memory of the card
static bool has_boot_screen(const struct pci_dev* pdev) {
    const struct limine_framebuffer_response* response = limine_get_fb();

    if (!response || !response->framebuffer_count) return false;

    u64 screen = (u64)response->framebuffers[0]->address - limine_get_hhdm();

    for (int i = 0; i < PCI_BARS; i++) {
        const struct pci_area* area = &pdev->areas[i];

        if (area->flags & IORESOURCE_MEM && screen >= area->start && screen <= area->end) return true;
    }

    return false;
}

// Without a screen it is the first card that the firmware has switched on
static void check_boot_vga(struct pci_dev* pdev) {
    static bool found;

    if (found || !is_vga(pdev)) return;

    found = has_boot_screen(pdev);

    if (found || (!boot_vga && pci_read32(pdev->address, PCI_COMMAND) & PCI_COMMAND_MEMORY))
        boot_vga = pdev;
}

// Finding devices -----------------------------------------------------------------------

static u8 buses[256 / 8];           // that have been searched
static spinlock_t probe_lock = SPINLOCK_INIT;

static u32 write_and_read(struct pci_address at, u8 offset, u32 value) {
    pci_write32(at, offset, value);

    return pci_read32(at, offset);
}

// The size of an area is what remains if one writes ones to its register. The device
// must not answer to the wrong address in between.
static void read_areas(struct pci_dev* pdev) {
    struct pci_address at = pdev->address;
    int count = pdev->header == 0 ? PCI_BARS : pdev->header == 1 ? BRIDGE_BARS : 0;
    u64 flags = lock_acquire_irqsave(&probe_lock);
    u32 command = pci_read32(at, PCI_COMMAND) & 0xFFFF;

    pci_write32(at, PCI_COMMAND, command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY));

    for (int i = 0; i < count; i++) {
        struct pci_area* area = &pdev->areas[i];
        u8 offset = PCI_BAR0 + i * 4;
        u32 low = pci_read32(at, offset);
        u32 size = write_and_read(at, offset, 0xFFFFFFFF);

        pci_write32(at, offset, low);

        if (!size || size == 0xFFFFFFFF) continue;

        if (low & 1) {
            u32 mask = (size & ~3U) | 0xFFFF0000;

            area->start = low & 0xFFFC;
            area->end = area->start + (u32)~mask;
            area->flags = IORESOURCE_IO | IORESOURCE_SIZEALIGN | (low & 3);
        } else {
            u64 start = low & ~15U, mask = 0xFFFFFFFF00000000ULL | (size & ~15U);

            area->flags = IORESOURCE_MEM | IORESOURCE_SIZEALIGN | (low & 15) | (low & 8 ? IORESOURCE_PREFETCH : 0);

            if ((low & 6) == 4 && i + 1 < count) {
                u32 high = pci_read32(at, offset + 4);

                start |= (u64)high << 32;
                mask = (u64)write_and_read(at, offset + 4, 0xFFFFFFFF) << 32 | (size & ~15U);
                pci_write32(at, offset + 4, high);
                area->flags |= IORESOURCE_MEM_64;
                i++;
            }

            area->start = start;
            area->end = start + ~mask;
        }

        // The firmware did not use it
        if (!area->start)
            *area = (struct pci_area) { 0 };
    }

    if (pdev->header <= 1) {
        struct pci_area* rom = &pdev->areas[PCI_ROM];
        u8 offset = pdev->header ? PCI_ROM_BRIDGE : PCI_ROM_NORMAL;
        u32 low = pci_read32(at, offset);
        u32 size = write_and_read(at, offset, 0xFFFFF800) & 0xFFFFF800;

        pci_write32(at, offset, low);

        if (size && (low & 0xFFFFF800)) {
            rom->start = low & 0xFFFFF800;
            rom->end = rom->start + (u32)~size;
            rom->flags = IORESOURCE_MEM | IORESOURCE_PREFETCH | IORESOURCE_READONLY | IORESOURCE_SIZEALIGN | (low & 1);
        }
    }

    pci_write32(at, PCI_COMMAND, command);
    lock_release_irqrestore(&probe_lock, flags);
}

static void pci_release(struct device* dev) {
    kfree(to_pci_dev(dev));
}

static void scan_bus(struct device* parent, u8 bus);

static void add_function(struct device* parent, struct pci_address at) {
    u32 id = pci_read32(at, PCI_ID);
    struct pci_dev* pdev = kzalloc(sizeof(*pdev));

    if (!pdev) return;

    u32 class = pci_read32(at, PCI_CLASS);

    pdev->address = at;
    pdev->vendor = id;
    pdev->device = id >> 16;
    pdev->class = class >> 8;
    pdev->revision = class;
    pdev->header = pci_read32(at, PCI_HEADER) >> 16 & 0x7F;

    if (!pdev->header) {
        u32 subsystem = pci_read32(at, PCI_SUBSYSTEM);

        pdev->subsystem_vendor = subsystem;
        pdev->subsystem_device = subsystem >> 16;
    }

    u32 irq = pci_read32(at, PCI_IRQ);

    // Without a pin, the line means nothing
    pdev->irq = irq >> 8 & 0xFF && (irq & 0xFF) != 0xFF ? irq : 0;
    read_areas(pdev);
    snprintf(pdev->dev.name, sizeof(pdev->dev.name), "0000:%02x:%02x.%u", at.bus, at.device, at.function);
    pdev->dev.parent = parent;
    pdev->dev.bus = &pci_bus;
    pdev->dev.release = pci_release;
    check_boot_vga(pdev);

    if (device_register(&pdev->dev)) {
        if (boot_vga == pdev)
            boot_vga = NULL;

        put_device(&pdev->dev);
        return;
    }

    pr_info("pci %s: %04x:%04x, class %06x, irq %u\n", pdev->dev.name, pdev->vendor, pdev->device, pdev->class,
            pdev->irq);

    for (int i = 0; i < PCI_BARS; i++) {
        struct pci_area* area = &pdev->areas[i];

        if (area->flags)
            pr_debug("pci %s: bar %d: %s 0x%llx-0x%llx\n", pdev->dev.name, i,
                     area->flags & IORESOURCE_IO ? "ports" : "memory", (u64)area->start, (u64)area->end);
    }

    if (pdev->header == 1) {
        u8 below = pci_read32(at, PCI_BUSES) >> 8;

        if (below > at.bus)
            scan_bus(&pdev->dev, below);
    }
}

static void scan_bus(struct device* parent, u8 bus) {
    if (buses[bus / 8] & 1 << bus % 8) return;

    buses[bus / 8] |= 1 << bus % 8;

    for (u8 slot = 0; slot < 32; slot++) {
        struct pci_address at = { bus, slot, 0 };

        if ((u16)pci_read32(at, PCI_ID) == 0xFFFF) continue;

        int functions = pci_read32(at, PCI_HEADER) >> 16 & 0x80 ? 8 : 1;

        for (at.function = 0; at.function < functions; at.function++) {
            if ((u16)pci_read32(at, PCI_ID) != 0xFFFF)
                add_function(parent, at);
        }
    }
}

static bool bus_has_devices(u8 bus) {
    for (u8 slot = 0; slot < 32; slot++) {
        if ((u16)pci_read32((struct pci_address) { bus, slot, 0 }, PCI_ID) != 0xFFFF) return true;
    }

    return false;
}

static void release_root(struct device* dev) {
    kfree(dev);
}

static int pci_init(void) {
    int result = bus_register(&pci_bus);
    if (result < 0) return result;

    // Machines can have several buses that no bridge leads to
    for (int bus = 0; bus < 256; bus++) {
        if ((buses[bus / 8] & 1 << bus % 8) || !bus_has_devices(bus)) continue;

        struct device* root = kzalloc(sizeof(*root));
        if (!root) return -ENOMEM;

        snprintf(root->name, sizeof(root->name), "pci0000:%02x", bus);
        root->release = release_root;

        if (device_register(root)) {
            put_device(root);
            continue;
        }

        scan_bus(root, bus);
    }

    return 0;
}

subsys_initcall(pci_init);
