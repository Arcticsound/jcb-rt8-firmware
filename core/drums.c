/*
 * drums.c - JCB RT8 sample drum engine. See drums.h.
 *
 * Fixed point throughout (the portable core's no-float rule):
 * signal Q15 (32768 = full scale), play position Q16 samples,
 * envelope Q31. 64-bit intermediates only where a product needs
 * them, and never a 64-bit division: the freestanding FM-1
 * target has no __udivdi3/__divdi3 libcall (the device link
 * fails on one), so every division below is bounded 32-bit
 * (mul_div_u32 splits the multiplier). Per active slot per
 * frame that is a handful of multiplies and no division except
 * in the last ~96 frames of a sample (end fade) and in the
 * limiter when over the knee. Trigger-time math (tune ratio,
 * decay scale, gains) uses short loops and divisions, never
 * the render loop.
 *
 * MIT licensed.
 */
#include "drums.h"
#include "drum_samples.h"

/* Preset balance/pan from the 0.6.0 synth kit (app.c DRUM_LEVEL /
 * DRUM_PAN), so the sample kit sits in a mix like the old one.
 * Level Q15; pan in param units (-64..+63). */
static const uint16_t kPresetLevelQ15[RT8_DRUM_VOICES] = {
    32768, 27853, 13763, 15073, 22938, 18022, 20316, 15729,
    27853, 27853, 27853, 21299, 16384, 13763, 13107, 18022
};
static const int8_t kPresetPan[RT8_DRUM_VOICES] = {
    0, 0, 16, 16, -10, 10, -13, 19,
    -16, 0, 16, -13, 6, 19, -19, 10
};
static const char *const kName[RT8_DRUM_VOICES] = {
    "KICK", "SNARE", "HAT", "OPEN", "CLAP", "RIM", "CRASH",
    "RIDE", "TOM L", "TOM M", "TOM H", "CONGA", "COWB", "TAMB",
    "SHAKER", "CLAVE"
};
/* Primary notes: app.c DRUM_NOTES, with TOM M's 47 in voice
 * order (the editor has no TOM M row; the voice still sounds). */
static const uint8_t kNote[RT8_DRUM_VOICES] = {
    36, 38, 42, 46, 39, 37, 49, 51,
    45, 47, 50, 63, 56, 54, 70, 75
};

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void zero_bytes(void *dst, uint32_t n)
{
    uint8_t *p = (uint8_t *)dst;
    uint32_t i;
    for (i = 0; i < n; i++) p[i] = 0;
}

/* (a * b) / c in 32 bits, for the bounded values used here
 * (a * (b >> 8) and (c - 1) << 8 must fit uint32; every call
 * site is far inside that). Exact. */
static uint32_t mul_div_u32(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t t = a * (b >> 8);
    return ((t / c) << 8) + (((t % c) << 8) + a * (b & 0xFFu)) / c;
}

/* Mean of an int8 sample in Q8, subtracted at playback so a
 * user sample sitting on a DC offset does not thump at the
 * start/end or waste headroom. One scan at load, never render. */
static int32_t dc_of(const int8_t *data, uint32_t len)
{
    int32_t sum = 0;
    uint32_t i;
    if (!data || len == 0) return 0;
    for (i = 0; i < len; i++) sum += data[i];
    /* sum*256/len without a 64-bit divide (see header). */
    return (sum / (int32_t)len) * 256
         + ((sum % (int32_t)len) * 256) / (int32_t)len;
}

/* 2^(semitones/12) in Q16, semitones clamped to +-24. Loop of
 * at most 24 multiplies at trigger time; 69433/65536 is
 * 2^(1/12) to 1.5e-5 relative, inaudible over +-24. */
static uint32_t tune_ratio_q16(int semitones)
{
    uint32_t r = 65536u;
    int i, n;
    semitones = (int)clamp_i32(semitones, -24, 24);
    n = semitones < 0 ? -semitones : semitones;
    for (i = 0; i < n; i++) {
        if (semitones > 0)
            r = (uint32_t)(((uint64_t)r * 69433u) >> 16);
        else    /* 61858/65536 = 2^(-1/12), reciprocal multiply */
            r = (r * 61858u) >> 16;
    }
    return r;
}

