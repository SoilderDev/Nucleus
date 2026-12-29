#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>
#include "hda.h"

// Codecs with analog jacks, of any vendor. The maker of the board has written down what each
// pin is connected to: a green jack at the back, a speaker, a microphone. From there we
// look for a way to a converter, which can lead through mixers and selectors, and take the
// amplifiers on it for the volume.
//
// All outputs play the same, unless there are several jacks for surround sound. Speakers are
// silent while headphones are plugged in.

#define MAX_DEPTH   8
#define MAX_OUTPUTS 10
#define MAX_INPUTS  8
#define MAX_CHOICES 40              // of volumes and switches
#define DEFAULT_ATTENUATION 56      // of the master volume, in 1/4 dB: not too loud on headphones

// A way from a source to a sink
struct hda_path {
    u32 depth;
    u16 nids[MAX_DEPTH];
    u8 inputs[MAX_DEPTH];           // which input of nids[i] is nids[i - 1]
};

// An amplifier on a way
struct amp {
    u16 nid;                        // 0 if there is none
    u16 direction;                  // AC_AMP_SET_*
    u8 index;
    u32 caps;
};

struct output {
    struct hda_path path;               // from a converter to a pin
    u16 pin;
    u8 device;                      // AC_JACK_*
    struct amp volume, mute;
    u8 level[2];
    bool on[2];
    bool shared;                    // the volume is that of another one
    u32 tlv[4];                     // its scale
};

struct input {
    struct hda_path path;               // from a pin to the converter
    u16 pin;
    struct amp boost;
    u8 boost_level[2];
    u32 tlv[4];
    char name[24];
};

struct generic {
    struct hda_codec* codec;
    mutex_t mutex;                  // the values of the controls

    struct output outputs[MAX_OUTPUTS];
    u32 output_count, line_count;   // line outs come first
    u32 master, master_max;         // steps
    bool master_on;
    bool auto_mute, headphones;
    struct snd_kcontrol* jacks[MAX_OUTPUTS + MAX_INPUTS];
    u16 jack_pins[MAX_OUTPUTS + MAX_INPUTS];
    bool jack_states[MAX_OUTPUTS + MAX_INPUTS];
    u32 jack_count;

    u16 adc;
    struct input inputs[MAX_INPUTS];
    u32 input_count, source;
    struct amp capture_volume, capture_mute;
    u8 capture_level[2];
    bool capture_on[2];

    u16 digital_pin, digital_converter;

    u32 capture_tlv[4];
};

// Finding ways ---------------------------------------------------------------------------------------

typedef bool (*accept_t)(struct generic* spec, u32 nid);

static bool is_type(struct hda_codec* codec, u32 nid, u32 type) {
    const struct hda_widget* widget = hda_widget(codec, nid);

    return widget && hda_widget_type(widget) == type;
}

// Goes against the flow, from path->nids[at] to something that is accepted. Fills in the ways
// from the end, exactly `at` steps.
static bool search(struct generic* spec, struct hda_path* path, u32 at, accept_t accept) {
    const struct hda_widget* widget = hda_widget(spec->codec, path->nids[at]);

    if (!widget) return false;

    for (u32 i = 0; i < widget->count; i++) {
        u32 next = widget->connections[i];

        path->nids[at - 1] = next;
        path->inputs[at] = i;

        if (at == 1) {
            if (accept(spec, next)) return true;
            continue;
        }

        if ((is_type(spec->codec, next, AC_WID_AUD_MIX) || is_type(spec->codec, next, AC_WID_AUD_SEL)) &&
            search(spec, path, at - 1, accept))
            return true;
    }

    return false;
}

// The shortest way that is accepted as a whole
static bool find_path(struct generic* spec, u32 sink, accept_t accept, struct hda_path* path) {
    for (u32 depth = 2; depth <= MAX_DEPTH; depth++) {
        *path = (struct hda_path) { .depth = depth };
        path->nids[depth - 1] = sink;

        if (search(spec, path, depth - 1, accept)) return true;
    }

    return false;
}

static bool is_dac(struct generic* spec, u32 nid) {
    const struct hda_widget* widget = hda_widget(spec->codec, nid);

    return widget && hda_widget_type(widget) == AC_WID_AUD_OUT && !(widget->caps & AC_WCAP_DIGITAL);
}

static bool is_free_dac(struct generic* spec, u32 nid) {
    if (!is_dac(spec, nid)) return false;

    for (u32 i = 0; i < spec->output_count; i++) {
        if (spec->outputs[i].path.nids[0] == nid) return false;
    }

    return true;
}

static bool is_digital_dac(struct generic* spec, u32 nid) {
    const struct hda_widget* widget = hda_widget(spec->codec, nid);

    return widget && hda_widget_type(widget) == AC_WID_AUD_OUT && widget->caps & AC_WCAP_DIGITAL;
}

// Amplifiers ----------------------------------------------------------------------------------------------

// The one of node `at` that the sound goes through, on its way in or out
static struct amp amp_of(struct hda_codec* codec, const struct hda_path* path, u32 at, bool out) {
    u32 nid = path->nids[at];
    const struct hda_widget* widget = hda_widget(codec, nid);
    u32 type = hda_widget_type(widget);

    if (out)
        return (struct amp) { widget->amp_out ? nid : 0, AC_AMP_SET_OUTPUT, 0, widget->amp_out };

