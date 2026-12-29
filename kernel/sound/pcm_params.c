#include "internal.h"

// The parameters of a stream depend on each other: the size of the buffer in bytes, in
// frames and in microseconds, the rate, the number of channels and so on. A program gives
// a range for each, and gets back what is possible. Each rule makes the range of one
// parameter smaller, and all rules are applied until nothing changes any more.

#define PARAM(name) SNDRV_PCM_HW_PARAM_##name

static bool is_mask(int var) {
    return var >= SNDRV_PCM_HW_PARAM_FIRST_MASK && var <= SNDRV_PCM_HW_PARAM_LAST_MASK;
}

static bool is_interval(int var) {
    return var >= SNDRV_PCM_HW_PARAM_FIRST_INTERVAL && var <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL;
}

// Sets -------------------------------------------------------------------------------------

static bool mask_empty(const struct snd_mask* mask) {
    for (u32 i = 0; i < SNDRV_MASK_MAX / 32; i++) {
        if (mask->bits[i]) return false;
    }

    return true;
}

static bool mask_test(const struct snd_mask* mask, u32 value) {
    return mask->bits[value / 32] >> value % 32 & 1;
}

static u32 mask_first(const struct snd_mask* mask) {
    u32 value = 0;

    while (value < SNDRV_MASK_MAX - 1 && !mask_test(mask, value))
        value++;

    return value;
}

static int mask_refine(struct snd_mask* mask, const struct snd_mask* other) {
    int changed = 0;

    for (u32 i = 0; i < SNDRV_MASK_MAX / 32; i++) {
        u32 bits = mask->bits[i] & other->bits[i];

        changed |= bits != mask->bits[i];
        mask->bits[i] = bits;
    }

    return mask_empty(mask) ? -EINVAL : changed;
}

u32 params_format(struct snd_pcm_hw_params* params) {
    return mask_first(hw_param_mask(params, PARAM(FORMAT)));
}

// Ranges -----------------------------------------------------------------------------------

static bool interval_empty(const struct snd_interval* i) {
    return i->empty || i->min > i->max || (i->min == i->max && (i->openmin || i->openmax));
}

static bool interval_single(const struct snd_interval* i) {
    return i->min == i->max || (i->min + 1 == i->max && (i->openmin || i->openmax));
}

int snd_interval_refine(struct snd_interval* i, const struct snd_interval* other) {
    int changed = 0;

    if (interval_empty(i)) return -EINVAL;

    if (i->min < other->min) {
        i->min = other->min;
        i->openmin = other->openmin;
        changed = 1;
    } else if (i->min == other->min && !i->openmin && other->openmin) {
        i->openmin = 1;
        changed = 1;
    }

    if (i->max > other->max) {
        i->max = other->max;
        i->openmax = other->openmax;
        changed = 1;
    } else if (i->max == other->max && !i->openmax && other->openmax) {
        i->openmax = 1;
        changed = 1;
    }

    if (!i->integer && other->integer) {
        i->integer = 1;
        changed = 1;
    }

    if (i->integer) {
        if (i->openmin) {
            i->min++;
            i->openmin = 0;
        }

        if (i->openmax) {
            i->max--;
            i->openmax = 0;
        }
    } else if (!i->openmin && !i->openmax && i->min == i->max) {
        i->integer = 1;
    }

    if (interval_empty(i)) {
        i->empty = 1;
        return -EINVAL;
    }

    return changed;
}

static u32 divide(u64 value, u64 by, u32* rest) {
    if (!by) {
        *rest = 0;
        return UINT32_MAX;
    }

    u64 result = value / by;

    *rest = result > UINT32_MAX ? 0 : value % by != 0;

    return result > UINT32_MAX ? UINT32_MAX : result;
}

// out = a * b * k1 / (c * k2), where a missing factor is NULL. Rounds outwards.
static void interval_compute(const struct snd_interval* a, const struct snd_interval* b, u32 k1,
                             const struct snd_interval* c, u32 k2, struct snd_interval* out) {
    static const struct snd_interval one = { .min = 1, .max = 1, .integer = 1 };
    u32 rest;

    b = b ? b : &one;
    c = c ? c : &one;

    if (a->empty || b->empty || c->empty) {
        *out = (struct snd_interval) { .empty = 1 };
        return;
    }

    // The products fit, because only one of b and k1 is ever used
    out->empty = 0;
    out->min = divide((u64)a->min * b->min * k1, (u64)c->max * k2, &rest);
    out->openmin = rest || a->openmin || b->openmin || c->openmax;
    out->max = divide((u64)a->max * b->max * k1, (u64)c->min * k2, &rest);
    out->openmax = 0;

    if (rest) {
        out->max++;
        out->openmax = 1;
    } else if (out->max != UINT32_MAX) {
        out->openmax = a->openmax || b->openmax || c->openmin;
    }

    // Only a product is certainly an integer
    out->integer = c == &one && k2 == 1 && k1 == 1 && a->integer && b->integer;
}