/* Decay 0..127 -> time scale 2^((d-64)/32) in Q16 (0.25x at 0,
 * 1x at 64, ~3.9x at 127), the 0.6.0 knob's law. */
static uint32_t decay_scale_q16(int decay)
{
    uint32_t r = 65536u;
    int steps, i, n;
    decay = (int)clamp_i32(decay, 0, 127);
    steps = decay - 64;
    n = steps < 0 ? -steps : steps;
    for (i = 0; i < n; i++) {
        if (steps > 0)
            r = (uint32_t)(((uint64_t)r * 66971u) >> 16);
        else    /* 64132/65536 = 65536/66971, reciprocal */
            r = (r * 64132u) >> 16;
    }
    return r;
}

static void param_default(int voice, rt8_drum_param_t *p)
{
    p->tune = 0;
    p->decay = 64;
    p->level = 100;
    p->pan = kPresetPan[voice];
}

void rt8_drums_init(rt8_drums_t *d, uint32_t output_rate)
{
    int v;
    if (!d) return;
    zero_bytes(d, (uint32_t)sizeof(*d));
    if (output_rate == 0) output_rate = RT8_DRUM_DEFAULT_RATE;
    d->output_rate = (uint32_t)clamp_i32((int32_t)output_rate,
                                         8000, 96000);
    d->next_seq = 1;
    d->global_tune = 0;
    d->global_decay = 64;
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        param_default(v, &d->param[v]);
        d->builtin_dc_q8[v] = dc_of(rt8_drum_builtin[v].data,
                                    rt8_drum_builtin[v].len);
    }
}

void rt8_drums_all_off(rt8_drums_t *d)
{
    int i;
    if (!d) return;
    for (i = 0; i < RT8_DRUM_SLOTS; i++)
        d->slots[i].active = 0;
}

void rt8_drums_set_global(rt8_drums_t *d, int tune_semitones,
                          int decay)
{
    if (!d) return;
    d->global_tune = (int8_t)clamp_i32(tune_semitones, -12, 12);
    d->global_decay = (uint8_t)clamp_i32(decay, 0, 127);
}

int rt8_drums_set_param(rt8_drums_t *d, int voice,
                        const rt8_drum_param_t *p)
{
    rt8_drum_param_t *dst;
    if (!d || voice < 0 || voice >= RT8_DRUM_VOICES) return -1;
    dst = &d->param[voice];
    if (!p) {
        param_default(voice, dst);
        return 0;
    }
    dst->tune = (int8_t)clamp_i32(p->tune, -12, 12);
    dst->decay = (uint8_t)clamp_i32(p->decay, 0, 127);
    dst->level = (uint8_t)clamp_i32(p->level, 0, 127);
    dst->pan = (int8_t)clamp_i32(p->pan, -64, 63);
    return 0;
}

int rt8_drums_get_param(const rt8_drums_t *d, int voice,
                        rt8_drum_param_t *out)
{
    if (!d || !out || voice < 0 || voice >= RT8_DRUM_VOICES)
        return -1;
    *out = d->param[voice];
    return 0;
}

const char *rt8_drums_voice_name(int voice)
{
    if (voice < 0 || voice >= RT8_DRUM_VOICES) return 0;
    return kName[voice];
}

int rt8_drums_voice_note(int voice)
{
    if (voice < 0 || voice >= RT8_DRUM_VOICES) return -1;
    return kNote[voice];
}

