#include "disp.h"

#include <nucleus/mem/slab.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// Connectors and what is plugged in. Most have two displays for the firmware: DisplayPort, and
// HDMI or DVI (TMDS) for adapters on the same connector.

struct connector {
    u32 index, type;
    u32 dp, tmds;                   // displays, one bit each, or 0
    u32 dp_protocol, tmds_protocol; // for the SOR

    // The monitor
    u32 display;                    // one of the two, or 0
    u8 dpcd[16];                    // registers of a DisplayPort monitor
    u32 lanes, rate;                // the most that both ends can do
    u32 rate_limit;                 // and the cable, as far as it is known; or 0
    bool hdmi;
    u32 max_clock;                  // in kHz, for TMDS

    // While it shows something
    struct nv_head* head;
    u32 shown, sor;                 // its display then
    struct nv_dp_link link;
};

#define EDID_BLOCK      128
#define EDID_MAX_BLOCKS 8

#define I2C_EDID    0x50
#define I2C_SEGMENT 0x30

// Commands on the AUX channel of DisplayPort
#define AUX_I2C_WRITE 0x0
#define AUX_I2C_READ  0x1
#define AUX_I2C_MORE  0x4
#define AUX_WRITE     0x8
#define AUX_READ      0x9
#define AUX_SIZE      16

#define AUX_ACK       0
#define AUX_DEFER     2
#define AUX_I2C_DEFER 8

// Registers of monitors with DisplayPort ("DPCD")
#define DPCD_RATE          1
#define DPCD_LANES         2
#define DPCD_LANES_ENHANCED 0x80
#define DPCD_LANES_ADJUST  0x20
#define DPCD_SPREAD        3
#define DPCD_SPREAD_TPS4   0x80
#define DPCD_DOWNSTREAM    5
#define DPCD_TRAINING      14
#define DPCD_TRAINING_MORE 0x80     // there are better values at DPCD_MORE
#define DPCD_LANE_COUNT    0x101
#define DPCD_LANE_ADJUST   0x20
#define DPCD_SINK_COUNT    0x200
#define DPCD_LANE_STATUS   0x202
#define DPCD_POWER         0x600
#define DPCD_POWER_ON      1
#define DPCD_POWER_OFF     2
#define DPCD_MORE          0x2200

// For DP_CTRL
#define TRAIN_LANES    (1U << 0)
#define TRAIN_RATE     (1U << 1)
#define TRAIN_ENHANCED (1U << 7)
#define TRAIN_ADJUST   (1U << 10)
#define TRAIN_REPEATER (1U << 13)

#define SOR_TMDS_A    1
#define SOR_TMDS_B    2
#define SOR_TMDS_DUAL 5
#define SOR_DP_A      8
#define SOR_DP_B      9

#define INFOFRAME       0x6F0000
#define INFOFRAME_ON    1

#define DVI_MAX_CLOCK  165000
#define HDMI_MAX_CLOCK 340000       // more needs scrambling

// The AUX channel ----------------------------------------------------------------------------------------

// Returns how many bytes there were, up to 16
static int aux_transfer(struct nv* nv, u32 display, u32 command, u32 address, void* data, u32 size) {
    for (u32 tries = 0; tries < 16; tries++) {
        NV0073_CTRL_DP_AUXCH_CTRL_PARAMS params = {
            .displayId = display, .bAddrOnly = !size, .cmd = command, .addr = address, .size = size ? size - 1 : 0,
        };

        if (size && !(command & 1))
            memcpy(params.data, data, size);

        // Monitors do not have to answer
        int error = nv_disp_try_control(nv, NV0073_CTRL_CMD_DP_AUXCH_CTRL, &params, sizeof(params));

        if (error == -EAGAIN) {
            timer_sleep_ms(params.retryTimeMs && params.retryTimeMs < 500 ? params.retryTimeMs : 1);
            continue;
        }

        if (error) return error;

        if (params.replyType == AUX_DEFER || params.replyType == AUX_I2C_DEFER) {
            timer_sleep_ms(1);
            continue;
        }

        if (params.replyType != AUX_ACK) return -EIO;

        u32 done = params.size < size ? params.size : size;

        if (command & 1)
            memcpy(data, params.data, done);

        return done;
    }

    return -ETIMEDOUT;
}

