#include <nucleus/errno.h>
#include <nucleus/dev/pci.h>
#include <nucleus/irq/irq.h>
#include <nucleus/mem/vmalloc.h>

// Interrupts of PCI devices as messages: the device writes a number to an address that
// belongs to a CPU. The older way, MSI, has the message in the configuration space, and
// MSI-X in a table in the memory of the device.

// The upper half of the first register of both capabilities
#define MSI_ENABLE    (1U << 16)
#define MSI_COUNT     (7U << 20)
#define MSI_64BIT     (1U << 23)
#define MSIX_ENABLE   (1U << 31)
#define MSIX_MASK_ALL (1U << 30)
#define MSIX_COUNT(x) (((x) >> 16 & 0x7FF) + 1)

#define MSIX_TABLE 4                // offset of the table, and its area in 3 bits
#define ENTRY_WORDS 4               // address, its upper half, data, control
#define ENTRY_MASKED 1

static void change_register(struct pci_dev* pdev, u8 offset, u32 clear, u32 set) {
    pci_write32(pdev->address, offset, (pci_read32(pdev->address, offset) & ~clear) | set);
}

static void write_msi(void* ctx, u32 address, u32 data) {
    struct pci_dev* pdev = ctx;
    u8 cap = pdev->msi_cap;

    if (!address) {
        change_register(pdev, cap, MSI_ENABLE, 0);
        return;
    }

    bool wide = pci_read32(pdev->address, cap) & MSI_64BIT;

    pci_write32(pdev->address, cap + 4, address);

    if (wide)
        pci_write32(pdev->address, cap + 8, 0);

    pci_write32(pdev->address, cap + (wide ? 12 : 8), data);
    change_register(pdev, cap, MSI_COUNT, MSI_ENABLE);
}

static void write_msix(struct pci_dev* pdev, u32 number, u32 address, u32 data) {
    volatile u32* entry = pdev->msix_table + number * ENTRY_WORDS;

    if (!address) {
        entry[3] = ENTRY_MASKED;
        (void)entry[3];             // it has arrived when this returns
        return;
    }

    entry[0] = address;
    entry[1] = 0;
    entry[2] = data;
    entry[3] = 0;
}

// One function for each message, as they only get the device
#define WRITE_MSIX(n) \
    static void write_msix##n(void* ctx, u32 address, u32 data) { write_msix(ctx, n, address, data); }

WRITE_MSIX(0)
WRITE_MSIX(1)
WRITE_MSIX(2)
WRITE_MSIX(3)
WRITE_MSIX(4)
WRITE_MSIX(5)
WRITE_MSIX(6)
WRITE_MSIX(7)

static const msi_write_t msix_writers[PCI_MAX_VECTORS] = {
    write_msix0, write_msix1, write_msix2, write_msix3, write_msix4, write_msix5, write_msix6, write_msix7,
};

static void free_messages(struct pci_dev* pdev) {
    for (u32 i = 0; i < PCI_MAX_VECTORS; i++) {
        if (pdev->msi_irqs[i])
            irq_free_msi(pdev->msi_irqs[i]);

        pdev->msi_irqs[i] = 0;
    }

    if (pdev->msix_table) {
        iounmap((void*)pdev->msix_table);
        pdev->msix_table = NULL;
    }
}

// Returns the number of messages
static u32 enable_msix(struct pci_dev* pdev, u32 min, u32 max) {
    u8 cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
    if (!cap) return 0;

    u32 table = pci_read32(pdev->address, cap + MSIX_TABLE);
    u32 count = MSIX_COUNT(pci_read32(pdev->address, cap));
    u32 index = table & 7, offset = table & ~7U, wanted = max < count ? max : count;

    if (wanted > PCI_MAX_VECTORS)
        wanted = PCI_MAX_VECTORS;

    if (wanted < min || index >= PCI_BARS || !(pdev->areas[index].flags & IORESOURCE_MEM)) return 0;

    pdev->msix_table = ioremap(pdev->areas[index].start + offset, count * ENTRY_WORDS * sizeof(u32));
    if (!pdev->msix_table) return 0;

    u32 got = 0;

    while (got < wanted && (pdev->msi_irqs[got] = irq_alloc_msi(msix_writers[got], pdev)))
        got++;

    if (got < min) {
        free_messages(pdev);
        return 0;
    }

    pdev->msi_cap = cap;

    // The firmware may have left something in the table
    change_register(pdev, cap, 0, MSIX_ENABLE | MSIX_MASK_ALL);

    for (u32 i = 0; i < count; i++)
        pdev->msix_table[i * ENTRY_WORDS + 3] = ENTRY_MASKED;

    change_register(pdev, cap, MSIX_MASK_ALL, 0);

    return got;
}

static u32 enable_msi(struct pci_dev* pdev) {
    pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);

    // It is switched on together with the interrupt
    if (pdev->msi_cap)
        pdev->msi_irqs[0] = irq_alloc_msi(write_msi, pdev);

    return pdev->msi_irqs[0] ? 1 : 0;
}

int pci_alloc_irq_vectors(struct pci_dev* pdev, u32 min, u32 max, u32 flags) {
    if (!min || max < min) return -EINVAL;

    u32 count = flags & PCI_IRQ_MSIX ? enable_msix(pdev, min, max) : 0;

    if (!count && min == 1 && (flags & PCI_IRQ_MSI))
        count = enable_msi(pdev);

    if (count) {
        change_register(pdev, PCI_COMMAND, 0xFFFF0000, PCI_COMMAND_INTX_DISABLE);
        return count;
    }

    return min == 1 && (flags & PCI_IRQ_INTX) && pdev->irq ? 1 : -ENOSPC;
}

u32 pci_irq_vector(struct pci_dev* pdev, u32 number) {
    if (number >= PCI_MAX_VECTORS) return 0;
    if (pdev->msi_irqs[0]) return pdev->msi_irqs[number];

    return number ? 0 : pdev->irq;
}

// After irq_unregister()
void pci_free_irq_vectors(struct pci_dev* pdev) {
    if (!pdev->msi_irqs[0]) return;

    if (pdev->msix_table)
        change_register(pdev, pdev->msi_cap, MSIX_ENABLE, 0);

    free_messages(pdev);
    change_register(pdev, PCI_COMMAND, 0xFFFF0000 | PCI_COMMAND_INTX_DISABLE, 0);
}
