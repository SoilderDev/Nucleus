#include "nv.h"
#include "disp.h"
#include "render.h"

#include <nucleus/boot/limine_req.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/proc/sched.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

#define BOOT_ID       0x000000
#define BAR1_BLOCK    0xB80F40
#define NVIDIA        0x10DE
#define DISPLAY_CLASS 0x030000

#define POLL_MS 200

static const struct nv_chip chips[] = {
    { 0x162, NV_TURING, "TU102", "tu102", ".fwsignature_tu10x" },
    { 0x164, NV_TURING, "TU104", "tu102", ".fwsignature_tu10x" },
    { 0x166, NV_TURING, "TU106", "tu102", ".fwsignature_tu10x" },
    { 0x167, NV_TURING, "TU117", "tu116", ".fwsignature_tu11x" },
    { 0x168, NV_TURING, "TU116", "tu116", ".fwsignature_tu11x" },
    { 0x172, NV_AMPERE, "GA102", "ga102", ".fwsignature_ga10x" },
    { 0x173, NV_AMPERE, "GA103", "ga102", ".fwsignature_ga10x" },
    { 0x174, NV_AMPERE, "GA104", "ga102", ".fwsignature_ga10x" },
    { 0x176, NV_AMPERE, "GA106", "ga102", ".fwsignature_ga10x" },
    { 0x177, NV_AMPERE, "GA107", "ga102", ".fwsignature_ga10x" },
    { 0x192, NV_ADA, "AD102", "ad102", ".fwsignature_ad10x" },
    { 0x193, NV_ADA, "AD103", "ad102", ".fwsignature_ad10x" },
    { 0x194, NV_ADA, "AD104", "ad102", ".fwsignature_ad10x" },
    { 0x196, NV_ADA, "AD106", "ad102", ".fwsignature_ad10x" },
    { 0x197, NV_ADA, "AD107", "ad102", ".fwsignature_ad10x" },
};

// Whoever changes it from WAITING decides what happens
enum { STATE_WAITING, STATE_STARTED, STATE_STOPPED };

static void free_firmware(struct nv* nv) {
    const struct firmware** all[] = { &nv->fw_gsp, &nv->fw_boot, &nv->fw_load, &nv->fw_unload, &nv->fw_loader };

    for (u32 i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        release_firmware(*all[i]);
        *all[i] = NULL;
    }
}

static void free_card(struct nv* nv) {
    nv_disp_free(nv);
    nv_render_fini(nv);
    nv_vram_fini(nv);
    nv_gsp_free(nv);
    free_firmware(nv);
    kvfree(nv->bios);
    kfree(nv->message);
    iounmap((void*)nv->regs);
    kfree(nv);
}

static void nv_release(struct shadow_card* card) {
    free_card(to_nv(card));
}

static int check_fb(struct shadow_card* card, const struct drm_framebuffer* fb) {
    struct nv_surface surface;

    (void)card;

    return nv_fb_surface(fb, &surface);
}

static const struct shadow_ops nv_shadow_ops = {
    .mode_valid = nv_mode_valid, .set_mode = nv_set_mode, .disable = nv_disable, .detect = nv_detect,
    .release = nv_release, .check_fb = check_fb, .scan_out = nv_scan_out, .panic = nv_panic,
    .vblank_time = nv_vblank_time, .flip_done = nv_flip_done, .set_cursor = nv_set_cursor,
    .move_cursor = nv_move_cursor,
};

// Blocks of 1 to 32 times 8 lines, for this generation of memory and the usual kind of pixels
#define BLOCKS(height) (3ULL << 56 | 1ULL << 22 | 2ULL << 20 | 6ULL << 12 | 0x10 | (height))

static const u64 modifiers[] = {
    BLOCKS(0), BLOCKS(1), BLOCKS(2), BLOCKS(3), BLOCKS(4), BLOCKS(5), DRM_FORMAT_MOD_LINEAR,
};

static const struct drm_driver nv_drm_driver = {
    .name = "nvkms", .desc = "NVIDIA graphics cards with GSP", .major = 1, .minor = 0, SHADOW_DRIVER,
};

#ifdef CONFIG_DRM_NVIDIA_RENDER