    // A converter has one for all inputs, and a pin only one for the jack
    bool many = type == AC_WID_AUD_MIX || type == AC_WID_AUD_SEL;

    return (struct amp) { widget->amp_in ? nid : 0, AC_AMP_SET_INPUT, many ? path->inputs[at] : 0, widget->amp_in };
}

static bool same_amp(const struct amp* a, const struct amp* b) {
    return a->nid && a->nid == b->nid && a->direction == b->direction && a->index == b->index;
}

static void set_amp(struct hda_codec* codec, const struct amp* amp, u32 sides, u32 level, bool mute) {
    if (!amp->nid) return;

    hda_set_amp(codec, amp->nid, amp->direction, amp->index, sides,
                level | (mute && amp->caps & AC_AMP_MUTE ? AC_AMP_SET_MUTE : 0));
}

// Selects the inputs on a way and opens all amplifiers on it, at 0 dB
static void activate(struct hda_codec* codec, const struct hda_path* path) {
    for (u32 i = 0; i < path->depth; i++) {
        u32 nid = path->nids[i];
        const struct hda_widget* widget = hda_widget(codec, nid);
        u32 type = hda_widget_type(widget);

        if (i && widget->count > 1 && type != AC_WID_AUD_MIX)
            hda_command(codec, nid, AC_VERB_SET_CONNECT_SEL, path->inputs[i]);

        // Other inputs of a mixer are closed
        for (u32 k = 0; i && type == AC_WID_AUD_MIX && widget->amp_in && k < widget->count; k++) {
            if (k != path->inputs[i])
                hda_set_amp(codec, nid, AC_AMP_SET_INPUT, k, 3, widget->amp_in & AC_AMP_MUTE ? AC_AMP_SET_MUTE : 0);
        }

        struct amp in = amp_of(codec, path, i, false), out = amp_of(codec, path, i, true);

        // At the first node, what comes in is only on the way if that is a pin
        if (i || type == AC_WID_PIN)
            set_amp(codec, &in, 3, AC_AMP_OFFSET(in.caps), false);
        if (i < path->depth - 1 || type == AC_WID_PIN)
            set_amp(codec, &out, 3, AC_AMP_OFFSET(out.caps), false);
    }
}

static bool has_steps(const struct amp* amp) { return amp->nid && AC_AMP_STEPS(amp->caps); }
static bool has_mute(const struct amp* amp) { return amp->nid && amp->caps & AC_AMP_MUTE; }

// Outputs ----------------------------------------------------------------------------------------------------

static bool amp_is_used(struct generic* spec, const struct amp* amp, bool mute) {
    for (u32 i = 0; i < spec->output_count; i++) {
        const struct output* output = &spec->outputs[i];

        if (same_amp(mute ? &output->mute : &output->volume, amp)) return true;
    }

    return false;
}

// Looks from the pin to the converter, because that is less likely to be shared
static void find_output_amps(struct generic* spec, struct output* output) {
    struct hda_codec* codec = spec->codec;
    struct amp shared = { 0 };

    for (u32 i = output->path.depth; i-- > 0; ) {
        struct amp amps[2] = { amp_of(codec, &output->path, i, true), amp_of(codec, &output->path, i, false) };

        for (u32 k = 0; k < (i && i < output->path.depth - 1 ? 2 : 1); k++) {
            if (!output->mute.nid && has_mute(&amps[k]) && !amp_is_used(spec, &amps[k], true))
                output->mute = amps[k];

            if (output->volume.nid || !has_steps(&amps[k])) continue;

            if (!amp_is_used(spec, &amps[k], false))
                output->volume = amps[k];
            else
                shared = amps[k];
        }
    }

    if (!output->volume.nid && shared.nid) {
        output->volume = shared;
        output->shared = true;
    }
}

// Whether two ways need different inputs of the same node
static bool conflicts(struct generic* spec, const struct hda_path* path) {
    for (u32 i = 0; i < spec->output_count; i++) {
        const struct hda_path* other = &spec->outputs[i].path;

        for (u32 a = 1; a < path->depth - 1; a++) {
            for (u32 b = 1; b < other->depth - 1; b++) {
                if (path->nids[a] == other->nids[b] && path->inputs[a] != other->inputs[b]) return true;
            }
        }
    }

    return false;
}

static void add_output(struct generic* spec, u32 pin) {
    struct output* output = &spec->outputs[spec->output_count];

    if (spec->output_count == MAX_OUTPUTS) return;

    *output = (struct output) { .pin = pin, .device = AC_DEFCFG_DEVICE(hda_widget(spec->codec, pin)->config) };

    // A converter of its own is best
    if ((!find_path(spec, pin, is_free_dac, &output->path) || conflicts(spec, &output->path)) &&
        !find_path(spec, pin, is_dac, &output->path)) {
        pr_debug("hda: nothing leads to pin 0x%02x\n", pin);
        return;
    }

    find_output_amps(spec, output);
    output->on[0] = output->on[1] = true;
    output->level[0] = output->level[1] = AC_AMP_STEPS(output->volume.caps);

    // More than 0 dB distorts
    if (AC_AMP_OFFSET(output->volume.caps) < output->level[0])
        output->level[0] = output->level[1] = AC_AMP_OFFSET(output->volume.caps);

    spec->output_count++;
}

