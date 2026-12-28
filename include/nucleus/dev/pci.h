#ifndef _DEV_PCI_H
#define _DEV_PCI_H

#include <nucleus/arch/pci.h>
#include <nucleus/dev/device.h>

// Devices on the PCI bus. All of them are found during boot, and drivers get those
// they have in their table.

#define PCI_BARS  6
#define PCI_ROM   6
#define PCI_AREAS 7
#define PCI_MAX_VECTORS 8

#define PCI_ANY_ID 0xFFFFFFFF

// Flags of an area
#define IORESOURCE_IO       0x00000100
#define IORESOURCE_MEM      0x00000200
#define IORESOURCE_PREFETCH 0x00002000
#define IORESOURCE_READONLY 0x00004000
#define IORESOURCE_SIZEALIGN 0x00040000
#define IORESOURCE_MEM_64   0x00100000

struct pci_area {
    u64 start, end;                 // the last byte or port, or both 0
    u32 flags;                      // IORESOURCE_*, and the lowest bits of the register
};

struct pci_dev {
    struct device dev;
    struct pci_address address;
    u16 vendor, device;
    u16 subsystem_vendor, subsystem_device;
    u32 class;                      // with subclass and interface
    u8 revision;
    u8 header;                      // 1 for a bridge
    u8 irq;                         // of the line, or 0
    u8 msi_irqs[PCI_MAX_VECTORS];   // of the messages, or 0
    u8 msi_cap;                     // the capability it uses
    volatile u32* msix_table;       // NULL with plain MSI
    struct pci_area areas[PCI_AREAS];
};

struct pci_device_id {
    u32 vendor, device;             // PCI_ANY_ID for all
    u32 class, class_mask;
};

struct pci_driver {
    cstr name;
    const struct pci_device_id* id_table;   // up to an entry with zeros
    int (*probe)(struct pci_dev* dev);
    void (*remove)(struct pci_dev* dev);
    void (*shutdown)(struct pci_dev* dev);  // the power goes off or the system restarts
    struct device_driver driver;
};

int pci_register_driver(struct pci_driver* driver);

// Switches a device on, with its memory and ports
void pci_enable_device(struct pci_dev* dev);
// Lets it read and write memory on its own
void pci_set_master(struct pci_dev* dev);
void pci_clear_master(struct pci_dev* dev);
// The offset of a capability in the configuration space, or 0
u8 pci_find_capability(struct pci_dev* dev, u8 id);

#define PCI_CAP_ID_PM   0x01
#define PCI_CAP_ID_MSI  0x05
#define PCI_CAP_ID_MSIX 0x11

// Interrupts. The best kind of those in `flags` is taken: messages do not depend on
// what the firmware says about lines, and are never shared. Returns how many there are, or
// -ENOSPC if there are less than `min`. Only MSI-X has more than one, and at most
// PCI_MAX_VECTORS. The number for irq_register() comes from pci_irq_vector().
#define PCI_IRQ_INTX 0x1
#define PCI_IRQ_MSI  0x2
#define PCI_IRQ_MSIX 0x4
#define PCI_IRQ_ALL_TYPES (PCI_IRQ_INTX | PCI_IRQ_MSI | PCI_IRQ_MSIX)

int pci_alloc_irq_vectors(struct pci_dev* dev, u32 min, u32 max, u32 flags);
u32 pci_irq_vector(struct pci_dev* dev, u32 number);
void pci_free_irq_vectors(struct pci_dev* dev);

static inline struct pci_dev* to_pci_dev(struct device* dev) {
    return container_of(dev, struct pci_dev, dev);
}

#endif // _DEV_PCI_H
