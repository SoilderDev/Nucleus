#include <nucleus/arch/io.h>
#include <nucleus/arch/pci.h>
#include <nucleus/util/spinlock.h>

#define CONFIG_ADDRESS 0xCF8
#define CONFIG_DATA    0xCFC
#define CONFIG_ENABLE  0x80000000U

#define BAR_IO       0x1
#define BAR_TYPE     0x6
#define BAR_64BIT    0x4
#define BAR_MASK     0xFFFFFFF0U

static spinlock_t pci_lock = SPINLOCK_INIT;

static void select_register(struct pci_address at, u8 offset) {
    outl(CONFIG_ADDRESS, CONFIG_ENABLE | (u32)at.bus << 16 | (u32)at.device << 11 | (u32)at.function << 8 |
                         (offset & 0xFC));
}

u32 pci_read32(struct pci_address at, u8 offset) {
    u64 flags = lock_acquire_irqsave(&pci_lock);

    select_register(at, offset);
    u32 value = inl(CONFIG_DATA);
    lock_release_irqrestore(&pci_lock, flags);

    return value;
}

void pci_write32(struct pci_address at, u8 offset, u32 value) {
    u64 flags = lock_acquire_irqsave(&pci_lock);

    select_register(at, offset);
    outl(CONFIG_DATA, value);
    lock_release_irqrestore(&pci_lock, flags);
}

u64 pci_memory_bar(struct pci_address at, int index) {
    u32 low = pci_read32(at, PCI_BAR0 + index * 4);

    if (low & BAR_IO) return 0;

    u64 address = low & BAR_MASK;

    if ((low & BAR_TYPE) == BAR_64BIT)
        address |= (u64)pci_read32(at, PCI_BAR0 + index * 4 + 4) << 32;

    return address;
}

u16 pci_io_bar(struct pci_address at, int index) {
    u32 value = pci_read32(at, PCI_BAR0 + index * 4);

    return value & BAR_IO ? value & 0xFFFC : 0;
}