// Mesa knows this name, and which version can do what
static const struct drm_driver nv_render_driver = {
    .name = "nouveau", .desc = "NVIDIA graphics cards with GSP", .major = 1, .minor = 4, .patchlevel = 1,
    .features = DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
    .dumb_create = shadow_dumb_create, .gem_prime_import = shadow_prime_import, .panic_flush = shadow_panic_flush,
    .release = shadow_release, .open = nv_render_open, .postclose = nv_render_close, .ioctls = nv_render_ioctls,
    .num_ioctls = NV_RENDER_IOCTLS,
};

static void start_render(struct nv* nv) {
    char text[8];

    if (cmdline_get("nvidia.render", text, sizeof(text)) > 0 && text[0] == '0') return;

    int error = nv_render_init(nv);

    if (!error) {
        // Nobody can have opened it before
        nv->shadow.drm.driver = &nv_render_driver;
        return;
    }

    nv_err(nv, "the card cannot draw, and only shows pictures: %d\n", error);
    nv_render_stop(nv);
}

#else

static void start_render(struct nv* nv) {
    (void)nv;
}

#endif

// Starting ------------------------------------------------------------------------------------------

static int load_firmware(struct nv* nv) {
    static const cstr files[] = { "gsp", "bootloader", "booter_load", "booter_unload" };
    const struct firmware** all[] = { &nv->fw_gsp, &nv->fw_boot, &nv->fw_load, &nv->fw_unload };
    char name[64];

    for (u32 i = 0; i < 4; i++) {
        snprintf(name, sizeof(name), "nvidia/%s/gsp/%s-" NV_FIRMWARE_VERSION ".bin", nv->chip->firmware, files[i]);

        int error = firmware_request_nowarn(all[i], name, &nv->pdev->dev);

        if (error == -ENOENT)
            nv_info(nv, "%s: there is no /lib/firmware/%s, the mode of the BIOS stays\n", nv->chip->name, name);
        if (error) return error;
    }

    // Cards without DMA for falcons have a small program that does it
    if (nv->chip->family != NV_TURING) return 0;

    snprintf(name, sizeof(name), "nvidia/%s/acr/bl.bin", nv->chip->firmware);

    return request_firmware(&nv->fw_loader, name, &nv->pdev->dev);
}

static int start_display(struct nv* nv) {
    int error = shadow_card_init(&nv->shadow, &nv_drm_driver, &nv_shadow_ops, &nv->pdev->dev, 8192, 8192);

    if (error) return error;

    nv->has_drm = true;
    nv->shadow.modifiers = modifiers;
    nv->shadow.modifier_count = sizeof(modifiers) / sizeof(modifiers[0]);
    snprintf(nv->shadow.drm.unique, sizeof(nv->shadow.drm.unique), "pci:%s", nv->pdev->dev.name);
    error = nv_disp_init(nv);

    if (error) return error;

    start_render(nv);
    error = shadow_card_register(&nv->shadow);
    nv->registered = !error;

    return error;
}

static int start(struct nv* nv) {
    const struct pci_area* window = &nv->pdev->areas[1];
    int error = nv_bios_load(nv);

    if (error) return error;

    pci_set_master(nv->pdev);
    // The firmware makes page tables for the window, and the picture is not in them
    simpledrm_pause(window->start, window->end - window->start + 1, true);
    nv->bar1_mode = nv_rd32(nv, BAR1_BLOCK);
    error = nv_gsp_start(nv);

    if (!error)
        error = start_display(nv);

    if (!error) return 0;

    nv_render_stop(nv);
    nv_disp_stop(nv);
    nv_gsp_stop(nv);

    if (nv->taken) {
        nv_err(nv, "there is no picture any more: %d\n", error);
    } else {
        nv_wr32(nv, BAR1_BLOCK, nv->bar1_mode);
        simpledrm_pause(window->start, window->end - window->start + 1, false);
        nv_err(nv, "the card cannot be started, the mode of the BIOS stays: %d\n", error);
    }

    return error;
}