static bool is_connected(const struct hda_widget* widget) {
    return hda_widget_type(widget) == AC_WID_PIN && AC_DEFCFG_CONNECTIVITY(widget->config) != AC_JACK_PORT_NONE;
}

// By association and sequence, which is the order of the channels
static void find_outputs_of(struct generic* spec, u32 device) {
    struct hda_codec* codec = spec->codec;
    u16 pins[MAX_OUTPUTS];
    u32 count = 0;

    for (u32 nid = codec->start; nid < codec->end; nid++) {
        const struct hda_widget* widget = hda_widget(codec, nid);

        if (!is_connected(widget) || !(widget->pin_caps & AC_PINCAP_OUT) || widget->caps & AC_WCAP_DIGITAL ||
            AC_DEFCFG_DEVICE(widget->config) != device || count == MAX_OUTPUTS)
            continue;

        u32 at = count++;

        for (; at && (hda_widget(codec, pins[at - 1])->config & 0xFF) > (widget->config & 0xFF); at--)
            pins[at] = pins[at - 1];

        pins[at] = nid;
    }

    // The specification has the center before the rear, ALSA after it
    if (device == AC_JACK_LINE_OUT && (count == 3 || count == 4)) {
        u16 center = pins[1];

        pins[1] = pins[2];
        pins[2] = center;
    }

    for (u32 i = 0; i < count; i++)
        add_output(spec, pins[i]);
}

static u32 count_shared(struct generic* spec) {
    u32 count = 0;

    for (u32 i = 0; i < spec->output_count; i++)
        count += spec->outputs[i].shared;

    return count;
}

// Who comes first can take the converter that is the only one for somebody else, so both
// orders are tried
static void find_outputs(struct generic* spec) {
    find_outputs_of(spec, AC_JACK_LINE_OUT);
    spec->line_count = spec->output_count;
    find_outputs_of(spec, AC_JACK_HP_OUT);
    find_outputs_of(spec, AC_JACK_SPEAKER);

    u32 shared = count_shared(spec);

    if (!shared) return;

    spec->output_count = spec->line_count;
    find_outputs_of(spec, AC_JACK_SPEAKER);
    find_outputs_of(spec, AC_JACK_HP_OUT);

    if (count_shared(spec) <= shared) return;

    spec->output_count = spec->line_count;
    find_outputs_of(spec, AC_JACK_HP_OUT);
    find_outputs_of(spec, AC_JACK_SPEAKER);
}

static bool is_silenced(struct generic* spec, const struct output* output) {
    return spec->auto_mute && spec->headphones && output->device != AC_JACK_HP_OUT;
}

// With the mutex. Brings the hardware in line with the values.
static void update_output(struct generic* spec, struct output* output) {
    struct hda_codec* codec = spec->codec;
    u32 steps = AC_AMP_STEPS(output->volume.caps);
    // The master volume is measured from its upper end, in steps of the first output
    int attenuation = spec->master_max - spec->master;
    bool silent = !spec->master_on || is_silenced(spec, output);

    for (u32 side = 0; side < 2; side++) {
        int level = (int)output->level[side] - attenuation;
        bool mute = silent || !output->on[side] || (steps && spec->master_max && !spec->master);

        if (level < 0)
            level = 0;

        if (same_amp(&output->volume, &output->mute)) {
            set_amp(codec, &output->volume, 1 << side, level, mute);
            continue;
        }

        if (!output->shared && steps)
            set_amp(codec, &output->volume, 1 << side, level, false);

        set_amp(codec, &output->mute, 1 << side, AC_AMP_OFFSET(output->mute.caps), mute);
    }

    // Without a mute, the pin is switched off
    bool off = silent || (!output->on[0] && !output->on[1]);
    u32 control = AC_PINCTL_OUT;

    if (output->device == AC_JACK_HP_OUT && hda_widget(codec, output->pin)->pin_caps & AC_PINCAP_HP)
        control |= AC_PINCTL_HP;

    hda_command(codec, output->pin, AC_VERB_SET_PIN_CONTROL, off && !output->mute.nid ? 0 : control);
}

static void update_outputs(struct generic* spec) {
    for (u32 i = 0; i < spec->output_count; i++)
        update_output(spec, &spec->outputs[i]);
}

// Inputs ---------------------------------------------------------------------------------------------------------

// The pin that is looked for at the moment
static bool is_wanted_pin(struct generic* spec, u32 nid) {
    return nid == spec->inputs[spec->input_count].pin;
}

static cstr place_of(u32 config) {
    u32 location = AC_DEFCFG_LOCATION(config);

    if (location >> 4 == 1 || AC_DEFCFG_CONNECTIVITY(config) == AC_JACK_PORT_FIXED) return "Internal ";

    switch (location & 0xF) {
    case 1: return "Rear ";
    case 2: return "Front ";
    default: return "";
    }
}