// Rules ------------------------------------------------------------------------------------

int snd_pcm_hw_rule_add(struct snd_pcm_runtime* runtime, int var, snd_pcm_hw_rule_func_t func,
                        const void* private_data, int dep1, int dep2, int dep3) {
    struct snd_pcm_hw_constraints* constraints = &runtime->hw_constraints;

    if (constraints->rules_num == SND_PCM_MAX_RULES) return -ENOMEM;

    constraints->rules[constraints->rules_num++] = (struct snd_pcm_hw_rule) {
        .var = var, .deps = { dep1, dep2, dep3, -1 }, .func = func, .private_data = private_data,
    };

    return 0;
}

struct ratio {
    int var, a, b, c;               // var = a * b * k1 / (c * k2), and -1 for those that are missing
    u32 k1, k2;
};

static int rule_ratio(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    const struct ratio* r = rule->private_data;
    struct snd_interval result;

    interval_compute(hw_param_interval(params, r->a), r->b >= 0 ? hw_param_interval(params, r->b) : NULL, r->k1,
                     r->c >= 0 ? hw_param_interval(params, r->c) : NULL, r->k2, &result);

    return result.empty ? -EINVAL : snd_interval_refine(hw_param_interval(params, r->var), &result);
}

#define SECOND 1000000      // in us

static const struct ratio ratios[] = {
    { PARAM(SAMPLE_BITS),  PARAM(FRAME_BITS),   -1,                PARAM(CHANNELS),    1, 1 },
    { PARAM(FRAME_BITS),   PARAM(SAMPLE_BITS),  PARAM(CHANNELS),   -1,                 1, 1 },
    { PARAM(FRAME_BITS),   PARAM(PERIOD_BYTES), -1,                PARAM(PERIOD_SIZE), 8, 1 },
    { PARAM(FRAME_BITS),   PARAM(BUFFER_BYTES), -1,                PARAM(BUFFER_SIZE), 8, 1 },
    { PARAM(CHANNELS),     PARAM(FRAME_BITS),   -1,                PARAM(SAMPLE_BITS), 1, 1 },
    { PARAM(RATE),         PARAM(PERIOD_SIZE),  -1,                PARAM(PERIOD_TIME), SECOND, 1 },
    { PARAM(RATE),         PARAM(BUFFER_SIZE),  -1,                PARAM(BUFFER_TIME), SECOND, 1 },
    { PARAM(PERIODS),      PARAM(BUFFER_SIZE),  -1,                PARAM(PERIOD_SIZE), 1, 1 },
    { PARAM(PERIOD_SIZE),  PARAM(BUFFER_SIZE),  -1,                PARAM(PERIODS),     1, 1 },
    { PARAM(PERIOD_SIZE),  PARAM(PERIOD_BYTES), -1,                PARAM(FRAME_BITS),  8, 1 },
    { PARAM(PERIOD_SIZE),  PARAM(PERIOD_TIME),  PARAM(RATE),       -1,                 1, SECOND },
    { PARAM(BUFFER_SIZE),  PARAM(PERIOD_SIZE),  PARAM(PERIODS),    -1,                 1, 1 },
    { PARAM(BUFFER_SIZE),  PARAM(BUFFER_BYTES), -1,                PARAM(FRAME_BITS),  8, 1 },
    { PARAM(BUFFER_SIZE),  PARAM(BUFFER_TIME),  PARAM(RATE),       -1,                 1, SECOND },
    { PARAM(PERIOD_BYTES), PARAM(PERIOD_SIZE),  PARAM(FRAME_BITS), -1,                 1, 8 },
    { PARAM(BUFFER_BYTES), PARAM(BUFFER_SIZE),  PARAM(FRAME_BITS), -1,                 1, 8 },
    { PARAM(PERIOD_TIME),  PARAM(PERIOD_SIZE),  -1,                PARAM(RATE),        SECOND, 1 },
    { PARAM(BUFFER_TIME),  PARAM(BUFFER_SIZE),  -1,                PARAM(RATE),        SECOND, 1 },
};