/* Exactly app.c drum_voice_for_note(), aliases and all. */
int rt8_drums_voice_for_note(uint8_t note)
{
    switch (note) {
    case 35: case 36: return RT8_DV_KICK;
    case 37: return RT8_DV_RIM;
    case 38: case 40: return RT8_DV_SNARE;
    case 39: return RT8_DV_CLAP;
    case 41: case 43: case 45: return RT8_DV_TOML;
    case 42: case 44: return RT8_DV_CHAT;
    case 47: return RT8_DV_TOMM;
    case 46: return RT8_DV_OHAT;
    case 48: case 50: case 65: case 66: return RT8_DV_TOMH;
    case 49: case 57: return RT8_DV_CRASH;
    case 51: case 53: case 59: case 80: case 81: return RT8_DV_RIDE;
    case 54: return RT8_DV_TAMB;
    case 56: case 67: case 68: return RT8_DV_COWB;
    case 60: case 61: case 62: case 63: case 64:
    case 78: case 79: return RT8_DV_CONGA;
    case 69: case 70: case 73: case 74: return RT8_DV_SHAKER;
    case 75: case 76: case 77: return RT8_DV_CLAVE;
    default: return -1;
    }
}

uint32_t rt8_drums_builtin_bytes(void)
{
    return RT8_DRUM_BUILTIN_BYTES;
}

int rt8_drums_active(const rt8_drums_t *d)
{
    int i;
    if (!d) return 0;
    for (i = 0; i < RT8_DRUM_SLOTS; i++)
        if (d->slots[i].active) return 1;
    return 0;
}

/* ---- Trigger ------------------------------------------------------- */

/* Start (or speed up) a linear fade-out on a slot. Linear, not
 * exponential: a 1.5 ms fade is gone in 1.5 ms, which is what
 * "monophonic retrigger" should mean and what tests can pin. */
static void slot_fade(rt8_drums_t *d, rt8_drum_slot_t *s,
                      uint32_t fade_ms_x10)
{
    uint32_t frames = (d->output_rate * fade_ms_x10) / 10000u;
    uint32_t step;
    if (frames == 0) frames = 1;
    step = 32768u / frames;
    if (step == 0) step = 1;
    if (s->fade_step_q15 == 0 || step > s->fade_step_q15)
        s->fade_step_q15 = step;
}