static void find_inputs(struct generic* spec, u32 adc) {
    static const struct { u32 device; cstr name; } kinds[] = {
        { AC_JACK_MIC_IN, "Mic" }, { AC_JACK_LINE_IN, "Line" }, { AC_JACK_AUX, "Aux" }, { AC_JACK_CD, "CD" },
    };
    struct hda_codec* codec = spec->codec;

    spec->input_count = 0;

    for (u32 kind = 0; kind < sizeof(kinds) / sizeof(kinds[0]); kind++) {
        for (u32 nid = codec->start; nid < codec->end && spec->input_count < MAX_INPUTS; nid++) {
            const struct hda_widget* widget = hda_widget(codec, nid);
            struct input* input = &spec->inputs[spec->input_count];

            if (!is_connected(widget) || !(widget->pin_caps & AC_PINCAP_IN) || widget->caps & AC_WCAP_DIGITAL ||
                AC_DEFCFG_DEVICE(widget->config) != kinds[kind].device)
                continue;

            *input = (struct input) { .pin = nid };

            if (!find_path(spec, adc, is_wanted_pin, &input->path)) continue;

            snprintf(input->name, sizeof(input->name), "%s%s", kinds[kind].device == AC_JACK_MIC_IN ?
                     place_of(widget->config) : "", kinds[kind].name);
            input->boost = amp_of(codec, &input->path, 0, false);

            if (!has_steps(&input->boost))
                input->boost.nid = 0;

            spec->input_count++;
        }
    }
}

// The converter that reaches the most inputs
static void find_adc(struct generic* spec) {
    struct hda_codec* codec = spec->codec;
    u32 best = 0;

    for (u32 nid = codec->start; nid < codec->end; nid++) {
        const struct hda_widget* widget = hda_widget(codec, nid);

        if (hda_widget_type(widget) != AC_WID_AUD_IN || widget->caps & AC_WCAP_DIGITAL) continue;

        find_inputs(spec, nid);

        if (spec->input_count <= best) continue;

        best = spec->input_count;
        spec->adc = nid;
    }

    if (!spec->adc) {
        spec->input_count = 0;
        return;
    }

    find_inputs(spec, spec->adc);

    // The volume is as close to the converter as possible, and the same for all inputs. An
    // amplifier for each input of a mixer is no problem: update_capture() uses the current one.
    const struct hda_path* path = &spec->inputs[0].path;

    for (u32 i = path->depth; i-- > 1; ) {
        struct amp amps[2] = { amp_of(codec, path, i, false), amp_of(codec, path, i, true) };

        for (u32 k = i == path->depth - 1 ? 0 : 1; k < 2; k++) {
            if (!spec->capture_volume.nid && has_steps(&amps[k]))
                spec->capture_volume = amps[k];
            if (!spec->capture_mute.nid && has_mute(&amps[k]))
                spec->capture_mute = amps[k];
        }
    }
}

// With the mutex
static void update_capture(struct generic* spec) {
    for (u32 side = 0; side < 2; side++) {
        bool mute = !spec->capture_on[side];

        if (same_amp(&spec->capture_volume, &spec->capture_mute)) {
            set_amp(spec->codec, &spec->capture_volume, 1 << side, spec->capture_level[side], mute);
            continue;
        }

        set_amp(spec->codec, &spec->capture_volume, 1 << side, spec->capture_level[side], false);
        set_amp(spec->codec, &spec->capture_mute, 1 << side, AC_AMP_OFFSET(spec->capture_mute.caps), mute);
    }
}

// With the mutex
static void select_input(struct generic* spec, u32 source) {
    struct input* input = &spec->inputs[source];

    spec->source = source;
    activate(spec->codec, &input->path);

    for (u32 side = 0; side < 2; side++)
        set_amp(spec->codec, &input->boost, 1 << side, input->boost_level[side], false);

    update_capture(spec);
}

static u32 input_control(struct hda_codec* codec, u32 nid) {
    const struct hda_widget* widget = hda_widget(codec, nid);

    if (AC_DEFCFG_DEVICE(widget->config) != AC_JACK_MIC_IN) return AC_PINCTL_IN;

    // Microphones need some power
    if (widget->pin_caps & AC_PINCAP_VREF_80) return AC_PINCTL_IN | AC_PINCTL_VREF_80;
    if (widget->pin_caps & AC_PINCAP_VREF_50) return AC_PINCTL_IN | AC_PINCTL_VREF_50;

    return AC_PINCTL_IN;
}

// Controls ------------------------------------------------------------------------------------------------------------

#define CONTROL_SPEC(control) ((struct generic*)(control)->private_data)
#define CONTROL_OUTPUT(control) (&CONTROL_SPEC(control)->outputs[(control)->private_value])

static int volume_info(struct snd_ctl_elem_info* info, u32 count, u32 max) {
    info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
    info->count = count;
    info->value.integer.min = 0;
    info->value.integer.max = max;

    return 0;
}

// Takes over values of a program. 1 if something is different, or -EINVAL.
static int store_levels(u8* levels, const struct snd_ctl_elem_value* value, u32 max) {
    const long* wanted = value->value.integer;

    if (wanted[0] < 0 || wanted[0] > max || wanted[1] < 0 || wanted[1] > max) return -EINVAL;

    int changed = levels[0] != wanted[0] || levels[1] != wanted[1];

    levels[0] = wanted[0];
    levels[1] = wanted[1];

    return changed;
}

static int store_switches(bool* on, const struct snd_ctl_elem_value* value) {
    const long* wanted = value->value.integer;
    int changed = on[0] != !!wanted[0] || on[1] != !!wanted[1];

    on[0] = wanted[0];
    on[1] = wanted[1];

    return changed;
}

static int output_volume_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    return volume_info(info, 2, AC_AMP_STEPS(CONTROL_OUTPUT(control)->volume.caps));
}

