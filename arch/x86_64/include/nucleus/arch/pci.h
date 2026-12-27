#ifndef _PCI_H
#define _PCI_H

#include <nucleus/kernel.h>

// Registers of PCI devices, over the I/O ports that every PC has. Drivers find their
// device with <nucleus/dev/pci.h>.

#define PCI_COMMAND 0x04
#define PCI_CLASS   0x08        // revision, interface, and the class in the upper half
#define PCI_BAR0    0x10

#define PCI_COMMAND_IO     0x1
#define PCI_COMMAND_MEMORY 0x2
#define PCI_COMMAND_MASTER 0x4
#define PCI_COMMAND_INTX_DISABLE 0x400

#define PCI_CLASS_IDE 0x0101

struct pci_address {
    u8 bus, device, function;
};

u32 pci_read32(struct pci_address at, u8 offset);
void pci_write32(struct pci_address at, u8 offset, u32 value);

// The physical address of a memory region, or 0
u64 pci_memory_bar(struct pci_address at, int index);
// The first port of an I/O region, or 0
u16 pci_io_bar(struct pci_address at, int index);

#endif // _PCI_H
