#include "internal.h"

// What is known about sample formats and rates

struct format {
    cstr name;
    u8 width, physical;             // bits; 0 for compressed formats
    u8 silence[8];                  // of one sample
};

#define F(name, width, physical, ...) [SNDRV_PCM_FORMAT_##name] = { #name, width, physical, { __VA_ARGS__ } }

static const struct format formats[SNDRV_PCM_FORMAT_COUNT] = {
    F(S8, 8, 8), F(U8, 8, 8, 0x80),
    F(S16_LE, 16, 16), F(S16_BE, 16, 16), F(U16_LE, 16, 16, 0, 0x80), F(U16_BE, 16, 16, 0x80),
    F(S24_LE, 24, 32), F(S24_BE, 24, 32), F(U24_LE, 24, 32, 0, 0, 0x80), F(U24_BE, 24, 32, 0, 0x80),
    F(S32_LE, 32, 32), F(S32_BE, 32, 32), F(U32_LE, 32, 32, 0, 0, 0, 0x80), F(U32_BE, 32, 32, 0x80),
    F(FLOAT_LE, 32, 32), F(FLOAT_BE, 32, 32), F(FLOAT64_LE, 64, 64), F(FLOAT64_BE, 64, 64),
    F(IEC958_SUBFRAME_LE, 32, 32), F(IEC958_SUBFRAME_BE, 32, 32), F(MU_LAW, 8, 8, 0x7F), F(A_LAW, 8, 8, 0x55),
    F(IMA_ADPCM, 4, 4), F(MPEG, 0, 0), F(GSM, 0, 0),
    F(S20_LE, 20, 32), F(S20_BE, 20, 32), F(U20_LE, 20, 32, 0, 0, 0x08), F(U20_BE, 20, 32, 0, 0x08),
    F(SPECIAL, 0, 0),
    F(S24_3LE, 24, 24), F(S24_3BE, 24, 24), F(U24_3LE, 24, 24, 0, 0, 0x80), F(U24_3BE, 24, 24, 0x80),
    F(S20_3LE, 20, 24), F(S20_3BE, 20, 24), F(U20_3LE, 20, 24, 0, 0, 0x08), F(U20_3BE, 20, 24, 0x08),
    F(S18_3LE, 18, 24), F(S18_3BE, 18, 24), F(U18_3LE, 18, 24, 0, 0, 0x02), F(U18_3BE, 18, 24, 0x02),
    F(G723_24, 3, 3), F(G723_24_1B, 3, 8), F(G723_40, 5, 5), F(G723_40_1B, 5, 8),
    F(DSD_U8, 8, 8, 0x69), F(DSD_U16_LE, 16, 16, 0x69, 0x69), F(DSD_U32_LE, 32, 32, 0x69, 0x69, 0x69, 0x69),
    F(DSD_U16_BE, 16, 16, 0x69, 0x69), F(DSD_U32_BE, 32, 32, 0x69, 0x69, 0x69, 0x69),
};

static const struct format* find_format(int format) {
    return format >= 0 && format < SNDRV_PCM_FORMAT_COUNT && formats[format].name ? &formats[format] : NULL;
}

int snd_pcm_format_width(int format) {
    const struct format* f = find_format(format);

    return f && f->width ? f->width : -EINVAL;
}

int snd_pcm_format_physical_width(int format) {
    const struct format* f = find_format(format);

    return f && f->physical ? f->physical : -EINVAL;
}

cstr snd_pcm_format_name(int format) {
    const struct format* f = find_format(format);

    return f ? f->name : "Unknown";
}

void snd_pcm_format_set_silence(int format, void* data, usize samples) {
    const struct format* f = find_format(format);

    if (!f || !f->physical) return;

    usize size = f->physical / 8;
    bool same = true;

    for (usize i = 1; i < size; i++)
        same = same && f->silence[i] == f->silence[0];

    // Smaller than a byte: these begin with zeros
    if (!size || same) {
        memset(data, f->silence[0], samples * f->physical / 8);
        return;
    }

    for (usize i = 0; i < samples; i++)
        memcpy((u8*)data + i * size, f->silence, size);
}

static const u32 rates[] = {
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000, 352800, 384000,
};

#define RATES (sizeof(rates) / sizeof(rates[0]))

u32 snd_pcm_rate_to_rate_bit(u32 rate) {
    for (u32 i = 0; i < RATES; i++) {
        if (rates[i] == rate) return 1U << i;
    }

    return SNDRV_PCM_RATE_KNOT;
}

u32 snd_pcm_rate_bit_to_rate(u32 bit) {
    for (u32 i = 0; i < RATES; i++) {
        if (bit == 1U << i) return rates[i];
    }

    return 0;
}