int rt8_drums_trigger(rt8_drums_t *d, int voice, uint8_t vel)
{
    const rt8_drum_param_t *p;
    const int8_t *data;
    uint32_t len, rate, ratio_q16, inc_q16;
    int32_t dc_q8;
    int source, i, eff_tune, eff_decay;
    rt8_drum_slot_t *slot = 0;
    uint32_t gain_q15, vel_q15, dur_frames, tau_frames;
    uint32_t fc, lp_den, slot_attack = 12u;

    if (!d || voice < 0 || voice >= RT8_DRUM_VOICES || vel == 0)
        return -1;
    if (vel > 127) vel = 127;
    p = &d->param[voice];

    /* Resolve the sample: override > user kit > built-in. */
    if (d->ovr_data[voice]) {
        data = d->ovr_data[voice];
        len = d->ovr_len[voice];
        rate = d->ovr_rate[voice];
        dc_q8 = d->ovr_dc_q8[voice];
        source = RT8_DRUM_SRC_OVERRIDE;
    } else if (d->kit && d->kit_present[voice]) {
        data = (const int8_t *)(d->kit + d->kit_off[voice]);
        len = d->kit_slen[voice];
        rate = d->kit_rate[voice];
        dc_q8 = d->kit_dc_q8[voice];
        source = RT8_DRUM_SRC_KIT;
    } else {
        data = rt8_drum_builtin[voice].data;
        len = rt8_drum_builtin[voice].len;
        rate = rt8_drum_builtin[voice].rate;
        dc_q8 = d->builtin_dc_q8[voice];
        source = RT8_DRUM_SRC_BUILTIN;
    }
    if (!data || len == 0 || rate == 0) return -1;

    /* Monophonic per voice + closed hat chokes open hat: fade
     * the old hit fast instead of stacking copies that comb
     * and crackle (DX-1 / 0.6.0 lesson). */
    {
        int faded_same = 0;
        for (i = 0; i < RT8_DRUM_SLOTS; i++) {
            rt8_drum_slot_t *s = &d->slots[i];
            if (!s->active) continue;
            if (s->voice == (uint8_t)voice) {
                slot_fade(d, s, 15);    /* 1.5 ms */
                faded_same = 1;
            } else if (voice == RT8_DV_CHAT
                       && s->voice == RT8_DV_OHAT)
                slot_fade(d, s, 30);    /* 3 ms choke */
        }
        /* Crossfade a retrigger: the new hit's attack ramp
         * matches the old hit's 1.5 ms fade, so the pair sums
         * to about one hit instead of stacking to ~1.4x. A
         * fresh hit keeps the short 12-frame micro-fade. */
        slot_attack = faded_same
            ? (d->output_rate * 15u) / 10000u : 12u;
        if (slot_attack == 0) slot_attack = 1;
    }

    /* Free slot, else steal the oldest fading, else the oldest. */
    for (i = 0; i < RT8_DRUM_SLOTS; i++)
        if (!d->slots[i].active) { slot = &d->slots[i]; break; }
    if (!slot) {
        for (i = 0; i < RT8_DRUM_SLOTS; i++) {
            rt8_drum_slot_t *s = &d->slots[i];
            if (s->fade_step_q15
                && (!slot || s->seq < slot->seq))
                slot = s;
        }
    }
    if (!slot) {
        slot = &d->slots[0];
        for (i = 1; i < RT8_DRUM_SLOTS; i++)
            if (d->slots[i].seq < slot->seq) slot = &d->slots[i];
    }
    zero_bytes(slot, (uint32_t)sizeof(*slot));

    eff_tune = (int)p->tune + (int)d->global_tune;
    ratio_q16 = tune_ratio_q16(eff_tune);
    inc_q16 = mul_div_u32(rate, ratio_q16, d->output_rate);
    if (inc_q16 == 0) inc_q16 = 1;

    /* Headroom: a full hit peaks near 0.58 of full scale (times
     * preset balance), so kick+snare+hat together stay under
     * the limiter knee. Velocity curve as 0.6.0:
     * (v/127) * (0.35 + 0.65*v/127). */
    vel_q15 = mul_div_u32((uint32_t)vel * (4445u + 65u * vel),
                          32768u, 1612900u);
    gain_q15 = 19005u;                              /* 0.58 Q15 */
    gain_q15 = (gain_q15 * kPresetLevelQ15[voice]) >> 15;
    gain_q15 = gain_q15 * p->level / 100u;
    gain_q15 = (uint32_t)(((uint64_t)gain_q15 * vel_q15) >> 15);
    if (gain_q15 > 30000u) gain_q15 = 30000u;

    slot->data = data;
    slot->len = len;
    slot->pos_q16 = 0;
    slot->inc_q16 = inc_q16;
    slot->dc_q8 = dc_q8;
    slot->voice = (uint8_t)voice;
    slot->source = (uint8_t)source;
    slot->active = 1;
    slot->seq = d->next_seq++;
    slot->fade_q15 = 32768u;
    slot->fade_step_q15 = 0;
    slot->attack_frames = slot_attack;
    /* Pan law as 0.6.0: opposite side dips by up to 55%. */
    slot->gain_l_q15 = (int32_t)gain_q15;
    slot->gain_r_q15 = (int32_t)gain_q15;
    if (p->pan > 0)
        slot->gain_l_q15 = (int32_t)(gain_q15
            * (32768u - 18022u * (uint32_t)p->pan / 64u) >> 15);
    else if (p->pan < 0)
        slot->gain_r_q15 = (int32_t)(gain_q15
            * (32768u - 18022u * (uint32_t)(-p->pan) / 64u) >> 15);

    /* Decay envelope: tau = sounding duration * decay scale *
     * 1.25, so at centre the sample's own decay leads and the
     * envelope only trims the last stretch; below centre it
     * gates audibly shorter, above centre more tail survives.
     * coeff = exp(-1/tau_frames) ~= 1 - 1/tau_frames in Q31. */
    eff_decay = (int)p->decay + (int)d->global_decay - 64;
    /* len / inc, in output frames (inc is Q16 samples/frame). */
    dur_frames = mul_div_u32(len, 65536u, inc_q16);
    tau_frames = (uint32_t)(((uint64_t)dur_frames
                             * decay_scale_q16(eff_decay)) >> 16);
    tau_frames = tau_frames * 5u / 4u;
    if (tau_frames < 16u) tau_frames = 16u;
    slot->env_q31 = 0x7FFFFFFFu;
    slot->env_coeff_q31 = 0x7FFFFFFFu - 0x80000000u / tau_frames;

    /* Anti-image lowpass at half the sounding rate: a 16 kHz
     * sample upsampled to 44.1 kHz otherwise sprays staircase
     * images above its bandwidth as fizz. */
    fc = (rate * (ratio_q16 >> 10)) >> 7;  /* rate*ratio/2^17 */
    if (fc > 18000u) fc = 18000u;
    lp_den = d->output_rate * 1000u / 6283u;  /* sr / 2pi */
    slot->lp_coeff_q15 = 32768u * fc / (fc + lp_den);
    slot->lp_q15 = 0;
    return 0;
}