static int nv_thread(void* arg) {
    struct nv* nv = arg;
    int error = load_firmware(nv), state = STATE_WAITING;

    if (!__atomic_compare_exchange_n(&nv->state, &state, STATE_STARTED, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        // The card is gone, and nobody else knows about this any more
        free_card(nv);
        return 0;
    }

    if (!error)
        error = start(nv);

    while (!error && __atomic_load_n(&nv->state, __ATOMIC_ACQUIRE) == STATE_STARTED) {
        nv_rpc_wait(nv, 0, NULL, 0, 0);
        nv_chan_check(nv);

        if (__atomic_exchange_n(&nv->monitors_changed, false, __ATOMIC_ACQ_REL)) {
            // Some need a moment
            timer_sleep_ms(100);
            drm_helper_hpd_irq_event(&nv->shadow.drm);
            nv_outputs_check(nv);
        }

        timer_sleep_ms(POLL_MS);
    }

    if (!error) {
        nv_render_stop(nv);
        nv_disp_stop(nv);
        nv_gsp_stop(nv);
    }

    free_firmware(nv);
    complete(&nv->finished);

    return 0;
}

// The card ------------------------------------------------------------------------------------------------

static const struct nv_chip* find_chip(u32 id) {
    for (u32 i = 0; i < sizeof(chips) / sizeof(chips[0]); i++) {
        if (chips[i].id == (id >> 20 & 0x1FF)) return &chips[i];
    }

    return NULL;
}

static int nv_probe(struct pci_dev* pdev) {
    const struct pci_area* areas = pdev->areas;
    char text[8];

    if (cmdline_get("nvidia.modeset", text, sizeof(text)) > 0 && text[0] == '0') return -ENODEV;
    if (!areas[0].start || areas[0].end - areas[0].start + 1 < NV_REGS_SIZE || !areas[1].start) return -ENODEV;

    struct nv* nv = kzalloc(sizeof(*nv));

    if (!nv) return -ENOMEM;

    pci_enable_device(pdev);
    nv->pdev = pdev;
    nv->regs = ioremap(areas[0].start, NV_REGS_SIZE);
    nv->message = kmalloc(NV_MESSAGE_SIZE);
    nv->gsp = (struct nv_falcon) { nv, "GSP", 0x110000 };
    nv->sec2 = (struct nv_falcon) { nv, "SEC2", 0x840000 };
    mutex_init(&nv->lock);
    mutex_init(&nv->vram_lock);
    mutex_init(&nv->chunk_lock);
    mutex_init(&nv->tlb_lock);
    init_completion(&nv->finished);

    int error = nv->regs && nv->message ? 0 : -ENOMEM;

    if (!error) {
        u32 id = nv_rd32(nv, BOOT_ID);

        nv->chip = find_chip(id);

        if (!nv->chip) {
            nv_info(nv, "%s: this chip (%x) is not supported, the mode of the BIOS stays\n", pdev->dev.name, id);
            error = -ENODEV;
        }
    }

    if (error) {
        free_card(nv);
        return error;
    }

    dev_set_drvdata(&pdev->dev, nv);

    // The firmware is on the root filesystem
    if (kernel_thread(nv_thread, nv, "nvkms", -1) >= 0) return 0;

    free_card(nv);

    return -ENOMEM;
}

// Returns whether the card is still there to be freed
static bool stop_thread(struct nv* nv) {
    if (__atomic_exchange_n(&nv->state, STATE_STOPPED, __ATOMIC_SEQ_CST) == STATE_WAITING) return false;

    wait_for_completion(&nv->finished);

    return true;
}

static void nv_remove(struct pci_dev* pdev) {
    struct nv* nv = dev_get_drvdata(&pdev->dev);

    if (!stop_thread(nv)) return;

    if (nv->has_drm)
        shadow_card_remove(&nv->shadow);
    else
        free_card(nv);
}

// The memory that the firmware has protected can only be used again after it was stopped
static void nv_shutdown(struct pci_dev* pdev) {
    stop_thread(dev_get_drvdata(&pdev->dev));
}

static const struct pci_device_id nv_ids[] = {
    { NVIDIA, PCI_ANY_ID, DISPLAY_CLASS, 0xFF0000 },
    { 0, 0, 0, 0 },
};

static struct pci_driver nv_driver = {
    .name = "nvkms", .id_table = nv_ids, .probe = nv_probe, .remove = nv_remove, .shutdown = nv_shutdown,
};

static int nv_init(void) {
    return pci_register_driver(&nv_driver);
}

device_initcall(nv_init);