// Formats that have the right size, and the other way round
static int rule_format(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    (void)rule;

    const struct snd_interval* bits = hw_param_interval(params, PARAM(SAMPLE_BITS));
    struct snd_mask* mask = hw_param_mask(params, PARAM(FORMAT));
    struct snd_mask possible = { 0 };

    for (u32 i = 0; i < SNDRV_PCM_FORMAT_COUNT; i++) {
        int width = snd_pcm_format_physical_width(i);

        if (mask_test(mask, i) && width > 0 && (u32)width >= bits->min && (u32)width <= bits->max)
            possible.bits[i / 32] |= 1U << i % 32;
    }

    return mask_refine(mask, &possible);
}

static int rule_sample_bits(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    (void)rule;

    const struct snd_mask* mask = hw_param_mask(params, PARAM(FORMAT));
    struct snd_interval possible = { .min = UINT32_MAX, .max = 0, .integer = 1 };

    for (u32 i = 0; i < SNDRV_PCM_FORMAT_COUNT; i++) {
        int width = snd_pcm_format_physical_width(i);

        if (!mask_test(mask, i) || width <= 0) continue;

        if ((u32)width < possible.min)
            possible.min = width;
        if ((u32)width > possible.max)
            possible.max = width;
    }

    return snd_interval_refine(hw_param_interval(params, PARAM(SAMPLE_BITS)), &possible);
}

// Leaves the part between the first and the last value of a list that is in the range
static int refine_list(struct snd_interval* i, u32 count, u32 (*value)(const void* data, u32 index), const void* data) {
    struct snd_interval found = { .min = UINT32_MAX, .max = 0 };

    for (u32 k = 0; k < count; k++) {
        u32 v = value(data, k);

        if (!v || v < i->min || v > i->max || (v == i->min && i->openmin) || (v == i->max && i->openmax)) continue;

        if (v < found.min)
            found.min = v;
        if (v > found.max)
            found.max = v;
    }

    if (found.min > found.max) {
        i->empty = 1;
        return -EINVAL;
    }

    return snd_interval_refine(i, &found);
}

static u32 rate_value(const void* data, u32 index) {
    return snd_pcm_rate_bit_to_rate(*(const u32*)data & 1U << index);
}

static int rule_rate(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    return refine_list(hw_param_interval(params, rule->var), 32, rate_value, rule->private_data);
}

static u32 list_value(const void* data, u32 index) {
    return ((const struct snd_pcm_hw_constraint_list*)data)->list[index];
}

static int rule_list(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    const struct snd_pcm_hw_constraint_list* list = rule->private_data;

    return refine_list(hw_param_interval(params, rule->var), list->count, list_value, list);
}

int snd_pcm_hw_constraint_list(struct snd_pcm_runtime* runtime, int var, const struct snd_pcm_hw_constraint_list* list) {
    return snd_pcm_hw_rule_add(runtime, var, rule_list, list, var, -1, -1);
}

static u32 pow2_value(const void* data, u32 index) {
    (void)data;

    return 1U << index;
}

static int rule_pow2(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    return refine_list(hw_param_interval(params, rule->var), 32, pow2_value, NULL);
}

int snd_pcm_hw_constraint_pow2(struct snd_pcm_runtime* runtime, int var) {
    return snd_pcm_hw_rule_add(runtime, var, rule_pow2, NULL, var, -1, -1);
}

static int rule_step(struct snd_pcm_hw_params* params, struct snd_pcm_hw_rule* rule) {
    struct snd_interval* i = hw_param_interval(params, rule->var);
    u32 step = (unsigned long)rule->private_data;
    u64 low = ((u64)i->min + i->openmin + step - 1) / step * step;
    u32 high = i->max - (i->openmax && i->max);
    struct snd_interval range = { .min = low, .max = high - high % step };

    if (low > UINT32_MAX || range.min > range.max) {
        i->empty = 1;
        return -EINVAL;
    }

    return snd_interval_refine(i, &range);
}

int snd_pcm_hw_constraint_step(struct snd_pcm_runtime* runtime, int var, unsigned long step) {
    return step ? snd_pcm_hw_rule_add(runtime, var, rule_step, (void*)step, var, -1, -1) : -EINVAL;
}

int snd_pcm_hw_constraint_minmax(struct snd_pcm_runtime* runtime, int var, u32 min, u32 max) {
    struct snd_interval range = { .min = min, .max = max };

    return snd_interval_refine(&runtime->hw_constraints.intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], &range);
}

