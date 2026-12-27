#include <nucleus/dev/pci.h>
#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/stdio.h>
#include "ehci.h"

// Starting and stopping an EHCI controller. See ehci_queue.c for the transfers.

#define FIRMWARE_TIME 1000          // ms

static bool wait_for(struct ehci* ehci, u32 at, u32 mask, u32 value, int ms) {
    for (int waited = 0; waited <= ms; waited++) {
        u32 now = ehci_read(ehci, at);

        if (now == ~0U) return false;
        if ((now & mask) == value) return true;

        timer_sleep_ms(1);
    }

    return false;
}

void ehci_die(struct ehci* ehci) {
    if (ehci->dead) return;

    ehci->dead = true;
    ehci_write(ehci, EHCI_USBINTR, 0);
    ehci_write(ehci, EHCI_USBCMD, 0);
    usb_hc_died(ehci->hcd);
}

static bool ehci_irq(struct usb_hcd* hcd) {
    struct ehci* ehci = to_ehci(hcd);
    u64 flags = lock_acquire_irqsave(&ehci->lock);

    // The registers may be gone, too
    if (ehci->dead) {
        lock_release_irqrestore(&ehci->lock, flags);
        return false;
    }

    u32 status = ehci_read(ehci, EHCI_USBSTS);
    bool gone = status == ~0U;

    status = gone ? 0 : status & STS_WANTED;

    if (status)
        ehci_write(ehci, EHCI_USBSTS, status);

    if (status & STS_IAA)
        ehci->doorbell_answered = true;

    if ((gone || (status & STS_FATAL)) && hcd->state == HC_STATE_RUNNING) {
        if (!gone)
            pr_err("ehci_hcd %s: error on the PCI bus\n", hcd->controller->name);

        ehci_die(ehci);
    }

    lock_release_irqrestore(&ehci->lock, flags);

    if (!status) return false;
    if (status & STS_PORT)
        usb_hcd_poll_rh_status(hcd);

    ehci_scan(ehci);

    return true;
}

// Until now, the firmware may have used it for its keyboard [5.1]
static void take_from_firmware(struct ehci* ehci) {
    struct pci_address address = ehci->pdev->address;
    u32 at = HCC_EECP(*(volatile u32*)(ehci->regs + EHCI_HCCPARAMS));

    for (int i = 0; at >= 0x40 && i < 16; i++) {
        u32 cap = pci_read32(address, at);

        if ((cap & 0xFF) == LEGSUP_ID) {
            int waited = 0;

            pci_write32(address, at, cap | LEGSUP_OS);

            while ((pci_read32(address, at) & LEGSUP_BIOS) && waited++ < FIRMWARE_TIME)
                timer_sleep_ms(1);

            if (waited > FIRMWARE_TIME) {
                pr_warn("ehci_hcd %s: the firmware does not let go\n", ehci->hcd->controller->name);
                pci_write32(address, at, LEGSUP_OS);
            }

            // No more interrupts for the firmware. The upper bits are cleared by 1.
            pci_write32(address, at + 4, 0xE0000000U);
        }

        at = cap >> 8 & 0xFF;
    }
}

static bool halt(struct ehci* ehci) {
    ehci_write(ehci, EHCI_USBINTR, 0);
    ehci_write(ehci, EHCI_USBCMD, ehci_read(ehci, EHCI_USBCMD) & ~(CMD_RUN | CMD_IAAD));

    return wait_for(ehci, EHCI_USBSTS, STS_HALTED, STS_HALTED, 20);
}

static void free_memory(struct ehci* ehci) {
    ehci_free_lists(ehci);
    iounmap((void*)ehci->regs);
    ehci->regs = NULL;
}

static int prepare(struct ehci* ehci) {
    take_from_firmware(ehci);
    halt(ehci);
    ehci_write(ehci, EHCI_USBCMD, CMD_RESET);

    if (!wait_for(ehci, EHCI_USBCMD, CMD_RESET, 0, 250)) {
        pr_err("ehci_hcd %s: cannot be reset\n", ehci->hcd->controller->name);
        return -ETIMEDOUT;
    }

    return ehci_make_lists(ehci) ? 0 : -ENOMEM;
}

static int ehci_reset(struct usb_hcd* hcd) {
    struct ehci* ehci = to_ehci(hcd);
    struct pci_area* area = &ehci->pdev->areas[0];

    if (!(area->flags & IORESOURCE_MEM)) return -ENODEV;

    ehci->regs = ioremap(area->start, area->end - area->start + 1);
    if (!ehci->regs) return -ENOMEM;

    u32 params = *(volatile u32*)(ehci->regs + EHCI_HCSPARAMS);

    ehci->op = ehci->regs + ehci->regs[0];
    ehci->ports = HCS_PORTS(params);
    ehci->companions = HCS_COMPANIONS(params);
    ehci->power_control = params & HCS_POWER;

    int result = params == ~0U || !ehci->ports ? -ENODEV : prepare(ehci);

    if (result < 0)
        free_memory(ehci);

    return result;
}