static int output_volume_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_OUTPUT(control)->level[0];
    value->value.integer[1] = CONTROL_OUTPUT(control)->level[1];

    return 0;
}

static int output_volume_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    struct output* output = CONTROL_OUTPUT(control);

    mutex_lock(&spec->mutex);

    int changed = store_levels(output->level, value, AC_AMP_STEPS(output->volume.caps));

    if (changed > 0)
        update_output(spec, output);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int output_switch_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_OUTPUT(control)->on[0];
    value->value.integer[1] = CONTROL_OUTPUT(control)->on[1];

    return 0;
}

static int output_switch_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    struct output* output = CONTROL_OUTPUT(control);

    mutex_lock(&spec->mutex);

    int changed = store_switches(output->on, value);

    if (changed)
        update_output(spec, output);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int master_volume_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    return volume_info(info, 1, CONTROL_SPEC(control)->master_max);
}

static int master_volume_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_SPEC(control)->master;

    return 0;
}

static int master_volume_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    long wanted = value->value.integer[0];

    if (wanted < 0 || wanted > spec->master_max) return -EINVAL;

    mutex_lock(&spec->mutex);

    int changed = spec->master != wanted;

    spec->master = wanted;

    if (changed)
        update_outputs(spec);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int master_switch_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_SPEC(control)->master_on;

    return 0;
}

static int master_switch_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    bool wanted = value->value.integer[0];

    mutex_lock(&spec->mutex);

    int changed = spec->master_on != wanted;

    spec->master_on = wanted;

    if (changed)
        update_outputs(spec);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int auto_mute_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    static const cstr names[] = { "Disabled", "Enabled" };

    (void)control;

    return snd_ctl_enum_info(info, 1, 2, names);
}

static int auto_mute_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.enumerated[0] = CONTROL_SPEC(control)->auto_mute;

    return 0;
}

static int auto_mute_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    u32 wanted = value->value.enumerated[0];

    if (wanted > 1) return -EINVAL;

    mutex_lock(&spec->mutex);

    int changed = spec->auto_mute != wanted;

    spec->auto_mute = wanted;

    if (changed)
        update_outputs(spec);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int capture_volume_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    return volume_info(info, 2, AC_AMP_STEPS(CONTROL_SPEC(control)->capture_volume.caps));
}

static int capture_volume_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_SPEC(control)->capture_level[0];
    value->value.integer[1] = CONTROL_SPEC(control)->capture_level[1];

    return 0;
}

static int capture_volume_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);

    mutex_lock(&spec->mutex);

    int changed = store_levels(spec->capture_level, value, AC_AMP_STEPS(spec->capture_volume.caps));

    if (changed > 0)
        update_capture(spec);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int capture_switch_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_SPEC(control)->capture_on[0];
    value->value.integer[1] = CONTROL_SPEC(control)->capture_on[1];

    return 0;
}

static int capture_switch_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);

    mutex_lock(&spec->mutex);

    int changed = store_switches(spec->capture_on, value);

    if (changed)
        update_capture(spec);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int boost_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    return volume_info(info, 2, AC_AMP_STEPS(CONTROL_SPEC(control)->inputs[control->private_value].boost.caps));
}

static int boost_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    const struct input* input = &CONTROL_SPEC(control)->inputs[control->private_value];

    value->value.integer[0] = input->boost_level[0];
    value->value.integer[1] = input->boost_level[1];

    return 0;
}

static int boost_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    struct input* input = &spec->inputs[control->private_value];

    mutex_lock(&spec->mutex);

    int changed = store_levels(input->boost_level, value, AC_AMP_STEPS(input->boost.caps));

    for (u32 side = 0; changed > 0 && side < 2; side++)
        set_amp(spec->codec, &input->boost, 1 << side, input->boost_level[side], false);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int source_info(struct snd_kcontrol* control, struct snd_ctl_elem_info* info) {
    struct generic* spec = CONTROL_SPEC(control);
    cstr names[MAX_INPUTS];

    for (u32 i = 0; i < spec->input_count; i++)
        names[i] = spec->inputs[i].name;

    return snd_ctl_enum_info(info, 1, spec->input_count, names);
}

static int source_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.enumerated[0] = CONTROL_SPEC(control)->source;

    return 0;
}

static int source_put(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    struct generic* spec = CONTROL_SPEC(control);
    u32 wanted = value->value.enumerated[0];

    if (wanted >= spec->input_count) return -EINVAL;

    mutex_lock(&spec->mutex);

    int changed = spec->source != wanted;

    if (changed)
        select_input(spec, wanted);

    mutex_unlock(&spec->mutex);

    return changed;
}

static int jack_get(struct snd_kcontrol* control, struct snd_ctl_elem_value* value) {
    value->value.integer[0] = CONTROL_SPEC(control)->jack_states[control->private_value];

    return 0;
}

// Steps of 1/4 dB to 1/100 dB
static const u32* volume_scale(u32* tlv, u32 caps) {
    u32 step = (AC_AMP_STEP_SIZE(caps) + 1) * 25;

    tlv[0] = SNDRV_CTL_TLVT_DB_SCALE;
    tlv[1] = 8;
    tlv[2] = -(int)(AC_AMP_OFFSET(caps) * step);
    tlv[3] = step;

    return tlv;
}