static int dpcd_read(struct nv* nv, u32 display, u32 address, u8* data, u32 size) {
    int count = aux_transfer(nv, display, AUX_READ, address, data, size);

    return count < 0 ? count : (u32)count == size ? 0 : -EIO;
}

static int dpcd_write(struct nv* nv, u32 display, u32 address, u8 value) {
    int count = aux_transfer(nv, display, AUX_WRITE, address, &value, 1);

    return count < 0 ? count : 0;
}

static int read_block(struct nv* nv, u32 display, u8* data, u32 block) {
    u8 segment = block / 2, offset = block % 2 * EDID_BLOCK;
    int error = 0;

    if (segment)
        error = aux_transfer(nv, display, AUX_I2C_WRITE | AUX_I2C_MORE, I2C_SEGMENT, &segment, 1);
    if (error >= 0)
        error = aux_transfer(nv, display, AUX_I2C_WRITE | AUX_I2C_MORE, I2C_EDID, &offset, 1);

    for (u32 done = 0, empty = 0; error >= 0 && done < EDID_BLOCK;) {
        u32 left = EDID_BLOCK - done;

        error = aux_transfer(nv, display, AUX_I2C_READ | AUX_I2C_MORE, I2C_EDID, data + done,
                             left < AUX_SIZE ? left : AUX_SIZE);

        if (!error && ++empty == 8)
            error = -EIO;
        if (error > 0)
            done += error;
    }

    // Only an address: this is the end. It has to be a read like before, and some monitors refuse it anyway.
    aux_transfer(nv, display, AUX_I2C_READ, I2C_EDID, NULL, 0);

    return error < 0 ? error : 0;
}

// EDIDs ----------------------------------------------------------------------------------------------------

static bool is_valid(const u8* block, u32 index) {
    static const u8 magic[] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    u8 sum = 0;

    for (u32 i = 0; i < EDID_BLOCK; i++)
        sum += block[i];

    return !sum && (index || !memcmp(block, magic, sizeof(magic)));
}

static u8* dp_edid(struct nv* nv, u32 display, usize* size) {
    u8* edid = kzalloc(EDID_MAX_BLOCKS * EDID_BLOCK);
    u32 blocks = 1, count = 0;

    while (edid && count < blocks) {
        u8* block = edid + count * EDID_BLOCK;
        bool good = false;

        for (u32 tries = 0; tries < 3 && !good; tries++)
            good = !read_block(nv, display, block, count) && is_valid(block, count);

        if (!good) break;

        if (!count++) {
            blocks += edid[126];

            if (blocks > EDID_MAX_BLOCKS)
                blocks = EDID_MAX_BLOCKS;
        }
    }

    *size = count * EDID_BLOCK;

    if (count) return edid;

    kfree(edid);

    return NULL;
}

static u8* tmds_edid(struct nv* nv, u32 display, usize* size) {
    NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS* params = kzalloc(sizeof(*params));
    u8* edid = NULL;

    if (!params) return NULL;

    params->displayId = display;

    if (!nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_GET_EDID_V2, params, sizeof(*params)) &&
        params->bufferSize >= EDID_BLOCK && params->bufferSize <= sizeof(params->edidBuffer) &&
        is_valid(params->edidBuffer, 0))
        edid = kmalloc(params->bufferSize);

    if (edid) {
        *size = params->bufferSize;
        memcpy(edid, params->edidBuffer, *size);
    }

    kfree(params);

    return edid;
}

// HDMI monitors have a block of data that begins with the number of HDMI, 00-0C-03
static void read_hdmi(struct connector* connector, const u8* edid, usize size) {
    connector->hdmi = false;
    connector->max_clock = connector->tmds_protocol == SOR_TMDS_DUAL ? 2 * DVI_MAX_CLOCK : DVI_MAX_CLOCK;

    for (usize at = EDID_BLOCK; at + EDID_BLOCK <= size; at += EDID_BLOCK) {
        const u8* block = edid + at;

        if (block[0] != 2 || block[2] < 4 || block[2] > EDID_BLOCK - 1) continue;

        for (u32 i = 4; i < block[2]; i += 1 + (block[i] & 0x1F)) {
            const u8* data = block + i;
            u32 length = data[0] & 0x1F;

            if (data[0] >> 5 != 3 || length < 5 || i + length >= block[2]) continue;
            if (data[1] != 0x03 || data[2] != 0x0C || data[3]) continue;

            connector->hdmi = true;
            connector->max_clock = length >= 7 && data[7] ? data[7] * 5000U : DVI_MAX_CLOCK;

            if (connector->max_clock > HDMI_MAX_CLOCK)
                connector->max_clock = HDMI_MAX_CLOCK;
        }
    }
}

