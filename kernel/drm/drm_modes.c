#include "internal.h"

// Modes: lists of the usual ones, calculating others, and what monitors say about themselves (EDID)

#define PH DRM_MODE_FLAG_PHSYNC
#define NH DRM_MODE_FLAG_NHSYNC
#define PV DRM_MODE_FLAG_PVSYNC
#define NV DRM_MODE_FLAG_NVSYNC

#define MODE(clk, h, hs, he, ht, v, vs, ve, vt, f) \
    { .clock = clk, .hdisplay = h, .hsync_start = hs, .hsync_end = he, .htotal = ht, \
      .vdisplay = v, .vsync_start = vs, .vsync_end = ve, .vtotal = vt, .flags = f }

// For computer monitors (VESA DMT). Those with NV are for flat screens, with less of a pause
// between the lines ("reduced blanking"), except for the sizes up to 1024x768.
static const struct drm_mode_modeinfo dmt_modes[] = {
    MODE(25175, 640, 656, 752, 800, 480, 490, 492, 525, NH | NV),
    MODE(31500, 640, 664, 704, 832, 480, 489, 492, 520, NH | NV),
    MODE(31500, 640, 656, 720, 840, 480, 481, 484, 500, NH | NV),
    MODE(36000, 800, 824, 896, 1024, 600, 601, 603, 625, PH | PV),
    MODE(40000, 800, 840, 968, 1056, 600, 601, 605, 628, PH | PV),
    MODE(50000, 800, 856, 976, 1040, 600, 637, 643, 666, PH | PV),
    MODE(49500, 800, 816, 896, 1056, 600, 601, 604, 625, PH | PV),
    MODE(33750, 848, 864, 976, 1088, 480, 486, 494, 517, PH | PV),
    MODE(65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, NH | NV),
    MODE(75000, 1024, 1048, 1184, 1328, 768, 771, 777, 806, NH | NV),
    MODE(78750, 1024, 1040, 1136, 1312, 768, 769, 772, 800, PH | PV),
    MODE(74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, PH | PV),
    MODE(68250, 1280, 1328, 1360, 1440, 768, 771, 778, 790, PH | NV),
    MODE(79500, 1280, 1344, 1472, 1664, 768, 771, 778, 798, NH | PV),
    MODE(71000, 1280, 1328, 1360, 1440, 800, 803, 809, 823, PH | NV),
    MODE(83500, 1280, 1352, 1480, 1680, 800, 803, 809, 831, NH | PV),
    MODE(108000, 1280, 1376, 1488, 1800, 960, 961, 964, 1000, PH | PV),
    MODE(108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, PH | PV),
    MODE(135000, 1280, 1296, 1440, 1688, 1024, 1025, 1028, 1066, PH | PV),
    MODE(85500, 1360, 1424, 1536, 1792, 768, 771, 777, 795, PH | PV),
    MODE(85500, 1366, 1436, 1579, 1792, 768, 771, 774, 798, PH | PV),
    MODE(72000, 1366, 1380, 1436, 1500, 768, 769, 772, 800, PH | PV),
    MODE(101000, 1400, 1448, 1480, 1560, 1050, 1053, 1057, 1080, PH | NV),
    MODE(121750, 1400, 1488, 1632, 1864, 1050, 1053, 1057, 1089, NH | PV),
    MODE(88750, 1440, 1488, 1520, 1600, 900, 903, 909, 926, PH | NV),
    MODE(106500, 1440, 1520, 1672, 1904, 900, 903, 909, 934, NH | PV),
    MODE(108000, 1600, 1624, 1704, 1800, 900, 901, 904, 1000, PH | PV),
    MODE(162000, 1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, PH | PV),
    MODE(119000, 1680, 1728, 1760, 1840, 1050, 1053, 1059, 1080, PH | NV),
    MODE(146250, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, NH | PV),
    MODE(204750, 1792, 1920, 2120, 2448, 1344, 1345, 1348, 1394, NH | PV),
    MODE(218250, 1856, 1952, 2176, 2528, 1392, 1393, 1396, 1439, NH | PV),
    MODE(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, PH | PV),
    MODE(154000, 1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, PH | NV),
    MODE(193250, 1920, 2056, 2256, 2592, 1200, 1203, 1209, 1245, NH | PV),
    MODE(234000, 1920, 2048, 2256, 2600, 1440, 1441, 1444, 1500, NH | PV),
    MODE(162000, 2048, 2074, 2154, 2250, 1152, 1153, 1156, 1200, PH | PV),
    MODE(268500, 2560, 2608, 2640, 2720, 1600, 1603, 1609, 1646, PH | NV),
    MODE(348500, 2560, 2752, 3032, 3504, 1600, 1603, 1609, 1658, NH | PV),
    MODE(556744, 4096, 4104, 4136, 4176, 2160, 2208, 2216, 2222, PH | NV),
    MODE(556188, 4096, 4104, 4136, 4176, 2160, 2208, 2216, 2222, PH | NV),
};