static int add_control(struct generic* spec, cstr name, u32 index, unsigned long private_value, snd_kcontrol_info_t info,
                       snd_kcontrol_get_t get, snd_kcontrol_put_t put, const u32* tlv) {
    struct snd_kcontrol_new template = {
        .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = name, .index = index, .private_value = private_value,
        .access = SNDRV_CTL_ELEM_ACCESS_READWRITE | (tlv ? SNDRV_CTL_ELEM_ACCESS_TLV_READ : 0),
        .info = info, .get = get, .put = put, .tlv.p = tlv,
    };
    struct snd_kcontrol* control = snd_ctl_new1(&template, spec);

    return control ? snd_ctl_add(spec->codec->card, control) : -ENOMEM;
}

static cstr output_name(struct generic* spec, u32 at, u32* index) {
    static const cstr channels[] = { "Front", "Surround", "CLFE", "Side", "Wide" };
    const struct output* output = &spec->outputs[at];

    *index = 0;

    if (output->device == AC_JACK_LINE_OUT && spec->line_count > 1) return channels[at < 5 ? at : 4];

    for (u32 i = 0; i < at; i++)
        *index += spec->outputs[i].device == output->device;

    return output->device == AC_JACK_LINE_OUT ? "Line Out" : output->device == AC_JACK_SPEAKER ? "Speaker" : "Headphone";
}

static int add_output_controls(struct generic* spec) {
    char name[44];
    int error = 0;

    for (u32 i = 0; !error && i < spec->output_count; i++) {
        struct output* output = &spec->outputs[i];
        u32 index;
        cstr what = output_name(spec, i, &index);

        if (!output->shared && has_steps(&output->volume)) {
            snprintf(name, sizeof(name), "%s Playback Volume", what);
            error = add_control(spec, name, index, i, output_volume_info, output_volume_get, output_volume_put,
                                volume_scale(output->tlv, output->volume.caps));
        }

        snprintf(name, sizeof(name), "%s Playback Switch", what);

        if (!error)
            error = add_control(spec, name, index, i, snd_ctl_boolean_stereo_info, output_switch_get, output_switch_put,
                                NULL);
    }

    if (!error && spec->output_count && spec->master_max)
        error = add_control(spec, "Master Playback Volume", 0, 0, master_volume_info, master_volume_get,
                            master_volume_put, spec->outputs[0].tlv);
    if (!error && spec->output_count)
        error = add_control(spec, "Master Playback Switch", 0, 0, snd_ctl_boolean_mono_info, master_switch_get,
                            master_switch_put, NULL);

    return error;
}

static int add_input_controls(struct generic* spec) {
    char name[44];
    int error = 0;

    if (spec->capture_volume.nid)
        error = add_control(spec, "Capture Volume", 0, 0, capture_volume_info, capture_volume_get, capture_volume_put,
                            volume_scale(spec->capture_tlv, spec->capture_volume.caps));
    if (!error && spec->capture_mute.nid)
        error = add_control(spec, "Capture Switch", 0, 0, snd_ctl_boolean_stereo_info, capture_switch_get,
                            capture_switch_put, NULL);
    if (!error && spec->input_count > 1)
        error = add_control(spec, "Input Source", 0, 0, source_info, source_get, source_put, NULL);

    for (u32 i = 0; !error && i < spec->input_count; i++) {
        if (!spec->inputs[i].boost.nid) continue;

        snprintf(name, sizeof(name), "%s Boost Volume", spec->inputs[i].name);
        error = add_control(spec, name, 0, i, boost_info, boost_get, boost_put,
                            volume_scale(spec->inputs[i].tlv, spec->inputs[i].boost.caps));
    }

    return error;
}

// Jacks ----------------------------------------------------------------------------------------------------------------

// With the mutex. Whether any headphones are there.
static void update_headphones(struct generic* spec) {
    bool present = false;

    for (u32 i = 0; i < spec->jack_count; i++) {
        const struct hda_widget* widget = hda_widget(spec->codec, spec->jack_pins[i]);

        present |= spec->jack_states[i] && AC_DEFCFG_DEVICE(widget->config) == AC_JACK_HP_OUT;
    }

    spec->headphones = present;
}

static void jack_changed(struct hda_codec* codec, u32 response) {
    struct generic* spec = codec->private_data;
    u32 at = (response >> 26) - 1;

    if (at >= spec->jack_count) return;

    mutex_lock(&spec->mutex);

    bool present = hda_jack_present(codec, spec->jack_pins[at]), before = spec->jack_states[at];

    spec->jack_states[at] = present;

    if (present != before) {
        update_headphones(spec);
        update_outputs(spec);

        // A microphone that was just plugged in is meant to be used
        for (u32 i = 0; present && i < spec->input_count; i++) {
            if (spec->inputs[i].pin == spec->jack_pins[at] && !hda_jack_detectable(codec, spec->inputs[spec->source].pin))
                select_input(spec, i);
        }
    }

    mutex_unlock(&spec->mutex);

    if (present != before && spec->jacks[at])
        snd_ctl_notify(codec->card, SNDRV_CTL_EVENT_MASK_VALUE, &spec->jacks[at]->id);
}