int rt8_drums_trigger_note(rt8_drums_t *d, uint8_t note, uint8_t vel)
{
    int v = rt8_drums_voice_for_note(note);
    if (v < 0 || vel == 0) return -1;
    return rt8_drums_trigger(d, v, vel) == 0 ? v : -1;
}

/* ---- Render -------------------------------------------------------- */

/* Gentle limiter, same shape as 0.6.0/DX-1: linear below the
 * 0.72 knee, easing to a 0.94 ceiling. Input/output Q15. */
static int32_t limit_q15(int64_t x)
{
    const int32_t knee = 23593;   /* 0.72 * 32768 */
    const uint32_t span = 7209;   /* 0.22 * 32768 */
    int64_t ax = x < 0 ? -x : x;
    uint32_t d, y;
    if (ax <= knee) return (int32_t)x;
    d = (uint32_t)(ax - knee);
    /* Past 64 spans the curve is within 0.4% of its ceiling;
     * clamping d there keeps span*d in 32 bits. */
    if (d > span * 64u) d = span * 64u;
    y = (uint32_t)knee + span * d / (span + d);
    return x < 0 ? -(int32_t)y : (int32_t)y;
}

static int32_t sample_at(const rt8_drum_slot_t *s, uint32_t idx)
{
    if (idx >= s->len) idx = s->len - 1;
    return (int32_t)s->data[idx] * 256 - s->dc_q8;  /* Q15 signal */
}