// Links of DisplayPort --------------------------------------------------------------------------------------

static int read_dpcd(struct nv* nv, struct connector* connector) {
    u8* dpcd = connector->dpcd;
    int error = dpcd_read(nv, connector->dp, 0, dpcd, sizeof(connector->dpcd));

    if (error) return error;

    u8 more[sizeof(connector->dpcd)];

    if (dpcd[DPCD_TRAINING] & DPCD_TRAINING_MORE && !dpcd_read(nv, connector->dp, DPCD_MORE, more, sizeof(more)) &&
        more[0] >= dpcd[0])
        memcpy(dpcd, more, sizeof(more));

    connector->lanes = dpcd[DPCD_LANES] & 0x1F;
    connector->rate = dpcd[DPCD_RATE];

    if (connector->lanes > 4)
        connector->lanes = 4;
    if (connector->rate > nv->disp->link_rate)
        connector->rate = nv->disp->link_rate;
    if (connector->rate_limit && connector->rate > connector->rate_limit)
        connector->rate = connector->rate_limit;

    // An adapter without a monitor
    u8 count;

    if (dpcd[0] >= 0x11 && dpcd[DPCD_DOWNSTREAM] & 1 && !dpcd_read(nv, connector->dp, DPCD_SINK_COUNT, &count, 1) &&
        !(count & 0x3F) && !(count & 0x80))
        return -ENODEV;

    return connector->lanes && connector->rate >= 6 ? 0 : -EIO;
}

static int dp_control(struct nv* nv, u32 display, u32 command, u32 data) {
    for (u32 tries = 0;; tries++) {
        NV0073_CTRL_DP_CTRL_PARAMS params = { .displayId = display, .cmd = command, .data = data };
        int error = nv_disp_control(nv, NV0073_CTRL_CMD_DP_CTRL, &params, sizeof(params));

        if (error != -EAGAIN || !params.retryTimeMs || tries == 3) return error ? error : params.err ? -EIO : 0;

        timer_sleep_ms(params.retryTimeMs < 1000 ? params.retryTimeMs : 1000);
    }
}

static int train(struct nv* nv, const struct connector* connector, u32 lanes, u32 rate) {
    const u8* dpcd = connector->dpcd;
    u32 command = TRAIN_LANES | TRAIN_RATE | TRAIN_REPEATER;
    bool adjust = dpcd[DPCD_LANES] & DPCD_LANES_ADJUST && !(dpcd[DPCD_SPREAD] & DPCD_SPREAD_TPS4);

    if (dpcd[DPCD_LANES] & DPCD_LANES_ENHANCED)
        command |= TRAIN_ENHANCED;
    if (adjust)
        command |= TRAIN_ADJUST;

    int error = dp_control(nv, connector->shown, command, lanes | rate << 8);
    u8 value;

    // The monitor may ask for changes afterwards, but it was good enough already
    if (!error && adjust && !dpcd_read(nv, connector->shown, DPCD_LANE_COUNT, &value, 1))
        dpcd_write(nv, connector->shown, DPCD_LANE_COUNT, value & ~DPCD_LANE_ADJUST);

    return error;
}

static bool link_fits(u32 lanes, u32 rate, u32 clock) {
    // 24 bits for each pixel, and 8 of 10 bits on the link are data
    return (u64)clock * 3 < (u64)rate * 27000 * lanes;
}