// For televisions (CTA-861), with their numbers
static const struct { u8 id; struct drm_mode_modeinfo mode; } cta_modes[] = {
    { 1, MODE(25175, 640, 656, 752, 800, 480, 490, 492, 525, NH | NV) },
    { 2, MODE(27000, 720, 736, 798, 858, 480, 489, 495, 525, NH | NV) },
    { 3, MODE(27000, 720, 736, 798, 858, 480, 489, 495, 525, NH | NV) },
    { 4, MODE(74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, PH | PV) },
    { 16, MODE(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, PH | PV) },
    { 17, MODE(27000, 720, 732, 796, 864, 576, 581, 586, 625, NH | NV) },
    { 18, MODE(27000, 720, 732, 796, 864, 576, 581, 586, 625, NH | NV) },
    { 19, MODE(74250, 1280, 1720, 1760, 1980, 720, 725, 730, 750, PH | PV) },
    { 31, MODE(148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, PH | PV) },
    { 32, MODE(74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, PH | PV) },
    { 33, MODE(74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, PH | PV) },
    { 34, MODE(74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, PH | PV) },
    { 63, MODE(297000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, PH | PV) },
    { 89, MODE(185625, 2560, 3108, 3152, 3300, 1080, 1084, 1089, 1125, PH | PV) },
    { 90, MODE(198000, 2560, 2808, 2852, 3000, 1080, 1084, 1089, 1100, PH | PV) },
    { 93, MODE(297000, 3840, 5116, 5204, 5500, 2160, 2168, 2178, 2250, PH | PV) },
    { 94, MODE(297000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, PH | PV) },
    { 95, MODE(297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, PH | PV) },
    { 96, MODE(594000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, PH | PV) },
    { 97, MODE(594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, PH | PV) },
    { 101, MODE(594000, 4096, 5064, 5152, 5280, 2160, 2168, 2178, 2250, PH | PV) },
    { 102, MODE(594000, 4096, 4184, 4272, 4400, 2160, 2168, 2178, 2250, PH | PV) },
    { 125, MODE(742500, 5120, 6216, 6304, 6600, 2160, 2168, 2178, 2250, PH | PV) },
};

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

// Modes in general ---------------------------------------------------------------------------

u32 drm_mode_vrefresh(const struct drm_mode_modeinfo* mode) {
    if (!mode->htotal || !mode->vtotal) return 0;

    u64 pixels = (u64)mode->clock * 1000, size = (u64)mode->htotal * mode->vtotal;

    if (mode->flags & DRM_MODE_FLAG_INTERLACE)
        pixels *= 2;
    if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
        size *= 2;
    if (mode->vscan > 1)
        size *= mode->vscan;

    return (pixels + size / 2) / size;
}

bool drm_mode_equal(const struct drm_mode_modeinfo* a, const struct drm_mode_modeinfo* b) {
    return a->clock == b->clock && a->hdisplay == b->hdisplay && a->hsync_start == b->hsync_start &&
           a->hsync_end == b->hsync_end && a->htotal == b->htotal && a->hskew == b->hskew &&
           a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end &&
           a->vtotal == b->vtotal && a->vscan == b->vscan && a->flags == b->flags;
}

// For modes from programs
int drm_mode_validate(const struct drm_mode_modeinfo* mode) {
    bool horizontal = mode->hdisplay && mode->hsync_start >= mode->hdisplay &&
                      mode->hsync_end >= mode->hsync_start && mode->htotal >= mode->hsync_end;
    bool vertical = mode->vdisplay && mode->vsync_start >= mode->vdisplay && mode->vsync_end >= mode->vsync_start &&
                    mode->vtotal >= mode->vsync_end;

    if (mode->clock > INT32_MAX / 1000 || (mode->flags & ~(u32)DRM_MODE_FLAG_ALL)) return -EINVAL;

    return mode->clock && horizontal && vertical ? 0 : -EINVAL;
}