static int add_jack(struct generic* spec, u32 pin, cstr name) {
    struct hda_codec* codec = spec->codec;
    u32 at = spec->jack_count;
    char full[44];

    if (!hda_jack_detectable(codec, pin)) return 0;

    snprintf(full, sizeof(full), "%s Jack", name);

    struct snd_kcontrol_new template = {
        .iface = SNDRV_CTL_ELEM_IFACE_CARD, .name = full, .private_value = at, .access = SNDRV_CTL_ELEM_ACCESS_READ,
        .info = snd_ctl_boolean_mono_info, .get = jack_get,
    };
    struct snd_kcontrol* control = snd_ctl_new1(&template, spec);

    if (!control) return -ENOMEM;

    // The same name can be there already
    while (true) {
        bool taken = false;

        for (u32 i = 0; i < at; i++)
            taken |= !strcmp((char*)spec->jacks[i]->id.name, full) && spec->jacks[i]->id.index == control->id.index;

        if (!taken) break;

        control->id.index++;
    }

    int error = snd_ctl_add(codec->card, control);

    if (error) return error;

    spec->jacks[at] = control;
    spec->jack_pins[at] = pin;
    spec->jack_states[at] = hda_jack_present(codec, pin);
    spec->jack_count++;

    if (hda_widget(codec, pin)->caps & AC_WCAP_UNSOLICITED)
        hda_command(codec, pin, AC_VERB_SET_UNSOLICITED, 0x80 | (at + 1));

    return 0;
}

static int add_jacks(struct generic* spec) {
    int error = 0;

    for (u32 i = 0; !error && i < spec->output_count; i++) {
        u32 index;
        cstr what = output_name(spec, i, &index);
        char name[32];

        snprintf(name, sizeof(name), "%s%s", spec->line_count > 1 && spec->outputs[i].device == AC_JACK_LINE_OUT ?
                 "Line Out " : "", what);
        error = add_jack(spec, spec->outputs[i].pin, name);
    }

    for (u32 i = 0; !error && i < spec->input_count; i++)
        error = add_jack(spec, spec->inputs[i].pin, spec->inputs[i].name);

    return error;
}

// Streams -----------------------------------------------------------------------------------------------------------------

static int playback_prepare(struct hda_pcm* pcm, struct snd_pcm_substream* substream, u32 tag, u32 format) {
    struct generic* spec = pcm->private_data;
    u32 channels = substream->runtime->channels;

    for (u32 i = 0; i < spec->output_count; i++) {
        // Jacks for surround sound that have nothing to play get the front, like headphones
        u32 first = spec->outputs[i].device == AC_JACK_LINE_OUT && i * 2 < channels ? i * 2 : 0;

        hda_set_converter(pcm->codec, spec->outputs[i].path.nids[0], tag, first, format);
    }

    return 0;
}

static void playback_cleanup(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    struct generic* spec = pcm->private_data;

    (void)substream;

    for (u32 i = 0; i < spec->output_count; i++)
        hda_set_converter(pcm->codec, spec->outputs[i].path.nids[0], 0, 0, 0);
}

static int capture_prepare(struct hda_pcm* pcm, struct snd_pcm_substream* substream, u32 tag, u32 format) {
    struct generic* spec = pcm->private_data;

    (void)substream;
    hda_set_converter(pcm->codec, spec->adc, tag, 0, format);

    return 0;
}

static void capture_cleanup(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    (void)substream;
    hda_set_converter(pcm->codec, ((struct generic*)pcm->private_data)->adc, 0, 0, 0);
}

static int digital_prepare(struct hda_pcm* pcm, struct snd_pcm_substream* substream, u32 tag, u32 format) {
    struct generic* spec = pcm->private_data;

    (void)substream;
    hda_command(pcm->codec, spec->digital_converter, AC_VERB_SET_DIGITAL, 0);
    hda_set_converter(pcm->codec, spec->digital_converter, tag, 0, format);
    hda_command(pcm->codec, spec->digital_converter, AC_VERB_SET_DIGITAL, 0x11);     // on, may be copied

    return 0;
}

static void digital_cleanup(struct hda_pcm* pcm, struct snd_pcm_substream* substream) {
    (void)substream;
    hda_set_converter(pcm->codec, ((struct generic*)pcm->private_data)->digital_converter, 0, 0, 0);
}

static const struct hda_pcm_ops playback_ops = { .prepare = playback_prepare, .cleanup = playback_cleanup };
static const struct hda_pcm_ops capture_ops = { .prepare = capture_prepare, .cleanup = capture_cleanup };
static const struct hda_pcm_ops digital_ops = { .prepare = digital_prepare, .cleanup = digital_cleanup };

static int add_streams(struct generic* spec) {
    struct hda_codec* codec = spec->codec;
    struct hda_pcm analog = { .codec = codec, .private_data = spec }, digital = analog;
    char name[64];
    int error = 0;

    if (spec->output_count &&
        hda_query_formats(codec, spec->outputs[0].path.nids[0], &analog.streams[0].rates, &analog.streams[0].formats,
                          &analog.streams[0].max_bits)) {
        analog.streams[0].ops = &playback_ops;
        analog.streams[0].channels_max = spec->line_count > 1 ? spec->line_count * 2 : 2;
    }

    if (spec->adc && hda_query_formats(codec, spec->adc, &analog.streams[1].rates, &analog.streams[1].formats,
                                       &analog.streams[1].max_bits)) {
        analog.streams[1].ops = &capture_ops;
        analog.streams[1].channels_max = 2;
    }

    if (analog.streams[0].ops || analog.streams[1].ops) {
        snprintf(name, sizeof(name), "%s Analog", codec->name);
        error = hda_add_pcm(&analog, name, 0);
    }

    if (error || !spec->digital_pin) return error;

    if (hda_query_formats(codec, spec->digital_converter, &digital.streams[0].rates, &digital.streams[0].formats,
                          &digital.streams[0].max_bits)) {
        digital.streams[0].ops = &digital_ops;
        digital.streams[0].channels_max = 2;
        snprintf(name, sizeof(name), "%s Digital", codec->name);
        error = hda_add_pcm(&digital, name, 1);
    }

    return error;
}