/* One frame of one slot, Q15 mono before pan gains. */
static int32_t slot_next(rt8_drums_t *d, rt8_drum_slot_t *s)
{
    uint32_t idx = s->pos_q16 >> 16;
    int64_t y;
    if (idx >= s->len) {
        s->active = 0;
        return 0;
    }
    {
        /* Catmull-Rom cubic: linear interpolation of a low-rate
         * sample leaves audible imaging grit on hats/cymbals. */
        int32_t f = (int32_t)((s->pos_q16 & 0xFFFFu) >> 1); /* Q15 */
        int32_t y0 = sample_at(s, idx > 0 ? idx - 1 : 0);
        int32_t y1 = sample_at(s, idx);
        int32_t y2 = sample_at(s, idx + 1);
        int32_t y3 = sample_at(s, idx + 2);
        int64_t a = (int64_t)y2 - y0;
        int64_t b = 2 * (int64_t)y0 - 5 * (int64_t)y1
                  + 4 * (int64_t)y2 - y3;
        int64_t c = 3 * ((int64_t)y1 - y2) + y3 - y0;
        int64_t t = b + (((int64_t)f * c) >> 15);
        t = a + (((int64_t)f * t) >> 15);
        y = y1 + (((int64_t)f * t) >> 16);
    }
    if (y > 36864) y = 36864;         /* bound cubic overshoot */
    if (y < -36864) y = -36864;
    /* Anti-image lowpass. */
    s->lp_q15 += (int32_t)(((int64_t)s->lp_coeff_q15
                            * (y - s->lp_q15)) >> 15);
    y = s->lp_q15;
    /* Attack micro-fade (~0.27 ms at 44.1 kHz, or the 1.5 ms
     * retrigger crossfade): stepping from silence straight to
     * a transient in one frame clicks. */
    if (s->age < s->attack_frames)
        y = y * (int32_t)s->age / (int32_t)s->attack_frames;
    /* End micro-fade over the last ~96 output frames, so a
     * sample cut mid-tail lands on zero instead of thumping. */
    {
        uint32_t remaining = (s->len << 16) - s->pos_q16;
        uint32_t fade_len = s->inc_q16 * 96u;
        if (remaining < fade_len && fade_len > 0) {
            while (fade_len > 32768u) {
                fade_len >>= 1;
                remaining >>= 1;
            }
            y = y * (int32_t)remaining / (int32_t)fade_len;
        }
    }
    y = (y * (int64_t)s->env_q31) >> 31;
    if (s->fade_q15 < 32768u)
        y = (y * (int64_t)s->fade_q15) >> 15;

    /* Advance state. */
    s->pos_q16 += s->inc_q16;
    s->env_q31 = (uint32_t)(((uint64_t)s->env_q31
                             * s->env_coeff_q31) >> 31);
    s->age++;
    if (s->fade_step_q15) {
        if (s->fade_q15 <= s->fade_step_q15) {
            s->fade_q15 = 0;
            s->active = 0;      /* faded out: exact silence */
        } else {
            s->fade_q15 -= s->fade_step_q15;
        }
    } else if (s->env_q31 < (0x80000000u >> 10)) {
        /* Tail below -60 dB: fade the rest out over 1.5 ms and
         * retire, instead of running inaudibly to sample end. */
        slot_fade(d, s, 15);
    }
    if ((s->pos_q16 >> 16) >= s->len)
        s->active = 0;
    return (int32_t)y;
}

/* Q15 -> full scale * master, 32-bit only: 7000000/32768 is
 * exactly 109375/512, and |x| <= 30802 keeps x*109375 in u32. */
static int32_t scale_out(int32_t x, uint32_t master_q12)
{
    uint32_t mag = x < 0 ? (uint32_t)-x : (uint32_t)x;
    uint32_t t = (mag * 109375u) >> 9;
    if (master_q12 != 4096u)
        t = mul_div_u32(t, master_q12, 4096u);
    return x < 0 ? -(int32_t)t : (int32_t)t;
}

void rt8_drums_render_i32(rt8_drums_t *d, int32_t *lr, uint32_t n,
                          uint32_t master_q12)
{
    uint32_t i;
    int v, any = 0;
    if (!lr || n == 0) return;
    if (!d) {
        for (i = 0; i < 2u * n; i++) lr[i] = 0;
        return;
    }
    if (master_q12 > 16384u) master_q12 = 16384u;
    for (v = 0; v < RT8_DRUM_SLOTS; v++)
        if (d->slots[v].active) { any = 1; break; }
    if (!any) {                 /* idle: exact digital zero */
        for (i = 0; i < 2u * n; i++) lr[i] = 0;
        return;
    }
    for (i = 0; i < n; i++) {
        int64_t mix_l = 0, mix_r = 0;
        int32_t out_l, out_r;
        for (v = 0; v < RT8_DRUM_SLOTS; v++) {
            rt8_drum_slot_t *s = &d->slots[v];
            int32_t c;
            if (!s->active) continue;
            c = slot_next(d, s);
            mix_l += ((int64_t)c * s->gain_l_q15) >> 15;
            mix_r += ((int64_t)c * s->gain_r_q15) >> 15;
        }
        out_l = limit_q15(mix_l);
        out_r = limit_q15(mix_r);
        lr[2u * i] = scale_out(out_l, master_q12);
        lr[2u * i + 1] = scale_out(out_r, master_q12);
    }
}