static void ehci_shutdown(struct usb_hcd* hcd) {
    struct ehci* ehci = to_ehci(hcd);

    u64 flags = lock_acquire_irqsave(&ehci->lock);
    ehci->dead = true;
    lock_release_irqrestore(&ehci->lock, flags);

    del_timer_sync(&ehci->timer);
    halt(ehci);
}

static void ehci_stop(struct usb_hcd* hcd) {
    struct ehci* ehci = to_ehci(hcd);

    ehci_shutdown(hcd);
    ehci_write(ehci, EHCI_CONFIGFLAG, 0);
    ehci_write(ehci, EHCI_USBCMD, CMD_RESET);
    wait_for(ehci, EHCI_USBCMD, CMD_RESET, 0, 250);
    free_memory(ehci);
}

static int ehci_start(struct usb_hcd* hcd) {
    struct ehci* ehci = to_ehci(hcd);

    if (*(volatile u32*)(ehci->regs + EHCI_HCCPARAMS) & HCC_64BIT)
        ehci_write(ehci, EHCI_SEGMENT, 0);

    ehci_write(ehci, EHCI_PERIODIC, ehci->frames_dma);
    ehci_write(ehci, EHCI_ASYNC, ehci->async->dma);
    ehci_write(ehci, EHCI_USBSTS, STS_WANTED);
    ehci_write(ehci, EHCI_USBCMD, CMD_RUN | CMD_THRESHOLD);

    if (!wait_for(ehci, EHCI_USBSTS, STS_HALTED, 0, 20)) {
        pr_err("ehci_hcd %s: does not start\n", hcd->controller->name);
        ehci_stop(hcd);
        return -EIO;
    }

    // From here on, the ports belong to this controller and not to its companions
    ehci_write(ehci, EHCI_CONFIGFLAG, 1);
    ehci_read(ehci, EHCI_CONFIGFLAG);
    timer_sleep_ms(5);
    ehci_write(ehci, EHCI_USBINTR, STS_WANTED);

    return 0;
}

static int ehci_get_frame_number(struct usb_hcd* hcd) {
    return ehci_read(to_ehci(hcd), EHCI_FRINDEX) >> 3 & (EHCI_FRAMES - 1);
}

static const struct hc_driver ehci_driver = {
    .description = "ehci_hcd",
    .product_desc = "EHCI Host Controller",
    .hcd_priv_size = sizeof(struct ehci),
    .flags = HCD_USB2,
    .irq = ehci_irq,
    .reset = ehci_reset,
    .start = ehci_start,
    .stop = ehci_stop,
    .shutdown = ehci_shutdown,
    .get_frame_number = ehci_get_frame_number,
    .urb_enqueue = ehci_urb_enqueue,
    .urb_dequeue = ehci_urb_dequeue,
    .endpoint_disable = ehci_endpoint_disable,
    .endpoint_reset = ehci_endpoint_reset,
    .hub_status_data = ehci_hub_status_data,
    .hub_control = ehci_hub_control,
    .relinquish_port = ehci_relinquish_port,
    .port_handed_over = ehci_port_handed_over,
    .clear_tt_buffer_complete = ehci_clear_tt_buffer_complete,
};

static int ehci_probe(struct pci_dev* pdev) {
    struct usb_hcd* hcd = usb_create_hcd(&ehci_driver, &pdev->dev);
    if (!hcd) return -ENOMEM;

    struct ehci* ehci = to_ehci(hcd);

    ehci->hcd = hcd;
    ehci->pdev = pdev;
    lock_init(&ehci->lock);
    INIT_LIST_HEAD(&ehci->all);
    INIT_LIST_HEAD(&ehci->done);
    INIT_LIST_HEAD(&ehci->tts);
    timer_setup(&ehci->timer, ehci_timer);
    pci_enable_device(pdev);
    pci_set_master(pdev);

    int vectors = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES);
    int result = usb_add_hcd(hcd, vectors > 0 ? pci_irq_vector(pdev, 0) : 0);

    if (result < 0) {
        pci_free_irq_vectors(pdev);
        usb_put_hcd(hcd);
        return result;
    }

    dev_set_drvdata(&pdev->dev, hcd);

    return 0;
}

static void ehci_remove(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);

    usb_remove_hcd(hcd);
    pci_free_irq_vectors(pdev);
    usb_put_hcd(hcd);
}

static void ehci_pci_shutdown(struct pci_dev* pdev) {
    struct usb_hcd* hcd = dev_get_drvdata(&pdev->dev);

    if (hcd)
        usb_hcd_shutdown(hcd);
}

static const struct pci_device_id ehci_ids[] = {
    { PCI_ANY_ID, PCI_ANY_ID, 0x0C0320, 0xFFFFFF },
    { 0 },
};

static struct pci_driver ehci_pci_driver = {
    .name = "ehci_hcd", .id_table = ehci_ids, .probe = ehci_probe, .remove = ehci_remove,
    .shutdown = ehci_pci_shutdown,
};

static int ehci_init(void) {
    return pci_register_driver(&ehci_pci_driver);
}

device_initcall(ehci_init);