void drm_mode_set_name(struct drm_mode_modeinfo* mode) {
    snprintf(mode->name, sizeof(mode->name), "%dx%d%s", mode->hdisplay, mode->vdisplay,
             mode->flags & DRM_MODE_FLAG_INTERLACE ? "i" : "");
}

static struct drm_display_mode* new_mode(const struct drm_mode_modeinfo* info, u32 type) {
    struct drm_display_mode* mode = kzalloc(sizeof(*mode));

    if (!mode) return NULL;

    mode->info = *info;
    mode->info.type = type;
    mode->info.vrefresh = drm_mode_vrefresh(info);
    drm_mode_set_name(&mode->info);

    return mode;
}

void drm_mode_probed_add(struct drm_connector* connector, struct drm_display_mode* mode) {
    if (mode)
        list_add_tail(&mode->node, &connector->probed_modes);
}

static int add(struct drm_connector* connector, const struct drm_mode_modeinfo* info) {
    struct drm_display_mode* mode = new_mode(info, DRM_MODE_TYPE_DRIVER);

    drm_mode_probed_add(connector, mode);

    return mode ? 1 : 0;
}

// The time of a line and of the pauses follows from the size, by a formula for tubes that is
// still used today. In integers, times are in 1/1000 of a microsecond.
struct drm_display_mode* drm_cvt_mode(u32 width, u32 height, u32 refresh) {
    const u32 granularity = 8, porch = 3, min_sync_and_back_porch = 550 * 1000;

    if (!width || !height || width > 16384 || height > 16384) return NULL;
    if (!refresh)
        refresh = 60;

    u32 h = width - width % granularity, v = height;
    u32 vsync = 10;                                     // depends on the shape

    if (v % 3 == 0 && v * 4 / 3 == h)
        vsync = 4;
    else if (v % 9 == 0 && v * 16 / 9 == h)
        vsync = 5;
    else if (v % 10 == 0 && v * 16 / 10 == h)
        vsync = 6;
    else if ((v % 4 == 0 && v * 5 / 4 == h) || (v % 9 == 0 && v * 15 / 9 == h))
        vsync = 7;

    u64 line = (1000000000ULL - (u64)min_sync_and_back_porch * refresh) * 2 / ((u64)(v + porch) * 2 * refresh);
    u32 sync_and_back = min_sync_and_back_porch / line + 1;

    if (sync_and_back < vsync + porch)
        sync_and_back = vsync + porch;

    i64 blank_percent = 30000 - 300 * (i64)line / 1000;     // of the line, in 1/1000

    if (blank_percent < 20000)
        blank_percent = 20000;

    u32 blank = h * blank_percent / (100000 - blank_percent);

    blank -= blank % (2 * granularity);

    struct drm_mode_modeinfo info = { .hdisplay = h, .vdisplay = v, .flags = NH | PV };

    info.htotal = h + blank;
    info.hsync_end = h + blank / 2;
    info.hsync_start = info.hsync_end - info.htotal * 8 / 100;
    info.hsync_start += granularity - info.hsync_start % granularity;
    info.vsync_start = v + porch;
    info.vsync_end = info.vsync_start + vsync;
    info.vtotal = v + porch + sync_and_back;
    info.clock = (u64)info.htotal * 1000000 / line;

    return new_mode(&info, 0);
}

int drm_add_modes_noedid(struct drm_connector* connector, u32 max_width, u32 max_height) {
    int count = 0;

    for (u32 i = 0; i < COUNT(dmt_modes); i++) {
        if (dmt_modes[i].hdisplay <= max_width && dmt_modes[i].vdisplay <= max_height &&
            drm_mode_vrefresh(&dmt_modes[i]) <= 61)
            count += add(connector, &dmt_modes[i]);
    }

    return count;
}

// EDID ---------------------------------------------------------------------------------------------

#define EDID_BLOCK 128

static bool block_is_valid(const u8* block) {
    u8 sum = 0;

    for (int i = 0; i < EDID_BLOCK; i++)
        sum += block[i];

    return !sum;
}