/* ---- User kit ------------------------------------------------------ */

uint32_t rt8_drums_crc32(const uint8_t *buf, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu, i;
    int k;
    if (!buf || len == 0) return 0;
    for (i = 0; i < len; i++) {
        crc ^= buf[i];
        for (k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)
                                -(int32_t)(crc & 1u));
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Parse + fully validate a kit blob. On success fills the
 * per-voice arrays (any may be NULL) and returns the number of
 * drums present; -1 rejects. Nothing outside the blob is read:
 * every offset/length is range-checked before use, entries must
 * not overlap each other, the header, or the CRC trailer. */
static int kit_parse(const uint8_t *blob, uint32_t len,
                     uint32_t *off, uint32_t *slen, uint16_t *rate)
{
    int v, w, present = 0;
    if (!blob || len < RT8_DRUM_KIT_HEADER + 4u
        || len > RT8_DRUM_KIT_MAX_BYTES)
        return -1;
    if (blob[0] != 'R' || blob[1] != 'T' || blob[2] != '8'
        || blob[3] != 'K')
        return -1;
    if (blob[4] != RT8_DRUM_KIT_VERSION
        || blob[5] != RT8_DRUM_VOICES
        || rd16(blob + 6) != 0)         /* reserved */
        return -1;
    if (rt8_drums_crc32(blob, len - 4u) != rd32(blob + len - 4u))
        return -1;
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        const uint8_t *e = blob + 8 + 12 * v;
        uint32_t o = rd32(e), l = rd32(e + 4), r = rd32(e + 8);
        if (l == 0) {                   /* empty: all zero */
            if (o != 0 || r != 0) return -1;
            if (off) { off[v] = 0; slen[v] = 0; rate[v] = 0; }
            continue;
        }
        if (l < RT8_DRUM_SAMPLE_MIN || l > RT8_DRUM_SAMPLE_MAX
            || r < RT8_DRUM_RATE_MIN || r > RT8_DRUM_RATE_MAX
            || o < RT8_DRUM_KIT_HEADER
            || o > len - 4u || l > (len - 4u) - o)
            return -1;
        present++;
        if (off) { off[v] = o; slen[v] = l; rate[v] = (uint16_t)r; }
    }
    /* No two present entries may overlap. */
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        const uint8_t *ev = blob + 8 + 12 * v;
        uint32_t ov = rd32(ev), lv = rd32(ev + 4);
        if (lv == 0) continue;
        for (w = v + 1; w < RT8_DRUM_VOICES; w++) {
            const uint8_t *ew = blob + 8 + 12 * w;
            uint32_t ow = rd32(ew), lw = rd32(ew + 4);
            if (lw == 0) continue;
            if (ov < ow + lw && ow < ov + lv) return -1;
        }
    }
    return present;
}

int rt8_drums_validate_kit(const uint8_t *blob, uint32_t len,
                           int *present_out)
{
    int present = kit_parse(blob, len, 0, 0, 0);
    if (present < 0) return -1;
    if (present_out) *present_out = present;
    return 0;
}

/* Silence slots sounding from a given source (voice < 0 = all
 * voices), so their borrowed data is unreferenced on return. */
static void silence_source(rt8_drums_t *d, int source, int voice)
{
    int i;
    for (i = 0; i < RT8_DRUM_SLOTS; i++) {
        rt8_drum_slot_t *s = &d->slots[i];
        if (s->active && s->source == (uint8_t)source
            && (voice < 0 || s->voice == (uint8_t)voice))
            s->active = 0;
    }
}