int snd_pcm_hw_constraint_integer(struct snd_pcm_runtime* runtime, int var) {
    struct snd_interval range = { .max = UINT32_MAX, .integer = 1 };

    return snd_interval_refine(&runtime->hw_constraints.intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], &range);
}

// Before the driver opens the stream, which can add more
int snd_pcm_hw_constraints_init(struct snd_pcm_runtime* runtime) {
    struct snd_pcm_hw_constraints* constraints = &runtime->hw_constraints;
    static const int integers[] = { PARAM(CHANNELS), PARAM(BUFFER_SIZE), PARAM(BUFFER_BYTES), PARAM(SAMPLE_BITS),
                                    PARAM(FRAME_BITS), PARAM(PERIOD_SIZE) };

    memset(constraints->masks, 0xFF, sizeof(constraints->masks));

    for (int var = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; var <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; var++)
        constraints->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = UINT32_MAX;

    for (usize i = 0; i < sizeof(integers) / sizeof(integers[0]); i++)
        snd_pcm_hw_constraint_integer(runtime, integers[i]);

    int error = snd_pcm_hw_rule_add(runtime, PARAM(FORMAT), rule_format, NULL, PARAM(SAMPLE_BITS), -1, -1);

    if (!error)
        error = snd_pcm_hw_rule_add(runtime, PARAM(SAMPLE_BITS), rule_sample_bits, NULL, PARAM(FORMAT),
                                    PARAM(SAMPLE_BITS), -1);

    for (usize i = 0; !error && i < sizeof(ratios) / sizeof(ratios[0]); i++) {
        const struct ratio* r = &ratios[i];

        error = snd_pcm_hw_rule_add(runtime, r->var, rule_ratio, r, r->a, r->b >= 0 ? r->b : r->c, -1);
    }

    return error;
}

// And afterwards, with what the hardware can do
int snd_pcm_hw_constraints_complete(struct snd_pcm_runtime* runtime) {
    struct snd_pcm_hw_constraints* constraints = &runtime->hw_constraints;
    const struct snd_pcm_hardware* hw = &runtime->hw;
    struct snd_mask access = { 0 };
    struct snd_mask format = { { hw->formats, hw->formats >> 32 } };
    struct snd_mask subformat = { { 1 } };

    if (hw->info & SNDRV_PCM_INFO_INTERLEAVED)
        access.bits[0] |= 1U << SNDRV_PCM_ACCESS_RW_INTERLEAVED |
                          (hw->info & SNDRV_PCM_INFO_MMAP ? 1U << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED : 0);
    if (hw->info & SNDRV_PCM_INFO_NONINTERLEAVED)
        access.bits[0] |= 1U << SNDRV_PCM_ACCESS_RW_NONINTERLEAVED |
                          (hw->info & SNDRV_PCM_INFO_MMAP ? 1U << SNDRV_PCM_ACCESS_MMAP_NONINTERLEAVED : 0);

    int errors[] = {
        mask_refine(&constraints->masks[PARAM(ACCESS)], &access),
        mask_refine(&constraints->masks[PARAM(FORMAT)], &format),
        mask_refine(&constraints->masks[PARAM(SUBFORMAT)], &subformat),
        snd_pcm_hw_constraint_minmax(runtime, PARAM(CHANNELS), hw->channels_min, hw->channels_max),
        snd_pcm_hw_constraint_minmax(runtime, PARAM(RATE), hw->rate_min, hw->rate_max),
        snd_pcm_hw_constraint_minmax(runtime, PARAM(PERIOD_BYTES), hw->period_bytes_min, hw->period_bytes_max),
        snd_pcm_hw_constraint_minmax(runtime, PARAM(PERIODS), hw->periods_min, hw->periods_max),
        snd_pcm_hw_constraint_minmax(runtime, PARAM(BUFFER_BYTES), hw->period_bytes_min, hw->buffer_bytes_max),
        hw->rates & (SNDRV_PCM_RATE_KNOT | SNDRV_PCM_RATE_CONTINUOUS) ? 0
            : snd_pcm_hw_rule_add(runtime, PARAM(RATE), rule_rate, &hw->rates, PARAM(RATE), -1, -1),
    };

    for (usize i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        if (errors[i] < 0) return errors[i];
    }

    return 0;
}

// Finding what is possible ------------------------------------------------------------------

