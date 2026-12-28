/*
 * drums.h - JCB RT8 sample drum engine (0.7.0, Part A).
 *
 * Sixteen sample voices matching the 0.6.0 procedural kit's order,
 * names and channel-10 notes (app.c DV_* / DRUM_NOTES), so songs,
 * the editor rows and muscle memory carry over unchanged. The
 * built-in kit is original procedural synthesis rendered offline
 * to int8 PCM (tools/make_drum_samples.py -> core/drum_samples.h)
 * in the dry, punchy spirit of the mid-80s 8-bit sampled machines
 * (TR-505 feel). No samples from any commercial drum machine.
 * A user kit (below) can replace any subset of the drums; absent
 * drums fall back to the built-in sample.
 *
 * Portable C11, no malloc, no floating point, no libm, no
 * <string.h> (freestanding-safe like the rest of the core).
 * All state is caller-owned: allocate rt8_drums_t statically
 * (~3 KB), never on a small embedded stack.
 *
 * Clean-audio rules carried over from the DX-1 noise fix and the
 * 0.6.0 synth kit: cubic (Catmull-Rom) interpolation, an
 * anti-image one-pole lowpass, DC-mean removal, attack/end
 * micro-fades, monophonic retrigger with a 1.5 ms fade-out of
 * the previous hit, closed hat chokes open hat (~3 ms), real
 * headroom into a gentle limiter (linear below 0.72, ceiling
 * 0.94), tails retire so idle output is exact digital zero.
 * There is deliberately no output crush/quantizer: it chopped
 * decay tails into crackle on the DX-1.
 *
 * Threading: trigger and render are expected on the audio path
 * (as app_render already drains drum_vel[] there). Kit load /
 * replace / clear silence the slots that reference the old data
 * before returning, so the caller may then free or overwrite the
 * old blob; call them while stopped or under the same lock the
 * firmware uses for pattern edits, not concurrently with render.
 */
#ifndef RT8_DRUMS_H
#define RT8_DRUMS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT8_DRUM_VOICES 16
#define RT8_DRUM_DEFAULT_RATE 44100u /* FM-1 render rate */
/* Output full scale for rt8_drums_render_i32(): the same 7.0e6
 * the 0.6.0 app_render used, so the integrator can drop this in
 * where drum_limit()*gain*7000000.0f was. */
#define RT8_DRUM_FULL_SCALE 7000000

/* Voice order: identical to app.c DV_* (0.6.0). */
enum {
    RT8_DV_KICK = 0, RT8_DV_SNARE, RT8_DV_CHAT, RT8_DV_OHAT,
    RT8_DV_CLAP, RT8_DV_RIM, RT8_DV_CRASH, RT8_DV_RIDE,
    RT8_DV_TOML, RT8_DV_TOMM, RT8_DV_TOMH, RT8_DV_CONGA,
    RT8_DV_COWB, RT8_DV_TAMB, RT8_DV_SHAKER, RT8_DV_CLAVE,
    RT8_DV_COUNT
};

/* Where a voice's current sample comes from. */
enum {
    RT8_DRUM_SRC_BUILTIN = 0,
    RT8_DRUM_SRC_KIT = 1,      /* user kit blob */
    RT8_DRUM_SRC_OVERRIDE = 2  /* per-drum replace */
};

/* Per-voice parameters. Defaults (rt8_drums_init) reproduce the
 * 0.6.0 preset balance: level 100 = as designed, pan = the
 * preset pan, tune 0, decay 64 = as designed. */
typedef struct {
    int8_t tune;    /* semitones, -12..+12 (clamped) */
    uint8_t decay;  /* 0..127, 64 = as designed; gates the tail
                       shorter below centre, lets more of the
                       baked tail through above it (a sample
                       cannot ring longer than it is) */
    uint8_t level;  /* 0..127, 100 = preset balance */
    int8_t pan;     /* -64 (left) .. +63 (right), 0 = centre */
} rt8_drum_param_t;