static int start_link(struct nv* nv, struct connector* connector, const struct drm_mode_modeinfo* mode,
                      struct nv_dp_stream* stream) {
    static const u8 rates[] = { 30, 20, 10, 6 };
    u32 slowest = 0;                // of those that have failed
    bool failed = false;

    dpcd_write(nv, connector->shown, DPCD_POWER, DPCD_POWER_ON);
    timer_sleep_ms(2);

    for (u32 lanes = connector->lanes; lanes; lanes /= 2) {
        for (u32 i = 0; i < sizeof(rates); i++) {
            struct nv_dp_link link = {
                .lanes = lanes, .rate = rates[i], .enhanced = connector->dpcd[DPCD_LANES] & DPCD_LANES_ENHANCED,
                .more_watermark = nv->disp->more_watermark,
            };

            if (link.rate > connector->rate || !nv_dp_stream(&link, mode, stream)) continue;

            if (train(nv, connector, link.lanes, link.rate)) {
                slowest = i;
                failed = true;
                continue;
            }

            connector->link = link;

            return 0;
        }
    }

    nv_err(nv, "no link to the monitor is fast enough for this mode\n");

    // The modes that need such a link are taken off the list, and the console looks for another
    if (failed && slowest + 1 < sizeof(rates)) {
        connector->rate_limit = rates[slowest + 1];
        nv->monitors_changed = true;
    }

    return -EIO;
}

static bool link_is_good(struct nv* nv, const struct connector* connector) {
    u8 status[3];

    if (dpcd_read(nv, connector->shown, DPCD_LANE_STATUS, status, sizeof(status))) return false;

    for (u32 lane = 0; lane < connector->link.lanes; lane++) {
        if ((status[lane / 2] >> lane % 2 * 4 & 7) != 7) return false;
    }

    return status[2] & 1;
}

void nv_dp_off(struct nv* nv, u32 display) {
    NV0073_CTRL_SPECIFIC_OR_GET_INFO_PARAMS info = { .displayId = display };

    if (nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO, &info, sizeof(info)) ||
        (info.protocol != SOR_DP_A && info.protocol != SOR_DP_B))
        return;

    dp_control(nv, display, TRAIN_LANES | TRAIN_RATE | TRAIN_REPEATER, 6U << 8);
}

// HDMI -------------------------------------------------------------------------------------------------------

static void send_infoframe(struct nv* nv, u32 head) {
    // RGB with all values, for a picture that is shown as a whole
    u8 frame[17] = { 0x82, 2, 13, 0, 0x12, 0x08 };
    u32 at = INFOFRAME + head * 0x400;
    u8 sum = 0;

    for (u32 i = 0; i < sizeof(frame); i++)
        sum += frame[i];

    frame[3] = -sum;
    nv_mask(nv, at, INFOFRAME_ON, 0);
    nv_wr32(nv, at + 0x08, frame[0] | frame[1] << 8 | frame[2] << 16);
    nv_wr32(nv, at + 0x0C, frame[3] | frame[4] << 8 | frame[5] << 16 | (u32)frame[6] << 24);
    nv_wr32(nv, at + 0x10, 0);
    nv_wr32(nv, at + 0x14, 0);
    nv_wr32(nv, at + 0x18, 0);
    nv_mask(nv, at, INFOFRAME_ON, INFOFRAME_ON);
}

static int start_hdmi(struct nv* nv, const struct connector* connector) {
    NV0073_CTRL_SPECIFIC_SET_HDMI_SINK_CAPS_PARAMS caps = { .displayId = connector->shown };
    NV0073_CTRL_SPECIFIC_SET_HDMI_ENABLE_PARAMS enable = { .displayId = connector->shown, .enable = 1 };
    int error = nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_SET_HDMI_SINK_CAPS, &caps, sizeof(caps));

    return error ? error : nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_SET_HDMI_ENABLE, &enable, sizeof(enable));
}

// Showing something --------------------------------------------------------------------------------------------

static struct nv_head* find_head(struct nv_disp* disp) {
    for (u32 i = 0; i < disp->num_heads; i++) {
        if (!disp->heads[i].used) return &disp->heads[i];
    }

    return NULL;
}

static int assign_sor(struct nv* nv, struct connector* connector) {
    NV0073_CTRL_DFP_ASSIGN_SOR_PARAMS params = { .displayId = connector->shown, .sorExcludeMask = nv->disp->sors };
    int error = nv_disp_control(nv, NV0073_CTRL_CMD_DFP_ASSIGN_SOR, &params, sizeof(params));

    if (error) return error;

    for (u32 i = 0; i < NV_MAX_SORS; i++) {
        if (!(params.sorAssignListWithTag[i].displayMask & connector->shown)) continue;

        connector->sor = i;

        return 0;
    }

    nv_err(nv, "there is no output for the connector\n");

    return -EBUSY;
}