int rt8_drums_load_kit(rt8_drums_t *d, const uint8_t *blob,
                       uint32_t len)
{
    uint32_t off[RT8_DRUM_VOICES], slen[RT8_DRUM_VOICES];
    uint16_t rate[RT8_DRUM_VOICES];
    int present, v;
    if (!d) return -1;
    present = kit_parse(blob, len, off, slen, rate);
    if (present < 0) return -1;    /* invalid: previous kit */
                                   /* and overrides untouched */
    if (present == 0) {            /* empty kit = clear */
        silence_source(d, RT8_DRUM_SRC_KIT, -1);
        silence_source(d, RT8_DRUM_SRC_OVERRIDE, -1);
        rt8_drums_clear_kit(d);
        for (v = 0; v < RT8_DRUM_VOICES; v++) {
            d->ovr_data[v] = 0;
            d->ovr_len[v] = 0;
            d->ovr_rate[v] = 0;
            d->ovr_dc_q8[v] = 0;
        }
        return 0;
    }
    silence_source(d, RT8_DRUM_SRC_KIT, -1);
    silence_source(d, RT8_DRUM_SRC_OVERRIDE, -1);
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        d->kit_off[v] = off[v];
        d->kit_slen[v] = slen[v];
        d->kit_rate[v] = rate[v];
        d->kit_present[v] = slen[v] > 0;
        d->kit_dc_q8[v] = slen[v]
            ? dc_of((const int8_t *)(blob + off[v]), slen[v]) : 0;
        d->ovr_data[v] = 0;        /* whole kit clears overrides */
        d->ovr_len[v] = 0;
        d->ovr_rate[v] = 0;
        d->ovr_dc_q8[v] = 0;
    }
    d->kit = blob;
    d->kit_len = len;
    return present;
}

void rt8_drums_clear_kit(rt8_drums_t *d)
{
    int v;
    if (!d) return;
    silence_source(d, RT8_DRUM_SRC_KIT, -1);
    d->kit = 0;
    d->kit_len = 0;
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        d->kit_off[v] = 0;
        d->kit_slen[v] = 0;
        d->kit_rate[v] = 0;
        d->kit_present[v] = 0;
        d->kit_dc_q8[v] = 0;
    }
}

int rt8_drums_replace_drum(rt8_drums_t *d, int voice,
                           const int8_t *data, uint32_t len,
                           uint16_t rate)
{
    if (!d || voice < 0 || voice >= RT8_DRUM_VOICES) return -1;
    if (!data || len == 0) {            /* clear the override */
        silence_source(d, RT8_DRUM_SRC_OVERRIDE, voice);
        d->ovr_data[voice] = 0;
        d->ovr_len[voice] = 0;
        d->ovr_rate[voice] = 0;
        d->ovr_dc_q8[voice] = 0;
        return 0;
    }
    if (len < RT8_DRUM_SAMPLE_MIN || len > RT8_DRUM_SAMPLE_MAX
        || rate < RT8_DRUM_RATE_MIN || rate > RT8_DRUM_RATE_MAX)
        return -1;                      /* previous kept */
    silence_source(d, RT8_DRUM_SRC_OVERRIDE, voice);
    d->ovr_data[voice] = data;
    d->ovr_len[voice] = len;
    d->ovr_rate[voice] = rate;
    d->ovr_dc_q8[voice] = dc_of(data, len);
    return 0;
}

int rt8_drums_voice_source(const rt8_drums_t *d, int voice)
{
    if (!d || voice < 0 || voice >= RT8_DRUM_VOICES) return -1;
    if (d->ovr_data[voice]) return RT8_DRUM_SRC_OVERRIDE;
    if (d->kit && d->kit_present[voice]) return RT8_DRUM_SRC_KIT;
    return RT8_DRUM_SRC_BUILTIN;
}

int rt8_drums_kit_present_count(const rt8_drums_t *d)
{
    int v, n = 0;
    if (!d || !d->kit) return 0;
    for (v = 0; v < RT8_DRUM_VOICES; v++)
        if (d->kit_present[v]) n++;
    return n;
}