/* ---- User kit blob format ("RT8K", version 1) ----------------------
 *
 * The loader page's spec (tools/rt8-loader.html), agreed
 * byte-for-byte. Explicit little-endian. Signed 8-bit PCM, mono,
 * per-voice rate; 0 = silence.
 *
 *   offset  size  field
 *   0       4     magic 'R','T','8','K'
 *   4       1     version = 1
 *   5       1     drum count = 16
 *   6       2     reserved, must be 0
 *   8       192   16 entries x 12 bytes, in RT8_DV_* order:
 *                   +0 u32 offset of sample data from blob start
 *                   +4 u32 length in samples (= bytes, int8)
 *                   +8 u32 sample rate Hz
 *                 An empty drum is all zero (offset/length/rate)
 *                 and falls back to the built-in sample.
 *   200     ...   sample data (entries may be in any order but
 *                 must not overlap each other or the header)
 *   len-4   4     CRC32 (IEEE, as rt8_crc32) over all preceding
 *                 bytes
 *
 * Limits: blob <= RT8_DRUM_KIT_MAX_BYTES (45,024 - the flash
 * reality: one A/B copy is 0xB000 bytes less the 32-byte file
 * head; about 2.8 s of samples total at 16 kHz, so the storage
 * is the limit, not the processor - playback is lighter than
 * the 0.6.0 synth it replaces). The engine borrows the blob
 * and copies nothing. One drum 4..44,820 samples (the whole
 * room, if it is the only drum), rate 4000..48000 Hz.
 * Validation is strict and total: any bad magic, version,
 * reserved bytes, length, CRC, offset, overlap or rate rejects
 * the whole blob and the previous kit keeps playing. An empty
 * kit (204 bytes, every drum empty) is valid and loading it
 * clears back to all built-in.
 */
#define RT8_DRUM_KIT_VERSION 1
#define RT8_DRUM_KIT_HEADER 200u
#define RT8_DRUM_KIT_MAX_BYTES 45024u
#define RT8_DRUM_SAMPLE_MAX 44820u
#define RT8_DRUM_SAMPLE_MIN 4u
#define RT8_DRUM_RATE_MIN 4000u
#define RT8_DRUM_RATE_MAX 48000u

/* One sounding (or fading) hit. Exposed only because the engine
 * struct is caller-allocated; treat fields as private. */
typedef struct {
    const int8_t *data;   /* borrowed sample data */
    uint32_t len;         /* samples */
    uint32_t pos_q16;     /* play position, Q16 samples */
    uint32_t inc_q16;     /* advance per output frame, Q16 */
    uint32_t env_q31;     /* decay envelope, Q31 (1.0 = 2^31-1) */
    uint32_t env_coeff_q31;
    int32_t dc_q8;        /* DC mean to subtract, Q8 of int8 units */
    int32_t lp_q15;       /* anti-image lowpass state, Q15 signal */
    uint32_t lp_coeff_q15;
    int32_t gain_l_q15, gain_r_q15;
    uint32_t fade_q15;    /* 32768 = full; ramps to 0 when choked */
    uint32_t fade_step_q15; /* per-frame fade decrement, 0 = none */
    uint32_t age;         /* output frames since trigger */
    uint32_t attack_frames; /* attack micro-fade length; longer
                               when crossfading a retrigger */
    uint32_t seq;         /* trigger order, for slot stealing */
    uint8_t voice, active, source, reserved;
} rt8_drum_slot_t;

#define RT8_DRUM_SLOTS 32 /* 16 voices + their fading predecessors */

typedef struct {
    rt8_drum_slot_t slots[RT8_DRUM_SLOTS];
    rt8_drum_param_t param[RT8_DRUM_VOICES];
    /* Borrowed user kit (NULL = built-in only) + per-voice view. */
    const uint8_t *kit;
    uint32_t kit_len;
    uint32_t kit_off[RT8_DRUM_VOICES];
    uint32_t kit_slen[RT8_DRUM_VOICES];
    uint16_t kit_rate[RT8_DRUM_VOICES];
    int32_t kit_dc_q8[RT8_DRUM_VOICES];
    uint8_t kit_present[RT8_DRUM_VOICES];
    /* Per-drum overrides (borrowed; data NULL = none). */
    const int8_t *ovr_data[RT8_DRUM_VOICES];
    uint32_t ovr_len[RT8_DRUM_VOICES];
    uint16_t ovr_rate[RT8_DRUM_VOICES];
    int32_t ovr_dc_q8[RT8_DRUM_VOICES];
    int32_t builtin_dc_q8[RT8_DRUM_VOICES];
    uint32_t output_rate;
    uint32_t next_seq;
    int8_t global_tune;   /* whole kit, semitones -12..+12 */
    uint8_t global_decay; /* whole kit, 0..127, 64 = neutral */
    uint8_t reserved[2];
} rt8_drums_t;

/* ---- Setup --------------------------------------------------------- */

/* Reset to the built-in kit, preset params, no user data.
 * output_rate 0 means 44100; clamped to 8000..96000. */
void rt8_drums_init(rt8_drums_t *d, uint32_t output_rate);

/* Silence every slot immediately (panic/stop). Params and kit
 * are kept. The next render is exact digital zero. */
void rt8_drums_all_off(rt8_drums_t *d);

/* Whole-kit tune/decay, mapping the existing 0.6.0 settings
 * (drum_tune -12..+12, drum_decay 0..127, 64 neutral). They add
 * to the per-voice values; effective tune clamps to +-24
 * semitones, effective decay to 0..127. Out-of-range inputs
 * clamp. Applies to hits triggered after the call. */