static void release(struct nv* nv, struct connector* connector) {
    if (connector->shown == connector->dp)
        dp_control(nv, connector->shown, TRAIN_LANES | TRAIN_RATE | TRAIN_REPEATER, connector->link.rate << 8);

    nv->disp->sors &= ~(1U << connector->sor);
    connector->head->used = false;
    connector->head = NULL;
}

static int show(struct nv* nv, struct shadow_output* output, struct nv_mode* mode) {
    struct connector* connector = output->priv;
    struct nv_dp_stream stream;
    int error;

    if (connector->shown == connector->dp) {
        if ((error = start_link(nv, connector, mode->info, &stream))) return error;

        NV0073_CTRL_CMD_DP_CONFIG_STREAM_PARAMS params = {
            .head = connector->head->index, .sorIndex = mode->sor, .dpLink = mode->protocol == SOR_DP_B,
            .bEnableOverride = 1, .hBlankSym = stream.h_symbols, .vBlankSym = stream.v_symbols,
            .SST = {
                .bEnhancedFraming = connector->link.enhanced, .tuSize = 64, .waterMark = stream.watermark,
            },
        };

        error = nv_disp_control(nv, NV0073_CTRL_CMD_DP_CONFIG_STREAM, &params, sizeof(params));

        if (error) return error;
    } else if (connector->hdmi) {
        if ((error = start_hdmi(nv, connector))) return error;

        send_infoframe(nv, connector->head->index);
    } else {
        nv_mask(nv, INFOFRAME + connector->head->index * 0x400, INFOFRAME_ON, 0);
    }

    memset(output->screen, 0, (usize)output->pitch * mode->info->vdisplay);

    return nv_head_enable(nv, connector->head, mode);
}

bool nv_mode_valid(struct shadow_output* output, const struct drm_mode_modeinfo* mode) {
    const struct connector* connector = output->priv;
    u64 pitch = nv_align(mode->hdisplay * 4, NV_PITCH_ALIGN);

    if (mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN) || pitch * mode->vdisplay > NV_SCREEN_SIZE ||
        mode->hdisplay <= 60 || mode->hsync_end <= mode->hsync_start || mode->vsync_end <= mode->vsync_start ||
        mode->htotal <= mode->hsync_end || mode->vtotal <= mode->vsync_end || mode->htotal > 0x7FFF ||
        mode->vtotal > 0x7FFF || !mode->clock)
        return false;

    if (connector->display && connector->display == connector->dp) {
        struct nv_dp_link link = {
            .lanes = connector->lanes, .rate = connector->rate, .enhanced = true, .more_watermark = true,
        };
        struct nv_dp_stream stream;

        return link_fits(link.lanes, link.rate, mode->clock) && nv_dp_stream(&link, mode, &stream);
    }

    return mode->clock <= (connector->max_clock ? connector->max_clock : DVI_MAX_CLOCK);
}

int nv_set_mode(struct shadow_output* output, const struct drm_mode_modeinfo* info) {
    struct nv* nv = to_nv(output->card);
    struct nv_disp* disp = nv->disp;
    struct connector* connector = output->priv;
    struct nv_mode mode = { .info = info, .pitch = nv_align(info->hdisplay * 4, NV_PITCH_ALIGN) };
    int error = -EBUSY;

    mutex_lock(&disp->lock);

    // Without a monitor there is a picture as well, for the time that it is switched off
    connector->shown = connector->display ? connector->display : connector->dp ? connector->dp : connector->tmds;
    connector->head = nv->running ? find_head(disp) : NULL;

    if (connector->head && !(error = assign_sor(nv, connector))) {
        connector->head->used = true;
        disp->sors |= 1U << connector->sor;
        output->screen = connector->head->screen;
        output->pitch = mode.pitch;
        mode.sor = connector->sor;
        mode.display = connector->shown;

        mode.protocol = connector->shown == connector->dp ? connector->dp_protocol : connector->tmds_protocol;

        if (mode.protocol == SOR_TMDS_DUAL && (connector->hdmi || info->clock < DVI_MAX_CLOCK))
            mode.protocol = SOR_TMDS_A;

        error = show(nv, output, &mode);

        if (error)
            release(nv, connector);
    } else {
        connector->head = NULL;
    }

    mutex_unlock(&disp->lock);

    return error;
}