// A known mode, preferably without reduced blanking, or a calculated one
static int add_size(struct drm_connector* connector, u32 width, u32 height, u32 refresh, bool calculate) {
    const struct drm_mode_modeinfo* found = NULL;

    for (u32 i = 0; i < COUNT(dmt_modes); i++) {
        const struct drm_mode_modeinfo* mode = &dmt_modes[i];
        bool reduced = (mode->flags & (PH | NV)) == (PH | NV);

        if (mode->hdisplay == width && mode->vdisplay == height && drm_mode_vrefresh(mode) == refresh &&
            (!found || !reduced))
            found = mode;
    }

    if (found) return add(connector, found);
    if (!calculate) return 0;

    struct drm_display_mode* mode = drm_cvt_mode(width, height, refresh);

    if (!mode) return 0;

    mode->info.type = DRM_MODE_TYPE_DRIVER;
    drm_mode_probed_add(connector, mode);

    return 1;
}

static int add_established(struct drm_connector* connector, const u8* edid) {
    static const struct { u8 byte, bit; u16 width, height, refresh; } sizes[] = {
        { 35, 5, 640, 480, 60 }, { 35, 3, 640, 480, 73 }, { 35, 2, 640, 480, 75 }, { 35, 1, 800, 600, 56 },
        { 35, 0, 800, 600, 60 }, { 36, 7, 800, 600, 72 }, { 36, 6, 800, 600, 75 }, { 36, 3, 1024, 768, 60 },
        { 36, 2, 1024, 768, 70 }, { 36, 1, 1024, 768, 75 }, { 36, 0, 1280, 1024, 75 },
    };
    int count = 0;

    for (u32 i = 0; i < COUNT(sizes); i++) {
        if (edid[sizes[i].byte] & 1U << sizes[i].bit)
            count += add_size(connector, sizes[i].width, sizes[i].height, sizes[i].refresh, false);
    }

    return count;
}

static int add_standard(struct drm_connector* connector, const u8* edid, const u8* entry) {
    if ((entry[0] == 1 && entry[1] == 1) || (!entry[0] && !entry[1]) || (entry[0] == 0x20 && entry[1] == 0x20))
        return 0;

    u32 width = (entry[0] + 31) * 8, height = 0;

    switch (entry[1] >> 6) {
    case 0: height = edid[19] >= 3 ? width * 10 / 16 : width; break;
    case 1: height = width * 3 / 4; break;
    case 2: height = width * 4 / 5; break;
    case 3: height = width * 9 / 16; break;
    }

    return add_size(connector, width, height, (entry[1] & 63) + 60, true);
}

// More of the usual sizes, one bit for each. Only those with 60 Hz.
static int add_established3(struct drm_connector* connector, const u8* bits) {
    static const struct { u8 byte, bit; u16 width, height; } sizes[] = {
        { 0, 3, 848, 480 }, { 1, 6, 1280, 768 }, { 1, 3, 1280, 960 }, { 1, 1, 1280, 1024 }, { 2, 7, 1360, 768 },
        { 2, 5, 1440, 900 }, { 2, 1, 1400, 1050 }, { 3, 5, 1680, 1050 }, { 3, 2, 1600, 1200 },
        { 4, 5, 1792, 1344 }, { 4, 3, 1856, 1392 }, { 4, 0, 1920, 1200 }, { 5, 5, 1920, 1440 },
    };
    int count = 0;

    for (u32 i = 0; i < COUNT(sizes); i++) {
        if (bits[sizes[i].byte] & 1U << sizes[i].bit)
            count += add_size(connector, sizes[i].width, sizes[i].height, 60, false);
    }

    return count;
}

