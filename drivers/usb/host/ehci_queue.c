#include <nucleus/errno.h>
#include "ehci.h"

// The schedules of an EHCI controller. There are no transfers yet.

static struct ehci_qh* alloc_qh(struct ehci* ehci) {
    u64 dma;
    struct ehci_qh* qh = dma_pool_zalloc(ehci->qhs, &dma);

    if (!qh) return NULL;

    qh->dma = dma;
    qh->link = qh->next = qh->alternate = LINK_TERM;
    INIT_LIST_HEAD(&qh->node);
    INIT_LIST_HEAD(&qh->all_node);
    INIT_LIST_HEAD(&qh->urbs);

    return qh;
}

void ehci_scan(struct ehci* ehci) {
    (void)ehci;
}

void ehci_timer(struct timer_list* timer) {
    (void)timer;
}

int ehci_urb_enqueue(struct usb_hcd* hcd, struct urb* urb) {
    (void)hcd, (void)urb;
    return -EOPNOTSUPP;
}

int ehci_urb_dequeue(struct usb_hcd* hcd, struct urb* urb, int status) {
    (void)hcd, (void)urb, (void)status;
    return -EIDRM;
}

void ehci_endpoint_disable(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    (void)hcd, (void)ep;
}

void ehci_endpoint_reset(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    (void)hcd, (void)ep;
}

void ehci_clear_tt_buffer_complete(struct usb_hcd* hcd, struct usb_host_endpoint* ep) {
    (void)hcd, (void)ep;
}

bool ehci_make_lists(struct ehci* ehci) {
    u64 mask = ehci->hcd->dma_mask;

    ehci->frames = dma_alloc_coherent(EHCI_FRAMES * sizeof(u32), mask, &ehci->frames_dma);
    // Neither may cross a page
    ehci->tds = dma_pool_create(sizeof(struct ehci_td), 32, mask);
    ehci->qhs = dma_pool_create(sizeof(struct ehci_qh), 32, mask);
    if (!ehci->frames || !ehci->tds || !ehci->qhs) return false;

    for (int i = 0; i < EHCI_FRAMES; i++)
        ehci->frames[i] = LINK_TERM;

    // The hardware recognises by this one that it has gone around the ring
    ehci->async = alloc_qh(ehci);
    if (!ehci->async) return false;

    ehci->async->link = ehci->async->dma | LINK_QH;
    ehci->async->info1 = QH_HEAD | QH_HIGH;
    ehci->async->info2 = 1U << 30;
    ehci->async->token = TD_HALTED;

    return true;
}

void ehci_free_lists(struct ehci* ehci) {
    dma_free_coherent(ehci->frames, EHCI_FRAMES * sizeof(u32));
    dma_pool_destroy(ehci->tds);
    dma_pool_destroy(ehci->qhs);
    ehci->frames = NULL;
    ehci->tds = ehci->qhs = NULL;
}