void nv_disable(struct shadow_output* output) {
    struct nv* nv = to_nv(output->card);
    struct connector* connector = output->priv;

    mutex_lock(&nv->disp->lock);

    if (connector->head) {
        if (nv->running) {
            if (connector->shown == connector->dp)
                dpcd_write(nv, connector->shown, DPCD_POWER, DPCD_POWER_OFF);

            nv_head_disable(nv, connector->head, connector->sor);
        }

        release(nv, connector);
    }

    output->screen = NULL;
    mutex_unlock(&nv->disp->lock);
}

// Pictures of programs -----------------------------------------------------------------------------------------

static struct nv_head* head_of(struct shadow_output* output) {
    struct connector* connector = output->priv;

    return connector ? connector->head : NULL;
}

void nv_scan_out(struct shadow_output* output, const struct drm_framebuffer* fb, u32 x, u32 y) {
    struct nv* nv = to_nv(output->card);
    struct nv_head* head = head_of(output);
    struct nv_surface surface;

    mutex_lock(&nv->disp->lock);

    if (head && nv->running && (!fb || nv_fb_surface(fb, &surface) > 0))
        nv_head_flip(nv, head, fb ? &surface : NULL, x, y);

    mutex_unlock(&nv->disp->lock);
}

void nv_panic(struct shadow_output* output) {
    struct nv* nv = to_nv(output->card);
    struct nv_head* head = head_of(output);

    // If somebody has the lock, then for ever
    if (head && nv->running && !nv->disp->lock.owner)
        nv_head_flip(nv, head, NULL, 0, 0);
}

i64 nv_vblank_time(struct shadow_output* output) {
    struct nv_head* head = head_of(output);

    return head ? nv_head_vblank_time(to_nv(output->card), head) : 0;
}

bool nv_flip_done(struct shadow_output* output) {
    struct nv_head* head = head_of(output);

    return !head || nv_head_flip_done(head);
}

void nv_set_cursor(struct shadow_output* output, const struct drm_framebuffer* fb) {
    struct nv* nv = to_nv(output->card);
    struct nv_head* head = head_of(output);

    mutex_lock(&nv->disp->lock);

    if (head && nv->running)
        nv_head_cursor(nv, head, fb ? (u8*)fb->obj[0]->vaddr + fb->offsets[0] : NULL, fb ? fb->width : 0);

    mutex_unlock(&nv->disp->lock);
}

void nv_move_cursor(struct shadow_output* output, int x, int y) {
    struct nv* nv = to_nv(output->card);
    struct nv_head* head = head_of(output);

    mutex_lock(&nv->disp->lock);

    if (head && nv->running)
        nv_head_cursor_at(nv, head, x, y);

    mutex_unlock(&nv->disp->lock);
}

// Finding monitors --------------------------------------------------------------------------------------------

static bool is_connected(struct nv* nv, u32 display) {
    NV0073_CTRL_SYSTEM_GET_CONNECT_STATE_PARAMS params = { .displayMask = display };

    return display && !nv_disp_control(nv, NV0073_CTRL_CMD_SYSTEM_GET_CONNECT_STATE, &params, sizeof(params)) &&
           params.displayMask & display;
}

static void detect_locked(struct nv* nv, struct shadow_output* output) {
    struct connector* connector = output->priv;

    connector->display = 0;

    if (is_connected(nv, connector->dp) && !read_dpcd(nv, connector)) {
        connector->display = connector->dp;
        output->edid = dp_edid(nv, connector->dp, &output->edid_size);
    } else if (is_connected(nv, connector->tmds)) {
        connector->display = connector->tmds;
        output->edid = tmds_edid(nv, connector->tmds, &output->edid_size);
        read_hdmi(connector, output->edid, output->edid ? output->edid_size : 0);
    }

    if (!connector->display)
        connector->rate_limit = 0;

    output->disconnected = !connector->display;
}