void rt8_drums_set_global(rt8_drums_t *d, int tune_semitones,
                          int decay);

/* Per-voice params. set clamps every field; NULL param resets
 * the voice to its preset default. get returns 0 and fills
 * *out, or -1 for a bad voice/NULL. */
int rt8_drums_set_param(rt8_drums_t *d, int voice,
                        const rt8_drum_param_t *p);
int rt8_drums_get_param(const rt8_drums_t *d, int voice,
                        rt8_drum_param_t *out);

/* ---- Names / notes (mirror app.c) ---------------------------------- */

/* "KICK".."CLAVE" (editor spelling; TOM M has no editor row in
 * 0.6.0 but is a real voice on note 47). NULL for a bad voice. */
const char *rt8_drums_voice_name(int voice);

/* Primary channel-10 note per voice (36,38,42,46,... as in
 * DRUM_NOTES, plus 47 for TOM M). -1 for a bad voice. */
int rt8_drums_voice_note(int voice);

/* GM-ish note -> voice, exactly app.c drum_voice_for_note()
 * (aliases included: 35 kick, 40 snare, 44 closed hat, ...).
 * -1 = not a drum we sound. */
int rt8_drums_voice_for_note(uint8_t note);

/* Built-in kit size in bytes (sum of sample data). */
uint32_t rt8_drums_builtin_bytes(void);

/* ---- Trigger / render ---------------------------------------------- */

/* Trigger a voice at velocity 1..127 (0 = ignored, >127 clamps).
 * Monophonic: the previous hit of this voice fades out over
 * 1.5 ms; triggering the closed hat also chokes the open hat
 * over ~3 ms. Returns 0, or -1 for a bad voice/NULL. */
int rt8_drums_trigger(rt8_drums_t *d, int voice, uint8_t vel);

/* Trigger by channel-10 note. Returns the voice triggered,
 * or -1 if the note maps to no drum (or vel == 0). */
int rt8_drums_trigger_note(rt8_drums_t *d, uint8_t note, uint8_t vel);

/* Render n stereo frames into lr[2*n] (interleaved L,R),
 * overwriting it. master_q12 is a Q12 gain (4096 = unity, as
 * app_render) applied after the limiter, so the 0.94 ceiling
 * holds at master <= unity. Idle renders exact zeros. */
void rt8_drums_render_i32(rt8_drums_t *d, int32_t *lr, uint32_t n,
                          uint32_t master_q12);

/* Nonzero while any slot is sounding or fading. */
int rt8_drums_active(const rt8_drums_t *d);

/* ---- User kit ------------------------------------------------------- */

/* Validate a kit blob without loading it (loader pre-check).
 * On success returns 0 and, if present_out is non-NULL, stores
 * how many of the 16 drums the kit provides. -1 = reject. */
int rt8_drums_validate_kit(const uint8_t *blob, uint32_t len,
                           int *present_out);

/* Load a user kit blob. The blob is borrowed, not copied: it
 * must stay alive and unchanged while loaded (flash-mapped or a
 * caller-owned RAM buffer). On success the kit replaces the
 * previous kit, per-drum overrides are cleared (a whole kit
 * means the whole kit), drums absent from the blob fall back to
 * built-in, and slots sounding from old user data are silenced
 * first. Returns the number of drums provided (0..16), or -1
 * if the blob is invalid/oversize - in which case the previous
 * kit and overrides keep playing untouched. An empty kit
 * (0 drums, 204 bytes) loads as a clear: all built-in. */
int rt8_drums_load_kit(rt8_drums_t *d, const uint8_t *blob,
                       uint32_t len);

/* Drop the user kit (overrides are kept). Slots sounding from
 * the kit are silenced first, so the caller may then overwrite
 * or free the blob. */
void rt8_drums_clear_kit(rt8_drums_t *d);

/* Replace one drum with a borrowed int8 sample (mono, rate
 * 4000..48000, 4..44820 samples), overriding kit and built-in
 * for that voice. data NULL or len 0 clears the override back
 * to kit/built-in. The data must stay alive while installed.
 * Slots sounding from the old override are silenced first.
 * Returns 0, or -1 for a bad voice/rate/length (previous
 * override kept). */
int rt8_drums_replace_drum(rt8_drums_t *d, int voice,
                           const int8_t *data, uint32_t len,
                           uint16_t rate);

/* RT8_DRUM_SRC_* for a voice's current sample, -1 bad voice. */
int rt8_drums_voice_source(const rt8_drums_t *d, int voice);

/* How many drums the loaded user kit provides (0 = no kit). */
int rt8_drums_kit_present_count(const rt8_drums_t *d);

/* CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320), as in zlib
 * and rt8_crc32. For kit builders (loader/tests). NULL/0 -> 0. */
uint32_t rt8_drums_crc32(const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* RT8_DRUMS_H */