// Setting up -----------------------------------------------------------------------------------------------------------------

static void find_digital(struct generic* spec) {
    struct hda_codec* codec = spec->codec;

    for (u32 nid = codec->start; nid < codec->end; nid++) {
        const struct hda_widget* widget = hda_widget(codec, nid);
        struct hda_path path;

        if (!is_connected(widget) || !(widget->caps & AC_WCAP_DIGITAL) || !(widget->pin_caps & AC_PINCAP_OUT) ||
            (AC_DEFCFG_DEVICE(widget->config) != AC_JACK_SPDIF_OUT &&
             AC_DEFCFG_DEVICE(widget->config) != AC_JACK_DIG_OTHER_OUT) ||
            !find_path(spec, nid, is_digital_dac, &path))
            continue;

        spec->digital_pin = nid;
        spec->digital_converter = path.nids[0];
        activate(codec, &path);
        hda_command(codec, nid, AC_VERB_SET_PIN_CONTROL, AC_PINCTL_OUT);

        return;
    }
}

static void set_up_hardware(struct generic* spec) {
    struct hda_codec* codec = spec->codec;

    // Amplifiers behind the chip are switched on by its pins
    for (u32 nid = codec->start; nid < codec->end; nid++) {
        const struct hda_widget* widget = hda_widget(codec, nid);

        if (hda_widget_type(widget) == AC_WID_PIN && widget->pin_caps & AC_PINCAP_EAPD)
            hda_command(codec, nid, AC_VERB_SET_EAPD, 0x02);
    }

    for (u32 i = 0; i < spec->output_count; i++)
        activate(codec, &spec->outputs[i].path);

    for (u32 i = 0; i < spec->input_count; i++)
        hda_command(codec, spec->inputs[i].pin, AC_VERB_SET_PIN_CONTROL, input_control(codec, spec->inputs[i].pin));

    if (spec->input_count)
        select_input(spec, spec->source);
}

static void set_defaults(struct generic* spec) {
    spec->master_on = true;
    spec->auto_mute = true;
    spec->capture_on[0] = spec->capture_on[1] = true;
    spec->capture_level[0] = spec->capture_level[1] = AC_AMP_OFFSET(spec->capture_volume.caps);

    if (!spec->output_count || !has_steps(&spec->outputs[0].volume)) return;

    u32 caps = spec->outputs[0].volume.caps, down = DEFAULT_ATTENUATION / (AC_AMP_STEP_SIZE(caps) + 1);

    spec->master_max = AC_AMP_STEPS(caps);
    spec->master = down < spec->master_max ? spec->master_max - down : spec->master_max;
}

static void generic_quiet(struct hda_codec* codec) {
    struct generic* spec = codec->private_data;

    mutex_lock(&spec->mutex);
    spec->master_on = false;
    update_outputs(spec);
    mutex_unlock(&spec->mutex);
}

static void generic_free(struct hda_codec* codec) {
    struct generic* spec = codec->private_data;

    // Nobody waits for messages of the jacks any more
    codec->unsolicited = NULL;
    codec->private_data = NULL;
    kfree(spec);
}

int hda_generic_setup(struct hda_codec* codec) {
    struct generic* spec = kzalloc(sizeof(*spec));

    if (!spec) return -ENOMEM;

    spec->codec = codec;
    mutex_init(&spec->mutex);
    codec->private_data = spec;
    codec->free = generic_free;

    find_outputs(spec);
    find_adc(spec);
    find_digital(spec);

    if (!spec->output_count && !spec->input_count && !spec->digital_pin) return -ENODEV;

    set_defaults(spec);
    set_up_hardware(spec);

    int error = add_output_controls(spec);

    if (!error)
        error = add_input_controls(spec);
    if (!error)
        error = add_jacks(spec);
    if (!error)
        error = add_streams(spec);
    if (error) return error;

    mutex_lock(&spec->mutex);
    update_headphones(spec);
    update_outputs(spec);
    mutex_unlock(&spec->mutex);

    // Headphones silence other outputs only if both are there
    bool has_headphones = false, has_others = false;

    for (u32 i = 0; i < spec->output_count; i++)
        has_others |= spec->outputs[i].device != AC_JACK_HP_OUT;

    for (u32 i = 0; i < spec->jack_count; i++)
        has_headphones |= AC_DEFCFG_DEVICE(hda_widget(codec, spec->jack_pins[i])->config) == AC_JACK_HP_OUT;

    if (has_headphones && has_others)
        error = add_control(spec, "Auto-Mute Mode", 0, 0, auto_mute_info, auto_mute_get, auto_mute_put, NULL);

    codec->unsolicited = jack_changed;
    codec->quiet = generic_quiet;
    pr_info("hda: %s with %u outputs, %u inputs%s\n", codec->name, spec->output_count, spec->input_count,
            spec->digital_pin ? " and a digital output" : "");

    return error;
}