void nv_detect(struct shadow_output* output) {
    struct nv* nv = to_nv(output->card);

    mutex_lock(&nv->disp->lock);

    if (nv->running) {
        kfree(output->edid);
        output->edid = NULL;
        output->edid_size = 0;
        detect_locked(nv, output);
    }

    mutex_unlock(&nv->disp->lock);
}

void nv_outputs_check(struct nv* nv) {
    mutex_lock(&nv->disp->lock);

    for (u32 i = 0; i < nv->shadow.num_outputs; i++) {
        struct connector* connector = nv->shadow.outputs[i]->priv;

        if (!connector->head || !connector->display || connector->shown != connector->dp ||
            connector->display != connector->dp || link_is_good(nv, connector))
            continue;

        dpcd_write(nv, connector->shown, DPCD_POWER, DPCD_POWER_ON);
        timer_sleep_ms(2);

        if (train(nv, connector, connector->link.lanes, connector->link.rate))
            nv_err(nv, "%s: the link is lost\n", nv->shadow.outputs[i]->connector.name);
    }

    mutex_unlock(&nv->disp->lock);
}

// Setting up ---------------------------------------------------------------------------------------------------

static u32 connector_type(u32 type) {
    switch (type) {
    case 0x30: return DRM_MODE_CONNECTOR_DVII;
    case 0x31: return DRM_MODE_CONNECTOR_DVID;
    case 0x46: case 0x48: case 0x64: case 0x65: case 0x71: return DRM_MODE_CONNECTOR_DisplayPort;
    case 0x47: return DRM_MODE_CONNECTOR_eDP;
    case 0x61: case 0x60: case 0x63: return DRM_MODE_CONNECTOR_HDMIA;
    default:   return DRM_MODE_CONNECTOR_Unknown;
    }
}

static struct connector* find_connector(struct nv* nv, u32 index, u32 type) {
    for (u32 i = 0; i < nv->shadow.num_outputs; i++) {
        struct connector* connector = nv->shadow.outputs[i]->priv;

        if (connector->index == index) return connector;
    }

    struct connector* connector = kzalloc(sizeof(*connector));

    if (!connector) return NULL;

    struct shadow_output* output = shadow_add_output(&nv->shadow, connector_type(type), DRM_MODE_ENCODER_TMDS);

    if (!output) {
        // One that is there but not complete goes together with the card
        kfree(connector);
        return NULL;
    }

    connector->index = index;
    connector->type = type;
    output->priv = connector;
    output->disconnected = true;

    return connector;
}

static int add_display(struct nv* nv, u32 display) {
    NV0073_CTRL_SPECIFIC_OR_GET_INFO_PARAMS info = { .displayId = display };
    NV0073_CTRL_SPECIFIC_GET_CONNECTOR_DATA_PARAMS data = { .displayId = display };
    int error = nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO, &info, sizeof(info));

    if (!error && info.type != NV0073_CTRL_SPECIFIC_OR_TYPE_SOR) return 0;

    if (!error)
        error = nv_disp_control(nv, NV0073_CTRL_CMD_SPECIFIC_GET_CONNECTOR_DATA, &data, sizeof(data));
    if (error) return error;

    struct connector* connector = find_connector(nv, data.data[0].index, data.data[0].type);

    if (!connector) return -ENOMEM;

    if (info.protocol == SOR_DP_A || info.protocol == SOR_DP_B) {
        connector->dp = display;
        connector->dp_protocol = info.protocol;
    } else {
        connector->tmds = display;
        connector->tmds_protocol = info.protocol;
    }

    return 0;
}

int nv_outputs_init(struct nv* nv) {
    static const u8 rates[] = { 0, 6, 10, 20, 30 };
    NV0073_CTRL_CMD_DP_GET_CAPS_PARAMS caps = { .sorIndex = ~0U };
    int error = nv_disp_control(nv, NV0073_CTRL_CMD_DP_GET_CAPS, &caps, sizeof(caps));

    if (error) return error;

    nv->disp->link_rate = (caps.maxLinkRate & 7) < sizeof(rates) ? rates[caps.maxLinkRate & 7] : 30;
    nv->disp->more_watermark = caps.bHasIncreasedWatermarkLimits;

    for (u32 rest = nv->disp->supported; !error && rest; rest &= rest - 1)
        error = add_display(nv, rest & -rest);

    return error ? error : nv->shadow.num_outputs ? 0 : -ENODEV;
}
