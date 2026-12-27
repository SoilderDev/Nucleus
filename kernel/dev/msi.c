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

static void write_msix(void* ctx, u32 address, u32 data) {
    volatile u32* entry = ((struct pci_dev*)ctx)->msix_table;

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

static bool enable_msix(struct pci_dev* pdev) {
    u8 cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
    if (!cap) return false;

    u32 table = pci_read32(pdev->address, cap + MSIX_TABLE);
    u32 count = MSIX_COUNT(pci_read32(pdev->address, cap));
    u32 index = table & 7, offset = table & ~7U;

    if (index >= PCI_BARS || !(pdev->areas[index].flags & IORESOURCE_MEM)) return false;

    pdev->msix_table = ioremap(pdev->areas[index].start + offset, count * ENTRY_WORDS * sizeof(u32));
    if (!pdev->msix_table) return false;

    pdev->msi_cap = cap;
    pdev->msi_irq = irq_alloc_msi(write_msix, pdev);

    if (!pdev->msi_irq) {
        iounmap((void*)pdev->msix_table);
        pdev->msix_table = NULL;
        return false;
    }

    // The firmware may have left something in the table
    change_register(pdev, cap, 0, MSIX_ENABLE | MSIX_MASK_ALL);

    for (u32 i = 0; i < count; i++)
        pdev->msix_table[i * ENTRY_WORDS + 3] = ENTRY_MASKED;

    change_register(pdev, cap, MSIX_MASK_ALL, 0);

    return true;
}

static bool enable_msi(struct pci_dev* pdev) {
    pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);

    // It is switched on together with the interrupt
    if (pdev->msi_cap)
        pdev->msi_irq = irq_alloc_msi(write_msi, pdev);

    return pdev->msi_irq;
}

int pci_alloc_irq_vectors(struct pci_dev* pdev, u32 min, u32 max, u32 flags) {
    if (!min || max < min) return -EINVAL;
    if (min > 1) return -ENOSPC;

    if (((flags & PCI_IRQ_MSIX) && enable_msix(pdev)) || ((flags & PCI_IRQ_MSI) && enable_msi(pdev))) {
        change_register(pdev, PCI_COMMAND, 0xFFFF0000, PCI_COMMAND_INTX_DISABLE);
        return 1;
    }

    return (flags & PCI_IRQ_INTX) && pdev->irq ? 1 : -ENOSPC;
}

u32 pci_irq_vector(struct pci_dev* pdev, u32 number) {
    return number ? 0 : pdev->msi_irq ? pdev->msi_irq : pdev->irq;
}

// After irq_unregister()
void pci_free_irq_vectors(struct pci_dev* pdev) {
    if (!pdev->msi_irq) return;

    irq_free_msi(pdev->msi_irq);
    pdev->msi_irq = 0;

    if (pdev->msix_table) {
        change_register(pdev, pdev->msi_cap, MSIX_ENABLE, 0);
        iounmap((void*)pdev->msix_table);
        pdev->msix_table = NULL;
    }

    change_register(pdev, PCI_COMMAND, 0xFFFF0000 | PCI_COMMAND_INTX_DISABLE, 0);
}