static int apply_rules(struct snd_pcm_hw_constraints* constraints, struct snd_pcm_hw_params* params) {
    u32 changed_at[SNDRV_PCM_HW_PARAM_LAST_INTERVAL + 1] = { 0 };
    u32 applied_at[SND_PCM_MAX_RULES] = { 0 };
    u32 stamp = 1;
    bool again = true;

    for (int var = 0; var <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; var++)
        changed_at[var] = params->rmask & 1U << var ? 1 : 0;

    while (again) {
        again = false;

        for (u32 i = 0; i < constraints->rules_num; i++) {
            struct snd_pcm_hw_rule* rule = &constraints->rules[i];
            bool needed = false;

            for (int d = 0; rule->deps[d] >= 0; d++)
                needed = needed || changed_at[rule->deps[d]] > applied_at[i];

            if (!needed) continue;

            applied_at[i] = stamp++;

            int changed = rule->func(params, rule);

            if (changed < 0) return changed;

            if (changed) {
                params->cmask |= 1U << rule->var;
                changed_at[rule->var] = stamp;
                again = true;
            }
        }
    }

    return 0;
}

int snd_pcm_hw_refine(struct snd_pcm_runtime* runtime, struct snd_pcm_hw_params* params) {
    struct snd_pcm_hw_constraints* constraints = &runtime->hw_constraints;

    params->info = 0;
    params->fifo_size = 0;

    if (params->rmask & 1U << PARAM(SAMPLE_BITS))
        params->msbits = 0;
    if (params->rmask & 1U << PARAM(RATE))
        params->rate_num = params->rate_den = 0;

    for (int var = 0; var <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; var++) {
        int changed = 0;

        if (is_mask(var)) {
            if (mask_empty(hw_param_mask(params, var))) return -EINVAL;
            if (params->rmask & 1U << var)
                changed = mask_refine(hw_param_mask(params, var), &constraints->masks[var]);
        } else if (is_interval(var)) {
            if (interval_empty(hw_param_interval(params, var))) return -EINVAL;
            if (params->rmask & 1U << var)
                changed = snd_interval_refine(hw_param_interval(params, var),
                                              &constraints->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]);
        }

        if (changed < 0) return changed;
        if (changed)
            params->cmask |= 1U << var;
    }

    int error = apply_rules(constraints, params);

    if (error) return error;

    const struct snd_interval* bits = hw_param_interval(params, PARAM(SAMPLE_BITS));
    const struct snd_interval* rate = hw_param_interval(params, PARAM(RATE));

    params->rmask = 0;

    if (!params->msbits && interval_single(bits)) {
        int width = snd_pcm_format_width(params_format(params));

        params->msbits = width > 0 ? (u32)width : bits->min;
    }

    if (!params->rate_den && interval_single(rate)) {
        params->rate_num = rate->min;
        params->rate_den = 1;
    }

    params->info = runtime->hw.info & ~(SNDRV_PCM_INFO_FIFO_IN_FRAMES | SNDRV_PCM_INFO_DRAIN_TRIGGER);
    params->fifo_size = runtime->hw.fifo_size;

    return 0;
}

static int choose_one(struct snd_pcm_runtime* runtime, struct snd_pcm_hw_params* params, int var, bool last) {
    if (is_mask(var)) {
        struct snd_mask* mask = hw_param_mask(params, var);
        u32 value = mask_first(mask);

        memset(mask, 0, sizeof(*mask));
        mask->bits[value / 32] = 1U << value % 32;
    } else {
        struct snd_interval* i = hw_param_interval(params, var);
        struct snd_interval old = *i;

        // Without a whole number at the end, the part up to the next one is left
        if (last) {
            i->min = old.max - old.openmax;
            i->openmin = old.openmin && i->min <= old.min;
        } else {
            i->max = old.min + old.openmin;
            i->openmax = old.openmax && i->max >= old.max;
        }
    }

    params->rmask |= 1U << var;
    params->cmask |= 1U << var;

    return snd_pcm_hw_refine(runtime, params);
}

// Reduces all ranges to one value: the shortest periods, and the largest buffer with them
int snd_pcm_hw_choose(struct snd_pcm_runtime* runtime, struct snd_pcm_hw_params* params) {
    static const struct { int var; bool last; } order[] = {
        { PARAM(ACCESS), false }, { PARAM(FORMAT), false }, { PARAM(SUBFORMAT), false }, { PARAM(CHANNELS), false },
        { PARAM(RATE), false }, { PARAM(PERIOD_TIME), false }, { PARAM(PERIOD_SIZE), false },
        { PARAM(BUFFER_SIZE), true }, { PARAM(TICK_TIME), false },
    };

    for (usize i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        int error = choose_one(runtime, params, order[i].var, order[i].last);

        if (error) return error;
    }

    return 0;
}