// 18 bytes with all details of a mode
static int add_detailed(struct drm_connector* connector, const u8* d, bool* preferred) {
    u32 clock = (d[0] | d[1] << 8) * 10;
    u32 h = d[2] | (d[4] & 0xF0) << 4, h_blank = d[3] | (d[4] & 0x0F) << 8;
    u32 v = d[5] | (d[7] & 0xF0) << 4, v_blank = d[6] | (d[7] & 0x0F) << 8;
    u32 h_offset = d[8] | (d[11] & 0xC0) << 2, h_sync = d[9] | (d[11] & 0x30) << 4;
    u32 v_offset = d[10] >> 4 | (d[11] & 0x0C) << 2, v_sync = (d[10] & 0x0F) | (d[11] & 0x03) << 4;
    bool interlaced = d[17] & 0x80, separate = (d[17] & 0x18) == 0x18;

    if (h < 64 || v < 64 || !h_sync || !v_sync || interlaced) return 0;

    struct drm_mode_modeinfo info = {
        .clock = clock, .hdisplay = h, .hsync_start = h + h_offset, .hsync_end = h + h_offset + h_sync,
        .htotal = h + h_blank, .vdisplay = v, .vsync_start = v + v_offset, .vsync_end = v + v_offset + v_sync,
        .vtotal = v + v_blank,
    };

    // Some monitors have a pause that is too short for their own signal
    if (info.hsync_end > info.htotal)
        info.htotal = info.hsync_end + 1;
    if (info.vsync_end > info.vtotal)
        info.vtotal = info.vsync_end + 1;

    info.flags = separate && d[17] & 2 ? PH : NH;
    info.flags |= separate && d[17] & 4 ? PV : NV;

    struct drm_display_mode* mode = new_mode(&info, DRM_MODE_TYPE_DRIVER | (*preferred ? DRM_MODE_TYPE_PREFERRED : 0));

    *preferred = false;
    drm_mode_probed_add(connector, mode);

    return mode ? 1 : 0;
}

static int add_descriptor(struct drm_connector* connector, const u8* edid, const u8* d, bool* preferred) {
    int count = 0;

    if (d[0] || d[1]) return add_detailed(connector, d, preferred);

    if (d[3] == 0xF7) return add_established3(connector, d + 6);

    if (d[3] == 0xFA) {
        for (int i = 0; i < 6; i++)
            count += add_standard(connector, edid, d + 5 + i * 2);
    }

    return count;
}

// The extension that television sets and most newer monitors have
static int add_cta(struct drm_connector* connector, const u8* edid, const u8* block) {
    u32 details = block[2];
    int count = 0;
    bool preferred = false;

    if (block[1] >= 3 && details <= EDID_BLOCK - 1) {
        for (u32 i = 4; i < details; i += (block[i] & 31) + 1) {
            if (block[i] >> 5 != 2) continue;                   // the list of modes

            for (u32 j = i + 1; j <= i + (block[i] & 31) && j < details; j++) {
                // The upper bit of the older numbers says that it is the native one
                u8 id = block[j] >= 129 && block[j] <= 192 ? block[j] & 127 : block[j];

                for (u32 k = 0; k < COUNT(cta_modes); k++) {
                    if (cta_modes[k].id == id)
                        count += add(connector, &cta_modes[k].mode);
                }
            }
        }
    }

    for (u32 i = details; details >= 4 && i + 18 < EDID_BLOCK; i += 18)
        count += add_descriptor(connector, edid, block + i, &preferred);

    return count;
}

int drm_connector_update_edid(struct drm_connector* connector, const u8* edid, usize size) {
    static const u8 header[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    struct drm_device* dev = connector->dev;
    struct drm_property_blob* blob = NULL;

    if (edid && (size < EDID_BLOCK || memcmp(edid, header, sizeof(header)) || !block_is_valid(edid)))
        edid = NULL;

    if (edid) {
        usize wanted = (edid[126] + 1) * EDID_BLOCK;

        size = size < wanted ? size - size % EDID_BLOCK : wanted;

        if (connector->edid && connector->edid->length == size && !memcmp(connector->edid->data, edid, size))
            blob = drm_property_blob_get(connector->edid);
        else
            blob = drm_property_create_blob(dev, size, edid);

        if (IS_ERR(blob))
            blob = NULL;
    }

    drm_property_blob_put(connector->edid);
    connector->edid = blob;
    drm_object_set_value(&connector->base, dev->mode_config->edid, blob ? blob->base.id : 0);
    connector->width_mm = edid ? edid[21] * 10 : 0;
    connector->height_mm = edid ? edid[22] * 10 : 0;

    if (!edid) return 0;

    bool preferred = true;
    int count = 0;

    for (int i = 54; i < 126; i += 18)
        count += add_descriptor(connector, edid, edid + i, &preferred);
    for (int i = 38; i < 54; i += 2)
        count += add_standard(connector, edid, edid + i);

    count += add_established(connector, edid);

    for (usize i = EDID_BLOCK; i < size; i += EDID_BLOCK) {
        if (edid[i] == 2 && block_is_valid(edid + i))
            count += add_cta(connector, edid, edid + i);
    }

    return count;
}
