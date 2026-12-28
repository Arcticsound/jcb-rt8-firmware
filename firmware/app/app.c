/*
 * app.c - JCB RT8 MIDI Recorder firmware app on fm1-base.
 *
 * An 8-track MIDI loop recorder in the spirit of the Alesis MMT-8,
 * built for stability: almost no DSP (a metronome click and a
 * sample drum kit for channel-10 tracks - original built-in
 * sounds, or John's own imported samples; playing samples is
 * lighter work than the synth kit it replaced), no malloc,
 * every buffer static. The sequencer core is rt8.c (synced
 * from ../../core); this file is panel, screen, MIDI, clock and
 * flash around it. Controls are documented in ../README.md and in
 * the install kit's README-WINDOWS.txt.
 *
 * Timing: app_tick_fast (10 kHz) polls MIDI in, advances the
 * pattern tick by tick (96 PPQN), fires notes, and sends MIDI
 * clock by plat_midi_rt. Pattern edits from the main loop that
 * could tear a scan (quantize, clear, undo, snapshot) run under
 * plat_lock; structural edits (bars, time, slot) need a stop.
 * Flash writes happen only while stopped (autosave on stop), so
 * an erase can never stall playback.
 *
 * MIT licensed.
 */
#include "app.h"
#include "rt8.h"
#include "drums.h"
#include "logo.h"
#include "fastmath.h"

/* No string.h on the freestanding target: memset/memcpy are already
 * declared by the unity context before app.c (as in MIRAGE-1). */
/* The platform libc has memcpy/memset but no memmove, which the
 * core's sorted insert uses. Bounded, overlap-safe. */
void *memmove(void *dst, const void *src, unsigned long n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    unsigned long i;
    if (d == s || n == 0) return dst;
    if (d < s) {
        for (i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}
static int rt_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
static void rt_fmt_int(char *out, int32_t v)
{
    char tmp[12];
    int n = 0, o = 0;
    uint32_t a = v < 0 ? (uint32_t)-v : (uint32_t)v;
    if (a == 0) tmp[n++] = '0';
    while (a) { tmp[n++] = (char)('0' + a % 10); a /= 10; }
    if (v < 0) out[o++] = '-';
    while (n) out[o++] = tmp[--n];
    out[o] = 0;
}
static void rt_fmt_cat(char *out, const char *s)
{
    int i = 0;
    while (out[i]) i++;
    while (*s) out[i++] = *s++;
    out[i] = 0;
}
static void rt_fmt_cat_int(char *out, int32_t v)
{
    char tmp[12];
    rt_fmt_int(tmp, v);
    rt_fmt_cat(out, tmp);
}
/* "120.0" from bpm_x10 */
static void rt_fmt_bpm(char *out, int32_t bpm_x10)
{
    rt_fmt_int(out, bpm_x10 / 10);
    rt_fmt_cat(out, ".");
    rt_fmt_cat_int(out, bpm_x10 % 10);
}
static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ------------------------------------------------------------------ */
/* Settings (OBJ_SETTINGS) and pattern slots (flash A/B files)         */
/* ------------------------------------------------------------------ */

#define SET_MAGIC 0x52543853u /* "RT8S" */
enum { TIME_44, TIME_34, TIME_68 };
enum { CLICK_OFF, CLICK_COUNT, CLICK_ON };
typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t slot;          /* 0..7 */
    uint8_t clock_ext;     /* 0 INT, 1 EXT */
    uint8_t countin_on;
    uint8_t click_mode;    /* CLICK_* */
    uint8_t click_vol;     /* 0..100 */
    uint8_t thru_on;
    uint8_t replace_mode;  /* 0 overdub, 1 replace */
    uint8_t quant_grid;    /* RT8_Q_* */
    uint8_t quant_strength;/* 0..100 */
    uint8_t quant_on_rec;
    uint8_t drums_on;
    uint8_t step_entry_on;
    uint8_t time_sig;      /* TIME_* */
    uint8_t selected;      /* track 0..7 */
    int8_t octave;         /* -2..+2 */
    uint8_t ed_follow;     /* editor window follows playhead;
                              was rsv[0] in 0.1.0/0.2.0 (0=off) */
    uint8_t usb_host_on;   /* USB port hosts the other FM-1/gear;
                              was rsv in 0.1.0-0.3.0 (0=off) */
    uint8_t ble_on;        /* Bluetooth MIDI radio (0.4.0+) */
    uint8_t ble_auto;      /* reconnect to ble_name by itself */
    char ble_name[21];     /* the other unit, as it named itself */
    uint8_t rsv2[3];
    int8_t drum_tune;      /* 0.6.0: whole kit, -12..+12 semitones;
                              appended, older records load short */
    uint8_t drum_decay;    /* 0.6.0: 0..127, 64 = as designed */
} settings_t;
static settings_t set;
static int settings_dirty;

static void settings_defaults(void)
{
    memset(&set, 0, sizeof(set));
    set.magic = SET_MAGIC;
    set.version = 1;
    set.slot = 0;
    set.clock_ext = 0;
    set.countin_on = 1;
    set.click_mode = CLICK_ON;
    set.click_vol = 70;
    set.thru_on = 1;
    set.replace_mode = 0;
    set.quant_grid = RT8_Q_16;
    set.quant_strength = 100;
    set.quant_on_rec = 0;
    set.drums_on = 1;
    set.step_entry_on = 0;
    set.time_sig = TIME_44;
    set.selected = 0;
    set.octave = 0;
    set.ed_follow = 1;
    set.usb_host_on = 0;
    set.ble_on = 0;
    set.ble_auto = 0;
    set.ble_name[0] = 0;
    set.drum_tune = 0;
    set.drum_decay = 64;
}
static void settings_load(void)
{
    /* Older builds saved a shorter record (22 bytes to 0.3.0);
     * load what is there over the defaults, so settings and the
     * song slot survive an update. */
    settings_t tmp;
    int n;
    settings_defaults();
    memset(&tmp, 0, sizeof(tmp));
    n = plat_store_load(OBJ_SETTINGS, &tmp, sizeof(tmp));
    if (n >= 22 && tmp.magic == SET_MAGIC && tmp.version == 1) {
        memcpy(&set, &tmp, n < (int)sizeof(set) ? (uint32_t)n
                                                : sizeof(set));
        /* Records saved before 0.6.0 end before the drum fields:
         * keep the defaults instead of the zeroes in tmp. */
        if (n < (int)sizeof(set)) {
            set.drum_tune = 0;
            set.drum_decay = 64;
        }
    }
    if (set.drum_tune < -12 || set.drum_tune > 12)
        set.drum_tune = 0;
    if (set.drum_decay > 127)
        set.drum_decay = 64;
    if (set.magic != SET_MAGIC || set.version != 1
        || set.slot > 7 || set.clock_ext > 1 || set.countin_on > 1
        || set.click_mode > CLICK_ON || set.click_vol > 100
        || set.thru_on > 1 || set.replace_mode > 1
        || set.quant_grid > RT8_Q_16T || set.quant_strength > 100
        || set.quant_on_rec > 1 || set.drums_on > 1
        || set.step_entry_on > 1 || set.time_sig > TIME_68
        || set.selected > 7 || set.octave < -2 || set.octave > 2
        || set.ed_follow > 1 || set.usb_host_on > 1
        || set.ble_on > 1 || set.ble_auto > 1)
        settings_defaults();
    settings_dirty = 0;
}
/* Bluetooth at power-on, as John left it (APP_BLE_AT_BOOT in
 * app.h; called before app_init, so read the saved record's
 * head directly: magic at 0, ble_on at byte 22). */
int rt8_ble_at_boot(void)
{
    uint8_t head[23];
    if (plat_store_head(OBJ_SETTINGS, head, sizeof(head))
            != (int)sizeof(head))
        return 0;
    if (head[0] != 'S' || head[1] != 'T' || head[2] != '8'
        || head[3] != 'R')
        return 0;               /* SET_MAGIC little-endian */
    return head[22] == 1;
}
static void settings_save(void)
{
    if (plat_store_save(OBJ_SETTINGS, &set, sizeof(set)) == 0)
        settings_dirty = 0;
}

/* Pattern slots: 8 plat_file_t A/B pairs in the main data area.
 * Each copy is 16 KiB (room 16352 B after the file head, about
 * 2,000 notes); A/B + the file head's CRC and rt8_serialize's own
 * CRC make a torn write fall back to the older copy. The range
 * 0x97000..0xD7000 stays clear of the panel calibration store
 * (0xDC000), the update staging (0xE0000) and the settings store
 * (0xFC000), and out of the XDATA windows whose sectors the update
 * loader scans for its own records. Note this is the same flash
 * MIRAGE-1 keeps its user bank in: saving RT8 songs can erase a
 * MIRAGE-1 bank and vice versa (the kit README warns John). */
#define SLOT_COUNT 8
#define SLOT_BYTES 0x4000u
#define SLOT_ROOM (SLOT_BYTES - PLAT_FILE_HEAD)
static const plat_file_t slot_files[SLOT_COUNT] = {
    {0x97000u, 0x9B000u, SLOT_BYTES}, {0x9F000u, 0xA3000u, SLOT_BYTES},
    {0xA7000u, 0xAB000u, SLOT_BYTES}, {0xAF000u, 0xB3000u, SLOT_BYTES},
    {0xB7000u, 0xBB000u, SLOT_BYTES}, {0xBF000u, 0xC3000u, SLOT_BYTES},
    {0xC7000u, 0xCB000u, SLOT_BYTES}, {0xCF000u, 0xD3000u, SLOT_BYTES},
};

/* Drum kit (0.7.0): one plat_file_t A/B pair in XDATA1 (the
 * 92 KiB window above the update staging, 0xE5000..0xFBFFF).
 * Each copy is 0xB000 bytes; less the 32-byte file head the
 * room is exactly the 45,024-byte kit cap. Songs (0x97000..
 * 0xD7000), panel calibration (0xDC000), BLE (0xDE000), update
 * staging (0xE0000..0xE4FFF) and settings (0xFC000) are all
 * clear of it, so sending a kit touches nothing else. The
 * engine borrows the flash pointer - no RAM copy of the kit.
 * XDATA1 rule: the update loader scans these sectors for its
 * own records ("AT" at bytes 0xF06..0xF07 of a 4 KiB sector)
 * and clears one it finds in place, so a kit whose bytes would
 * read "AT" there (blob offset 0xF06-32, then every 4096) is
 * refused before anything is written; the loader page checks
 * first and says so in plain words. */
#define KIT_BYTES 0xB000u
#define KIT_ROOM (KIT_BYTES - PLAT_FILE_HEAD)  /* 45,024 */
static const plat_file_t kit_file = {0xE5000u, 0xF0000u, KIT_BYTES};
static rt8_drums_t drums;              /* sample engine (~3 KB) */
static volatile int kit_swapping;      /* no new hits mid-swap */
static uint8_t empty_kit[204];         /* all built-in, for read */
static int empty_kit_ready;

static void kit_make_empty(void)
{
    uint32_t crc;
    if (empty_kit_ready) return;
    memset(empty_kit, 0, sizeof(empty_kit));
    empty_kit[0] = 'R'; empty_kit[1] = 'T';
    empty_kit[2] = '8'; empty_kit[3] = 'K';
    empty_kit[4] = 1; empty_kit[5] = 16;
    crc = rt8_drums_crc32(empty_kit, 200);
    empty_kit[200] = (uint8_t)crc;
    empty_kit[201] = (uint8_t)(crc >> 8);
    empty_kit[202] = (uint8_t)(crc >> 16);
    empty_kit[203] = (uint8_t)(crc >> 24);
    empty_kit_ready = 1;
}
/* The kit in flash, if it is a good one: bytes, else 0. */
static uint32_t kit_flash_size(const uint8_t **data_out)
{
    int n = plat_file_size(&kit_file);
    const uint8_t *data = n > 0 ? plat_file_data(&kit_file) : 0;
    if (n <= 0 || !data
        || rt8_drums_validate_kit(data, (uint32_t)n, 0) != 0) {
        if (data_out) *data_out = 0;
        return 0;
    }
    if (data_out) *data_out = data;
    return (uint32_t)n;
}
/* Point the engine at the flash kit (or built-in if none/bad).
 * Returns drums provided by the kit, 0 = all built-in. */
static int kit_load_from_flash(void)
{
    const uint8_t *data;
    uint32_t n = kit_flash_size(&data);
    int present = 0;
    kit_swapping = 1;
    if (n && rt8_drums_load_kit(&drums, data, n) >= 0)
        present = rt8_drums_kit_present_count(&drums);
    else
        rt8_drums_clear_kit(&drums);
    kit_swapping = 0;
    return present;
}
/* Would this blob read "AT" at a sector's 0xF06 once the
 * 32-byte file head is in front of it? (See kit_file above.) */
static int kit_flash_clash(const uint8_t *blob, uint32_t n)
{
    uint32_t p;
    for (p = 0xF06u - PLAT_FILE_HEAD; p + 1 < n; p += 0x1000u)
        if (blob[p] == 'A' && blob[p + 1] == 'T') return 1;
    return 0;
}

/* Big state in the RAM pool (pattern/undo/scratch ~33 KB each). */
static PLAT_POOL rt8_pattern_t pattern;
static PLAT_POOL rt8_undo_t undo;
static PLAT_POOL rt8_pattern_t scratch;
static PLAT_POOL uint8_t serial_buf[RT8_SERIAL_MAX];
static PLAT_POOL uint8_t kit_buf[KIT_ROOM]; /* kit receive staging;
                                              pool was 273,116 of
                                              344,064, so it fits */
static PLAT_POOL rt8_rec_t rec_state[RT8_TRACKS];
/* Controller state we have sent per track, so stop/mute/delete
 * can always put the pedal up and the bend back to center:
 * no stuck sustain, ever. -1 = nothing sent / unknown. */
static int16_t pedal_sent[RT8_TRACKS];
static int16_t bend_sent[RT8_TRACKS];
/* Live input state while recording (for closing a take cleanly). */
static int live_pedal_down;
static uint16_t live_bend = RT8_BEND_CENTER;
static int pattern_dirty;
static int autosave_pending;
static int save_result;   /* 0 ok, -1 flash, -2 too big for slot */
static int load_result;   /* 0 loaded, 1 empty slot, -1 bad data */
static uint32_t plen;     /* pattern ticks, cached */

static void pattern_changed(void)
{
    plen = rt8_pattern_ticks(&pattern);
    if (plen == 0) plen = RT8_PPQN * 4;
    pattern_dirty = 1;
}

/* Serialize the live pattern into serial_buf; bytes or 0. */
static uint32_t serialize_live(void)
{
    return rt8_serialize(&pattern, serial_buf, sizeof(serial_buf));
}

static int save_slot(int slot)
{
    uint32_t n = serialize_live();
    if (n == 0 || n > SLOT_ROOM) {
        save_result = -2;
        return -2;
    }
    if (plat_file_begin(&slot_files[slot], n) != 0
        || plat_file_write(&slot_files[slot], 0, serial_buf, n) != 0
        || plat_file_commit(&slot_files[slot], n,
                            rt8_crc32(serial_buf, n)) != 0) {
        save_result = -1;
        return -1;
    }
    save_result = 0;
    if (slot == set.slot)
        pattern_dirty = 0;
    settings_save();
    return 0;
}

static int load_slot(int slot)
{
    int n = plat_file_size(&slot_files[slot]);
    const uint8_t *data = n > 0 ? plat_file_data(&slot_files[slot]) : 0;
    if (n <= 0 || !data) {
        rt8_pattern_init(&pattern);
        load_result = 1;
    } else if (rt8_deserialize(&pattern, data, (uint32_t)n) != 0) {
        rt8_pattern_init(&pattern);
        load_result = -1;
    } else {
        load_result = 0;
    }
    /* The settings' time signature and the pattern's beats agree
     * after a load: trust the pattern (6/8 is stored as 3 beats). */
    if (load_result == 0) {
        if (pattern.beats_per_bar == 3 && set.time_sig == TIME_44)
            set.time_sig = TIME_34;
        else if (pattern.beats_per_bar == 4)
            set.time_sig = TIME_44;
    }
    /* 0.2.0: track 8 is the drum track. Songs saved by 0.1.0 have
     * it on channel 8; if it is still empty there, move it to the
     * drum channel so drums are findable without setup. A track 8
     * with notes on it is left exactly as John saved it. */
    if (pattern.tracks[7].count == 0
        && pattern.tracks[7].channel == 7)
        pattern.tracks[7].channel = 9;
    undo.valid = 0;
    {
        int i;
        for (i = 0; i < RT8_TRACKS; i++) {
            pedal_sent[i] = 0;
            bend_sent[i] = RT8_BEND_CENTER;
        }
    }
    plen = rt8_pattern_ticks(&pattern);
    if (plen == 0) plen = RT8_PPQN * 4;
    pattern_dirty = 0;
    return load_result;
}

/* ------------------------------------------------------------------ */
/* Transport, clock, playback                                          */
/* ------------------------------------------------------------------ */

enum { PAGE_LOGO, PAGE_TRACKS, PAGE_SETUP, PAGE_EDITOR,
       PAGE_MIXER };
static int page = PAGE_LOGO;
static int redraw = 1;
static char msg[2][28];
static uint32_t msg_until;

enum { TR_STOPPED, TR_COUNTIN, TR_PLAYING };
static volatile int transport = TR_STOPPED;
static volatile int rec_on;        /* REC pressed: record when playing */
static volatile int recording;     /* actually capturing right now */
static volatile uint32_t abs_tick; /* ticks since pattern start */
static volatile uint32_t countin_pos;
static uint32_t tick_acc_us;       /* sub-tick accumulator (tick_fast) */
static volatile uint32_t track_act_ms[RT8_TRACKS];
static volatile uint32_t drum_trigs, click_trigs, thru_count;
static volatile uint8_t last_vel; /* last live note's loudness,
                                     shown on the tracks page so
                                     soft/hard can be checked */
/* Drum kit: 16 sample voices (drums.c). The built-in sounds are
 * original procedural synthesis rendered to samples in the dry,
 * punchy spirit of the mid-80s 8-bit sampled machines (TR-505
 * feel, descriptive only) - no samples from any commercial drum
 * machine; a user kit replaces any subset. Channel-10 notes
 * map to voices below; the editor shows DRUM_ROWS of them as
 * rows (the first four keep their 0.2.0 order, so old muscle
 * memory and old songs line up). */
enum {
    DV_KICK, DV_SNARE, DV_CHAT, DV_OHAT, DV_CLAP, DV_RIM,
    DV_CRASH, DV_RIDE, DV_TOML, DV_TOMM, DV_TOMH, DV_CONGA,
    DV_COWB, DV_TAMB, DV_SHAKER, DV_CLAVE, DV_COUNT
};
#define DRUM_ROWS 15
static const uint8_t DRUM_NOTES[DRUM_ROWS] = {
    36, 38, 42, 46, 39, 37, 49, 51, 45, 50, 63, 56, 54, 70, 75
};
static const char *const DRUM_NAME[DRUM_ROWS] = {
    "KICK", "SNARE", "HAT", "OPEN", "CLAP", "RIM", "CRASH",
    "RIDE", "TOM L", "TOM H", "CONGA", "COWB", "TAMB",
    "SHAKER", "CLAVE"
};
/* GM-ish note -> voice, -1 = not a drum we sound. */
static int drum_voice_for_note(uint8_t note)
{
    switch (note) {
    case 35: case 36: return DV_KICK;
    case 37: return DV_RIM;
    case 38: case 40: return DV_SNARE;
    case 39: return DV_CLAP;
    case 41: case 43: case 45: return DV_TOML;
    case 42: case 44: return DV_CHAT;
    case 47: return DV_TOMM;
    case 46: return DV_OHAT;
    case 48: case 50: case 65: case 66: return DV_TOMH;
    case 49: case 57: return DV_CRASH;
    case 51: case 53: case 59: case 80: case 81: return DV_RIDE;
    case 54: return DV_TAMB;
    case 56: case 67: case 68: return DV_COWB;
    case 60: case 61: case 62: case 63: case 64:
    case 78: case 79: return DV_CONGA;
    case 69: case 70: case 73: case 74: return DV_SHAKER;
    case 75: case 76: case 77: return DV_CLAVE;
    default: return -1;
    }
}
static volatile uint8_t drum_vel[DV_COUNT]; /* pending hits */
static volatile uint8_t click_vel;     /* 0 none, else velocity */
static volatile uint8_t click_accent;
static uint32_t step_cursor;
static int step_snapshot_done;
/* The last step-entered note(s), so a panel key whose full
 * landing velocity arrives a few ms after first contact can
 * still raise the note it just put in (see handle_panel). */
static uint32_t step_last_start;
static uint8_t step_last_note, step_last_mask;
static uint32_t step_last_ms;

/* Track editor page state. The cursor is a grid cell (time x
 * pitch); a note under it is the selected note. ENV grabs it so
 * the knobs move it live, ENV again drops it. */
static uint32_t ed_cursor;     /* tick, on the editor grid */
static uint8_t ed_pitch;       /* cursor pitch (drum note on ch10) */
static int ed_grab;            /* grabbed note index, -1 = none */
static int ed_from_pitch;      /* pitch before this fix-it burst,
                                  -1 = none; screen shows FROM->TO */
static int ed_pitch_burst;     /* undo snapshot taken for the
                                  current PRESET pitch fix */
static uint8_t ed_vel;         /* velocity for added notes */
static uint16_t ed_dur;        /* length for added notes */
static int ed_snap_done;       /* undo snapshot taken this burst */
/* Audition: one short note sounded by the editor, turned off by
 * time in app_frame (the sounding watchdog only runs in playback). */
static uint32_t aud_until;
static uint8_t aud_channel, aud_note;
static int aud_on;
/* Hold REC ~1 s = delete the selected track (undo restores). */
static int rec_down, rec_hold_fired;
static uint32_t rec_press_ms;
static volatile uint32_t hold_deletes;

/* External clock following. */
static volatile uint32_t ext_bpm_x10;  /* measured, 0 = none yet */
static uint32_t ext_us_per_clock;      /* smoothed interval */
static uint32_t ext_last_ms;
static int ext_have_last;
static volatile uint32_t ext_clock_count;
static volatile uint32_t ext_last_clock_ms;

/* Notes we have sent and still owe a note-off for. The watchdog
 * end_abs makes stuck notes impossible even if the pattern is
 * edited, muted or erased under a sounding note. */
#define SOUNDING_MAX 64
typedef struct {
    uint32_t end_abs;
    uint8_t channel, note, active, rsv;
} sounding_t;
static sounding_t sounding[SOUNDING_MAX];


static uint32_t bar_ticks(void)
{
    return (uint32_t)pattern.beats_per_bar * RT8_PPQN;
}
static uint32_t click_interval(void)
{
    return set.time_sig == TIME_68 ? RT8_PPQN / 2 : RT8_PPQN;
}
static int track_audible(int t)
{
    int any_solo = 0, i;
    for (i = 0; i < RT8_TRACKS; i++)
        if (pattern.tracks[i].solo) any_solo = 1;
    if (pattern.tracks[t].muted) return 0;
    if (any_solo && !pattern.tracks[t].solo) return 0;
    return 1;
}
static int any_armed(void)
{
    int i;
    for (i = 0; i < RT8_TRACKS; i++)
        if (pattern.tracks[i].armed) return 1;
    return 0;
}

static void drum_trigger(uint8_t note, uint8_t vel)
{
    int v;
    if (!set.drums_on || !vel || kit_swapping) return;
    v = drum_voice_for_note(note);
    if (v < 0) return;
    drum_vel[v] = vel;
    drum_trigs++;
}

/* Playback loudness law (0.7.1, John's touch report: live
 * playing had touch, playback was flat). The mixer used to
 * scale the outgoing velocity AND send CC7 volume, so the
 * track volume was applied twice - soft notes sank, hard
 * notes clamped, dynamics flattened. Now each is applied
 * once: external gear gets the recorded velocity exactly
 * (soft-knee boost only above volume 100) with CC7 carrying
 * the mixer gain (volume 100 = CC7 127, as recorded/full);
 * the internal drums, which have no CC7, get the scaled
 * velocity. Live and playback now match. */
static uint8_t midi_vel_for(uint8_t vel, uint8_t volume)
{
    if (!vel || !volume) return 0;
    return volume <= 100 ? vel : rt8_scale_vel(vel, volume);
}
static uint8_t drum_track_volume(void)
{
    int t;
    for (t = 0; t < RT8_TRACKS; t++)
        if (pattern.tracks[t].channel == 9)
            return pattern.tracks[t].volume;
    return 100;
}
static void send_note_drum(uint8_t channel, uint8_t note,
                           uint8_t vel, uint8_t drum_vel, int on)
{
    uint32_t pkt = (on ? 0x09u : 0x08u)
        | (uint32_t)((on ? 0x90 : 0x80) | (channel & 0x0F)) << 8
        | (uint32_t)note << 16 | (uint32_t)(on ? vel : 0) << 24;
    plat_midi_send(pkt, TO_USB | (set.ble_on ? TO_BLE : 0));
    if (on && channel == 9)
        drum_trigger(note, drum_vel);
}
static void send_note(uint8_t channel, uint8_t note, uint8_t vel, int on)
{
    send_note_drum(channel, note, vel, vel, on);
}

static void send_cc(uint8_t channel, uint8_t num, uint8_t val)
{
    uint32_t pkt = 0x0Bu
        | (uint32_t)((0xB0 | (channel & 0x0F)) ) << 8
        | (uint32_t)num << 16 | (uint32_t)val << 24;
    plat_midi_send(pkt, TO_USB | (set.ble_on ? TO_BLE : 0));
}
static void send_bend(uint8_t channel, uint16_t val)
{
    uint32_t pkt = 0x0Eu
        | (uint32_t)((0xE0 | (channel & 0x0F))) << 8
        | (uint32_t)(val & 0x7F) << 16
        | (uint32_t)((val >> 7) & 0x7F) << 24;
    plat_midi_send(pkt, TO_USB | (set.ble_on ? TO_BLE : 0));
}
/* Mixer volume out as CC7 on the track's channel. Volume 100
 * is "as recorded", so it sends full CC7 127 - sending 100
 * made every playback quieter and flatter-feeling than the
 * live playing it recorded. Below 100 CC7 carries the gain
 * once (velocity itself stays exact); above 100 CC7 stays
 * full and the soft-knee velocity boost adds the extra. */
static void send_track_volume(int t)
{
    uint8_t vol = pattern.tracks[t].volume;
    uint8_t cc7 = vol >= 100 ? 127
        : (uint8_t)(((uint32_t)vol * 127u + 50u) / 100u);
    send_cc(pattern.tracks[t].channel, 7, cc7);
}
static void send_all_volumes(void)
{
    int t;
    for (t = 0; t < RT8_TRACKS; t++) send_track_volume(t);
}
/* Pedal up + bend centered on one track (stop/mute/delete/undo). */
static void track_ctrl_off(int t)
{
    uint8_t ch = pattern.tracks[t].channel;
    if (pedal_sent[t] > 0) send_cc(ch, RT8_CC_SUSTAIN, 0);
    if (bend_sent[t] >= 0 && bend_sent[t] != RT8_BEND_CENTER)
        send_bend(ch, RT8_BEND_CENTER);
    pedal_sent[t] = 0;
    bend_sent[t] = RT8_BEND_CENTER;
}
static void all_ctrl_off(void)
{
    int t;
    for (t = 0; t < RT8_TRACKS; t++) track_ctrl_off(t);
}
/* Send the controller state a track should be in at a global
 * position (start / continue / unmute mid-loop): pedal, bend and
 * mod wheel chased from the recorded events, wrap-aware. */
static void chase_controllers(uint32_t global_pos)
{
    int t;
    for (t = 0; t < RT8_TRACKS; t++) {
        uint32_t tt = rt8_track_ticks(&pattern, t);
        uint32_t pos = tt ? global_pos % tt : 0;
        uint16_t v;
        uint8_t ch = pattern.tracks[t].channel;
        if (!track_audible(t)) continue;
        if (rt8_ctrl_state_at(&pattern, t, pos, RT8_CTRL_CC,
                              RT8_CC_SUSTAIN, &v)) {
            send_cc(ch, RT8_CC_SUSTAIN, (uint8_t)v);
            pedal_sent[t] = (int16_t)v;
        }
        if (rt8_ctrl_state_at(&pattern, t, pos, RT8_CTRL_BEND,
                              0, &v)) {
            send_bend(ch, v);
            bend_sent[t] = (int16_t)v;
        }
        if (rt8_ctrl_state_at(&pattern, t, pos, RT8_CTRL_CC,
                              RT8_CC_MOD, &v))
            send_cc(ch, RT8_CC_MOD, (uint8_t)v);
    }
}

/* Clock/transport out. To a computer, plat_midi_rt puts the tick
 * on the wire at once. In USB host mode (the other FM-1 on the
 * cable) the platform drops plat_midi_rt - there is no computer -
 * so clock/start/stop go through the normal MIDI queue, which
 * the host stack delivers to the connected device. Notes already
 * travel that queue in both modes (send_note). */
static void send_rt(uint8_t status)
{
    uint32_t pkt = 0x0Fu | (uint32_t)status << 8;
    if (set.usb_host_on)
        plat_midi_send(pkt, TO_USB);
    else
        plat_midi_rt(pkt);
    if (set.ble_on)
        plat_midi_send(pkt, TO_BLE);
}

static void sounding_add(uint8_t channel, uint8_t note, uint32_t end_abs)
{
    int i, oldest = 0;
    for (i = 0; i < SOUNDING_MAX; i++) {
        if (!sounding[i].active) {
            sounding[i].active = 1;
            sounding[i].channel = channel;
            sounding[i].note = note;
            sounding[i].end_abs = end_abs;
            return;
        }
        if ((int32_t)(sounding[i].end_abs - sounding[oldest].end_abs) < 0)
            oldest = i;
    }
    /* Full: steal the note that ends soonest. */
    send_note(sounding[oldest].channel, sounding[oldest].note, 0, 0);
    sounding[oldest].channel = channel;
    sounding[oldest].note = note;
    sounding[oldest].end_abs = end_abs;
}
static void all_notes_off(void)
{
    int i;
    for (i = 0; i < SOUNDING_MAX; i++) {
        if (sounding[i].active) {
            send_note(sounding[i].channel, sounding[i].note, 0, 0);
            sounding[i].active = 0;
        }
    }
}
static int sounding_count(void)
{
    int i, n = 0;
    for (i = 0; i < SOUNDING_MAX; i++)
        if (sounding[i].active) n++;
    return n;
}

static void click_trigger(int accent)
{
    click_accent = (uint8_t)accent;
    click_vel = (uint8_t)(set.click_vol * 127 / 100);
    click_trigs++;
}

/* Fire everything due at pattern tick pos (abs_tick already set). */
static void fire_tick(uint32_t pos)
{
    int t, i;
    /* Note-offs first, so a retriggered pitch speaks again. */
    for (i = 0; i < SOUNDING_MAX; i++) {
        if (sounding[i].active
            && (int32_t)(abs_tick - sounding[i].end_abs) >= 0) {
            send_note(sounding[i].channel, sounding[i].note, 0, 0);
            sounding[i].active = 0;
        }
    }
    /* Replace recording erases as each track's loop passes
     * (notes and controllers alike). */
    if (recording && set.replace_mode) {
        for (t = 0; t < RT8_TRACKS; t++) {
            uint32_t tt = rt8_track_ticks(&pattern, t);
            if (pattern.tracks[t].armed && tt)
                rt8_track_erase_range(&pattern, t, abs_tick % tt,
                                      abs_tick % tt + 1);
        }
    }
    (void)pos;
    /* Metronome. */
    if (set.click_mode == CLICK_ON && pos % click_interval() == 0)
        click_trigger(pos % bar_ticks() == 0);
    /* Controllers first, so a pedal-down or bend on the same tick
     * as a chord is already in effect when the notes land. Each
     * track loops at its own length inside the song. */
    for (t = 0; t < RT8_TRACKS; t++) {
        const rt8_track_t *tr = &pattern.tracks[t];
        uint32_t tt = rt8_track_ticks(&pattern, t);
        uint32_t tpos = tt ? abs_tick % tt : 0;
        if (!track_audible(t)) continue;
        for (i = 0; i < tr->ctrl_count; i++) {
            const rt8_ctrl_t *e = &tr->ctrls[i];
            if (e->start > tpos) break;
            if (e->start != tpos) continue;
            if (e->type == RT8_CTRL_BEND) {
                send_bend(tr->channel, e->value);
                bend_sent[t] = (int16_t)e->value;
            } else {
                send_cc(tr->channel, e->num, (uint8_t)e->value);
                if (e->num == RT8_CC_SUSTAIN)
                    pedal_sent[t] = (int16_t)e->value;
            }
        }
    }
    /* Note-ons. A full scan each tick is bounded (8 x 512 simple
     * compares, and only the notes that exist) and stays correct
     * under live overdub/replace edits with no pointers to stale.
     * The recorded velocity goes out exactly (mixer gain rides
     * CC7, applied once); channel-10 drums sound inside
     * send_note_drum at the mixer-scaled velocity. */
    for (t = 0; t < RT8_TRACKS; t++) {
        const rt8_track_t *tr = &pattern.tracks[t];
        uint32_t tt = rt8_track_ticks(&pattern, t);
        uint32_t tpos = tt ? abs_tick % tt : 0;
        if (!track_audible(t)) continue;
        for (i = 0; i < tr->count; i++) {
            const rt8_note_t *n = &tr->notes[i];
            uint8_t vel;
            if (n->start > tpos) break;     /* sorted by start */
            if (n->start != tpos) continue;
            vel = midi_vel_for(n->vel, tr->volume);
            if (!vel) continue;             /* mixer at zero */
            /* While recording over a track, its old notes still
             * play (overdub) except in replace mode, erased above. */
            send_note_drum(tr->channel, n->note, vel,
                           rt8_scale_vel(n->vel, tr->volume), 1);
            sounding_add(tr->channel, n->note,
                         abs_tick + (n->dur ? n->dur : 1));
            track_act_ms[t] = plat_ms();
        }
    }
}

static void snapshot_undo(void)
{
    uint32_t f = plat_lock();
    rt8_undo_snapshot(&undo, &pattern);
    plat_unlock(f);
}

/* Finish a take: close held notes, tidy if asked. Main loop or
 * tick context; pattern edits under lock when called from main. */
static void finish_take(int from_main)
{
    int t;
    if (!recording) return;
    recording = 0;
    for (t = 0; t < RT8_TRACKS; t++) {
        if (!pattern.tracks[t].armed) continue;
        rt8_rec_flush(&rec_state[t], &pattern, t, abs_tick);
        /* Close the take cleanly: a pedal still down or a bend
         * still bent gets its release recorded here, so playback
         * can never stick the sustain on forever. */
        if (live_pedal_down)
            rt8_ctrl_add(&pattern, t, abs_tick, RT8_CTRL_CC,
                         RT8_CC_SUSTAIN, 0);
        if (live_bend != RT8_BEND_CENTER)
            rt8_ctrl_add(&pattern, t, abs_tick, RT8_CTRL_BEND, 0,
                         RT8_BEND_CENTER);
        if (set.quant_on_rec && set.quant_grid != RT8_Q_OFF)
            rt8_quantize_track(&pattern, t, set.quant_grid,
                               set.quant_strength);
    }
    (void)from_main;
    pattern_changed();
    redraw = 1;
}

static void transport_stop(int send_stop)
{
    if (transport == TR_STOPPED) return;
    finish_take(0);
    transport = TR_STOPPED;
    recording = 0;
    rec_on = 0;
    step_snapshot_done = 0;
    all_notes_off();
    all_ctrl_off();             /* pedal up, bend centered */
    if (send_stop && !set.clock_ext)
        send_rt(0xFC);
    if (!set.clock_ext || ext_bpm_x10 == 0) {
        /* keep pattern tempo */
    } else if (ext_bpm_x10 >= 300 && ext_bpm_x10 <= 3000) {
        pattern.bpm_x10 = (uint16_t)ext_bpm_x10;
    }
    if (pattern_dirty || settings_dirty)
        autosave_pending = 1;
    redraw = 1;
}

/* Pattern start (after count-in, or straight away). */
static void pattern_start(void)
{
    int t;
    transport = TR_PLAYING;
    abs_tick = 0;
    tick_acc_us = 0;
    ext_clock_count = 0;
    for (t = 0; t < RT8_TRACKS; t++)
        rt8_rec_init(&rec_state[t]);
    recording = rec_on && any_armed();
    live_pedal_down = 0;
    live_bend = RT8_BEND_CENTER;
    send_all_volumes();         /* mixer levels to the gear */
    chase_controllers(0);       /* pedal/bend state at the top */
    if (!set.clock_ext) {
        send_rt(0xFA);   /* Start */
        send_rt(0xF8);   /* first clock */
    }
    fire_tick(0);
    redraw = 1;
}

static void transport_play_int(void)
{
    if (transport != TR_STOPPED) return;
    if (rec_on && any_armed())
        snapshot_undo();
    if (set.countin_on) {
        transport = TR_COUNTIN;
        countin_pos = 0;
        tick_acc_us = 0;
        if (set.click_mode != CLICK_OFF)
            click_trigger(1);
    } else {
        pattern_start();
    }
    redraw = 1;
}

static uint32_t current_us_per_tick(void)
{
    uint32_t denom;
    if (set.clock_ext && ext_us_per_clock)
        return ext_us_per_clock / 4;
    /* Same math as rt8_us_per_tick, in 32 bits: the core's version
     * uses a 64-bit divide, which the FM-1 target has no libcall
     * for (__udivdi3). 600,000,000 / (bpm_x10 * 96), rounded. */
    denom = (uint32_t)pattern.bpm_x10 * RT8_PPQN;
    if (denom == 0) return 0;
    return (600000000u + denom / 2) / denom;
}

static void advance_one_tick(void)
{
    if (transport == TR_COUNTIN) {
        countin_pos++;
        if (countin_pos >= bar_ticks()) {
            pattern_start();
            return;
        }
        if (set.click_mode != CLICK_OFF
            && countin_pos % click_interval() == 0)
            click_trigger(countin_pos % bar_ticks() == 0);
        redraw = 1;
        return;
    }
    if (transport != TR_PLAYING) return;
    abs_tick++;
    if (!set.clock_ext && abs_tick % 4 == 0)
        send_rt(0xF8);
    fire_tick(abs_tick % plen);
    if (abs_tick % click_interval() == 0)
        redraw = 1;                 /* bar/beat display */
}

/* ------------------------------------------------------------------ */
/* Live notes: panel keys and MIDI in                                  */
/* ------------------------------------------------------------------ */

static void step_enter(uint8_t note, uint8_t vel)
{
    int t, grid = rt8_quantize_grid_ticks(set.quant_grid);
    uint32_t dur = grid > 0 ? (uint32_t)grid : RT8_PPQN / 4;
    if (!step_snapshot_done) {
        snapshot_undo();
        step_snapshot_done = 1;
    }
    step_last_start = step_cursor;
    step_last_note = note;
    step_last_mask = 0;
    step_last_ms = plat_ms();
    for (t = 0; t < RT8_TRACKS; t++) {
        if (!pattern.tracks[t].armed) continue;
        if (rt8_pattern_add_note(&pattern, t, step_cursor,
                                 (uint16_t)dur, note, vel) == 0)
            step_last_mask |= (uint8_t)(1u << t);
    }
    step_cursor = (step_cursor + dur) % plen;
    pattern_changed();
    redraw = 1;
}

/* A live note from the panel (channel = selected track) or from
 * MIDI in (already thru'd by the caller). Records into every armed
 * track; the core recorder is per track so several armed tracks
 * each get their own copy. */
static void live_note(uint8_t note, uint8_t vel, int on)
{
    int t;
    if (on && vel) {
        last_vel = vel;
        redraw = 1;
    }
    if (transport == TR_STOPPED && set.step_entry_on && rec_on) {
        if (on) step_enter(note, vel);
        return;
    }
    if (!recording) return;
    for (t = 0; t < RT8_TRACKS; t++) {
        if (!pattern.tracks[t].armed) continue;
        if (on)
            rt8_rec_note_on(&rec_state[t], note, vel, abs_tick);
        else if (rt8_rec_note_off(&rec_state[t], &pattern, t, note,
                                  abs_tick))
            pattern_changed();
    }
}

/* A panel key's full landing velocity can arrive a few ms
 * after first contact (top-row probe peak still growing, a
 * bounce re-press). Raise the note being recorded / just
 * step-entered to that touch instead of keeping the partial
 * first reading - that read as "no touch sensitivity" on
 * playback for the top row. */
static void live_note_vel(uint8_t note, uint8_t vel)
{
    int t;
    if (!vel) return;
    last_vel = vel;
    redraw = 1;
    if (recording) {
        for (t = 0; t < RT8_TRACKS; t++)
            if (pattern.tracks[t].armed)
                (void)rt8_rec_set_vel(&rec_state[t], note, vel);
    }
    if (step_last_mask && note == step_last_note
        && plat_ms() - step_last_ms < 600u) {
        for (t = 0; t < RT8_TRACKS; t++) {
            int idx;
            if (!(step_last_mask & (1u << t))) continue;
            idx = rt8_note_find(&pattern, t, step_last_start, note);
            if (idx >= 0
                && pattern.tracks[t].notes[idx].vel < vel) {
                uint32_t f = plat_lock();
                (void)rt8_note_set(
                    &pattern, t, idx,
                    pattern.tracks[t].notes[idx].dur, vel);
                plat_unlock(f);
                pattern_changed();
            }
        }
    }
}

/* A live controller from MIDI in (already thru'd by the caller):
 * sustain pedal, pitch bend, mod wheel, any other CC. Records
 * into every armed track, thinned by the core. CC7 is the
 * mixer's own and CC120/123 are panic: never recorded. */
static void live_ctrl(uint8_t type, uint8_t num, uint16_t value)
{
    int t;
    if (type == RT8_CTRL_CC && num == RT8_CC_SUSTAIN)
        live_pedal_down = value >= 64;
    if (type == RT8_CTRL_BEND)
        live_bend = value;
    if (!recording) return;
    for (t = 0; t < RT8_TRACKS; t++) {
        if (!pattern.tracks[t].armed) continue;
        if (rt8_ctrl_add(&pattern, t, abs_tick, type, num,
                         value) == 0)
            pattern_changed();
    }
}

static void ext_clock_arrived(void)
{
    uint32_t now_ms = plat_ms();
    ext_last_clock_ms = now_ms;
    if (ext_have_last && now_ms > ext_last_ms) {
        uint32_t us = (now_ms - ext_last_ms) * 1000u;
        uint32_t bpm = rt8_ext_bpm_x10(us);
        if (bpm) {
            ext_us_per_clock = ext_us_per_clock
                ? (ext_us_per_clock * 3 + us) / 4 : us;
            ext_bpm_x10 = rt8_ext_bpm_x10(ext_us_per_clock);
        }
    }
    ext_last_ms = now_ms;
    ext_have_last = 1;
    if (!set.clock_ext || transport == TR_STOPPED) return;
    ext_clock_count++;
    if (transport == TR_PLAYING) {
        /* Phase-correct gently toward clock_count*4 ticks; snap
         * only if we are badly lost (gear started mid-pattern). */
        int32_t err = (int32_t)(ext_clock_count * 4) - (int32_t)abs_tick;
        uint32_t interval = current_us_per_tick();
        if (err > 8 || err < -8) {
            all_notes_off();
            abs_tick = ext_clock_count * 4;
            tick_acc_us = 0;
        } else if (interval) {
            int32_t adj = err * (int32_t)interval / 2;
            if (adj > 0)
                tick_acc_us += (uint32_t)adj;
            else if ((uint32_t)-adj < tick_acc_us)
                tick_acc_us -= (uint32_t)-adj;
            else
                tick_acc_us = 0;
        }
    }
}

static void midi_in_poll(void)
{
    uint32_t pkt;
    int port;
    while (plat_midi_in(&pkt, &port)) {
        uint8_t status = (uint8_t)(pkt >> 8);
        uint8_t d1 = (uint8_t)(pkt >> 16) & 0x7F;
        uint8_t d2 = (uint8_t)(pkt >> 24) & 0x7F;
        uint8_t channel = status & 0x0F;
        if (status >= 0xF8) {           /* real-time */
            if (status == 0xF8)
                ext_clock_arrived();
            else if (set.clock_ext && status == 0xFA) {
                if (transport == TR_STOPPED) {
                    if (rec_on && any_armed())
                        snapshot_undo();
                    ext_clock_count = 0;
                    if (set.countin_on) {
                        transport = TR_COUNTIN;
                        countin_pos = 0;
                        tick_acc_us = 0;
                        if (set.click_mode != CLICK_OFF)
                            click_trigger(1);
                    } else {
                        pattern_start();
                    }
                    redraw = 1;
                }
            } else if (set.clock_ext && status == 0xFB) {
                if (transport == TR_STOPPED) {
                    transport = TR_PLAYING;
                    recording = rec_on && any_armed();
                    ext_clock_count = abs_tick / 4;
                    send_all_volumes();
                    chase_controllers(abs_tick);
                    redraw = 1;
                }
            } else if (set.clock_ext && status == 0xFC) {
                transport_stop(0);
            }
            continue;                   /* never thru clock/transport */
        }
        if (status == 0xF2) {           /* song position pointer:
                                         * 14-bit, in 16th notes, so
                                         * it addresses 1,023 bars of
                                         * 4/4 - past our 128-bar
                                         * limit; position wraps
                                         * into the loop */
            if (set.clock_ext && transport == TR_STOPPED) {
                uint32_t spp = (uint32_t)d1 | (uint32_t)d2 << 7;
                abs_tick = (spp * (RT8_PPQN / 4)) % plen;
                redraw = 1;
            }
            continue;
        }
        if (status >= 0xF0)
            continue;                   /* SysEx etc: companion's */
        /* Thru, never back where it came from (feedback avoidance):
         * USB in is not echoed to USB; TRS in goes out USB. */
        if (set.thru_on) {
            uint32_t to = (TO_USB | (set.ble_on ? TO_BLE : 0))
                & ~plat_midi_in_from();
            if (to) {
                plat_midi_send(pkt, to);
                thru_count++;
            }
        }
        switch (status & 0xF0) {
        case 0x90:
            if (d2) {
                if (channel == 9)
                    drum_trigger(d1, rt8_scale_vel(
                                     d2, drum_track_volume()));
                live_note(d1, d2, 1);
            } else {
                live_note(d1, 0, 0);
            }
            break;
        case 0x80:
            live_note(d1, 0, 0);
            break;
        case 0xB0:
            if (d1 == 120 || d1 == 123) {
                all_notes_off();
                all_ctrl_off();
            } else {
                live_ctrl(RT8_CTRL_CC, d1, d2);
            }
            break;
        case 0xE0:
            live_ctrl(RT8_CTRL_BEND, 0,
                      (uint16_t)(d1 | (uint16_t)d2 << 7));
            break;
        default:
            break;
        }
    }
}

/* 10 kHz: MIDI in, then advance the pattern by however many ticks
 * fell due in the last 100 us (at most one at any sane tempo). */
void app_tick_fast(void)
{
    uint32_t interval;
    midi_in_poll();
    if (transport == TR_STOPPED) return;
    interval = current_us_per_tick();
    if (interval == 0) return;
    tick_acc_us += 100;
    while (tick_acc_us >= interval) {
        tick_acc_us -= interval;
        advance_one_tick();
        if (transport == TR_STOPPED) break;
        interval = current_us_per_tick();
        if (interval == 0) break;
    }
}

/* ------------------------------------------------------------------ */
/* Audio: metronome click + sample drum kit. Nothing else.             */
/*                                                                     */
/* Drums are the rt8_drums sample engine (drums.c): original         */
/* built-in kit, or John's imported kit borrowed in place from       */
/* flash. Playing samples is lighter than the 0.6.0 synth kit -       */
/* storage (45,024 bytes, ~2.8 s at 16 kHz) is the limit, not the    */
/* processor. Clean-audio rules carried over: no output crush,       */
/* headroom into a gentle limiter (in the engine), attack/end        */
/* micro-fades, monophonic retrigger, closed hat chokes open,        */
/* tails retire to exact silence. The click keeps its little synth   */
/* slot; it is summed after the drum limiter and the final sum is    */
/* clamped to the same 0.94 ceiling, so click + full kit can never   */
/* pin full scale.                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t active;
    float phase, freq, env, decay, gain;
} click_slot_t;
static click_slot_t click_slot;

/* exp(-1/(sr*tau)) without libm expf: 1/(1+x+x*x/2), x small. */
static float decay_coeff(float tau_s)
{
    float x;
    if (tau_s < 0.0005f) tau_s = 0.0005f;
    x = 1.0f / (44100.0f * tau_s);
    return 1.0f / (1.0f + x + 0.5f * x * x);
}

void app_render(int32_t *lr, uint32_t n, uint32_t master_q12)
{
    uint32_t i;
    int v;
    float gain = (float)master_q12 / 4096.0f;
    if (!kit_swapping) {
        for (v = 0; v < DV_COUNT; v++) {
            if (drum_vel[v]) {
                rt8_drums_trigger(&drums, v, drum_vel[v]);
                drum_vel[v] = 0;
            }
        }
    }
    if (click_vel) {
        memset(&click_slot, 0, sizeof(click_slot));
        click_slot.active = 1;
        click_slot.freq = click_accent ? 2000.0f : 1500.0f;
        click_slot.env = 1.0f;
        click_slot.decay = decay_coeff(0.012f);
        click_slot.gain = 0.34f * (float)click_vel / 127.0f;
        click_vel = 0;
    }
    /* Drums, limited in the engine, at the master gain. Idle
     * renders exact zeros. */
    rt8_drums_render_i32(&drums, lr, n, master_q12);
    if (!click_slot.active) return;
    {
        int32_t ceil = (int32_t)(0.94f * 7000000.0f * gain);
        for (i = 0; i < n && click_slot.active; i++) {
            float c;
            int32_t add, l, r;
            click_slot.phase += click_slot.freq / 44100.0f;
            if (click_slot.phase >= 1.0f)
                click_slot.phase -= (float)(int32_t)click_slot.phase;
            c = fm_sinf(click_slot.phase * 6.2831853f)
                * click_slot.env * click_slot.gain;
            click_slot.env *= click_slot.decay;
            if (click_slot.env < 0.0012f) click_slot.active = 0;
            add = (int32_t)(c * gain * 7000000.0f);
            l = lr[2 * i] + add;
            r = lr[2 * i + 1] + add;
            lr[2 * i] = l > ceil ? ceil : l < -ceil ? -ceil : l;
            lr[2 * i + 1] = r > ceil ? ceil : r < -ceil ? -ceil : r;
        }
    }
}

void app_panic(void)
{
    int t;
    all_notes_off();
    for (t = 0; t < RT8_TRACKS; t++) {
        pedal_sent[t] = 127;    /* force the release out */
        bend_sent[t] = 0;
    }
    all_ctrl_off();
    rt8_drums_all_off(&drums);
    memset(&click_slot, 0, sizeof(click_slot));
    memset((void *)drum_vel, 0, sizeof(drum_vel));
    click_vel = 0;
    transport = TR_STOPPED;
    recording = 0;
}

void app_say(const char *a, const char *b)
{
    uint32_t i;
    for (i = 0; i < sizeof(msg[0]) - 1 && a && a[i]; i++)
        msg[0][i] = a[i];
    msg[0][i] = 0;
    for (i = 0; i < sizeof(msg[1]) - 1 && b && b[i]; i++)
        msg[1][i] = b[i];
    msg[1][i] = 0;
    msg_until = plat_ms() + 1400u;
    redraw = 1;
    if (ann_on()) {
        char t[64];
        t[0] = 0;
        rt_fmt_cat(t, msg[0]);
        if (msg[1][0]) {
            rt_fmt_cat(t, " ");
            rt_fmt_cat(t, msg[1]);
        }
        ann_say(t, 0, ANN_NOW);
    }
}

/* ------------------------------------------------------------------ */
/* Panel                                                               */
/* ------------------------------------------------------------------ */

static uint32_t prev_keys, prev_buttons;
/* What each panel key played when it went down, so its release
 * (and any firmer landing reported while held) matches even if
 * octave/track changed meanwhile. */
static uint8_t panel_note[NKEYS], panel_chan[NKEYS];
static uint8_t panel_vel[NKEYS], panel_step[NKEYS];
static uint32_t panel_down_ms[NKEYS];
static int setup_row;
static uint32_t tap_times[4];
static int tap_count;

static const char *const GRID_NAME[] = {
    "OFF", "1/4", "1/8", "1/16", "1/32", "1/8T", "1/16T"
};
static const char *const TIME_NAME[] = {"4/4", "3/4", "6/8"};
static const char *const CLICK_NAME[] = {"OFF", "COUNT ONLY", "ON"};

enum {
    ROW_SLOT, ROW_BARS, ROW_TIME, ROW_TEMPO, ROW_CLOCK, ROW_USBHOST,
    ROW_BLE, ROW_BLEOTHER, ROW_COUNTIN,
    ROW_CLICK, ROW_CLICKVOL, ROW_RECMODE, ROW_GRID, ROW_STRENGTH,
    ROW_QREC, ROW_THRU, ROW_DRUMS, ROW_DRUMTUNE, ROW_DRUMDECAY,
    ROW_STEP, ROW_FOLLOW, ROW_CHANNEL,
    ROW_TRACKBARS, ROW_TRACKVOL, ROW_CLEARCTRL,
    ROW_CLEAR, ROW_NEW,
    ROW_DRUMKIT,   /* 0.7.0, last: no existing row moves */
    ROW_COUNT
};
static const char *const ROW_NAME[ROW_COUNT] = {
    "SONG SLOT", "BARS", "TIME", "TEMPO", "CLOCK", "USB HOST",
    "BLUETOOTH", "BLE OTHER", "COUNT-IN",
    "CLICK", "CLICK VOL", "RECORD MODE", "QUANTIZE", "Q STRENGTH",
    "Q ON RECORD", "MIDI THRU", "DRUMS CH10", "DRUM TUNE",
    "DRUM DECAY", "STEP ENTRY",
    "EDIT FOLLOW",
    "TRACK CHAN", "TRACK BARS", "TRACK VOL", "CLEAR PEDAL/BEND",
    "CLEAR TRACK", "NEW SONG", "DRUM KIT"
};

static void row_value(int row, char *out)
{
    out[0] = 0;
    switch (row) {
    case ROW_SLOT: rt_fmt_cat_int(out, set.slot + 1); rt_fmt_cat(out, " OF 8"); break;
    case ROW_BARS: rt_fmt_cat_int(out, pattern.bars); break;
    case ROW_TIME: rt_fmt_cat(out, TIME_NAME[set.time_sig]); break;
    case ROW_TEMPO: rt_fmt_bpm(out, pattern.bpm_x10); break;
    case ROW_CLOCK: rt_fmt_cat(out, set.clock_ext ? "EXT" : "INT"); break;
    case ROW_USBHOST:
        if (!set.usb_host_on) rt_fmt_cat(out, "OFF");
        else if (plat_usb_host_state() == USBH_CONNECTED) {
            const char *nm = plat_usb_host_name();
            rt_fmt_cat(out, nm[0] ? nm : "CONNECTED");
        } else rt_fmt_cat(out, "LOOKING...");
        break;
    case ROW_BLE:
        if (!set.ble_on) rt_fmt_cat(out, "OFF");
        else if (plat_ble_connected()) rt_fmt_cat(out, "LINKED");
        else if (plat_ble_state() == BLE_READY)
            rt_fmt_cat(out, "ON - FM-1 ...");
        else rt_fmt_cat(out, "STARTING");
        break;
    case ROW_BLEOTHER:
        if (!set.ble_on) rt_fmt_cat(out, "BT OFF");
        else if (plat_ble_device() == BLE_DEV_READY)
            rt_fmt_cat(out, set.ble_name[0] ? set.ble_name
                                            : "CONNECTED");
        else if (plat_ble_device() == BLE_DEV_SCANNING)
            rt_fmt_cat(out, "LOOKING...");
        else if (plat_ble_device() >= BLE_DEV_CONNECTING)
            rt_fmt_cat(out, "CONNECTING");
        else rt_fmt_cat(out, "TURN > = FIND");
        break;
    case ROW_COUNTIN: rt_fmt_cat(out, set.countin_on ? "1 BAR" : "OFF"); break;
    case ROW_CLICK: rt_fmt_cat(out, CLICK_NAME[set.click_mode]); break;
    case ROW_CLICKVOL: rt_fmt_cat_int(out, set.click_vol); break;
    case ROW_RECMODE: rt_fmt_cat(out, set.replace_mode ? "REPLACE" : "OVERDUB"); break;
    case ROW_GRID: rt_fmt_cat(out, GRID_NAME[set.quant_grid]); break;
    case ROW_STRENGTH: rt_fmt_cat_int(out, set.quant_strength); rt_fmt_cat(out, "%"); break;
    case ROW_QREC: rt_fmt_cat(out, set.quant_on_rec ? "ON" : "OFF"); break;
    case ROW_THRU: rt_fmt_cat(out, set.thru_on ? "ON" : "OFF"); break;
    case ROW_DRUMS: rt_fmt_cat(out, set.drums_on ? "ON" : "OFF"); break;
    case ROW_DRUMTUNE:
        if (set.drum_tune > 0) rt_fmt_cat(out, "+");
        rt_fmt_cat_int(out, set.drum_tune);
        break;
    case ROW_DRUMDECAY: rt_fmt_cat_int(out, set.drum_decay); break;
    case ROW_DRUMKIT: {
        int n = rt8_drums_kit_present_count(&drums);
        if (!n) rt_fmt_cat(out, "BUILT-IN");
        else {
            rt_fmt_cat(out, "YOURS ");
            rt_fmt_cat_int(out, n);
            rt_fmt_cat(out, " OF 16");
        }
        break;
    }
    case ROW_STEP: rt_fmt_cat(out, set.step_entry_on ? "ON" : "OFF"); break;
    case ROW_FOLLOW: rt_fmt_cat(out, set.ed_follow ? "ON" : "OFF"); break;
    case ROW_CHANNEL:
        rt_fmt_cat(out, "T"); rt_fmt_cat_int(out, set.selected + 1);
        rt_fmt_cat(out, " CH");
        rt_fmt_cat_int(out, pattern.tracks[set.selected].channel + 1);
        break;
    case ROW_TRACKBARS:
        rt_fmt_cat(out, "T"); rt_fmt_cat_int(out, set.selected + 1);
        rt_fmt_cat(out, " ");
        rt_fmt_cat_int(out, rt8_track_bars(&pattern, set.selected));
        rt_fmt_cat(out, " BARS");
        break;
    case ROW_TRACKVOL:
        rt_fmt_cat(out, "T"); rt_fmt_cat_int(out, set.selected + 1);
        rt_fmt_cat(out, " VOL ");
        rt_fmt_cat_int(out, pattern.tracks[set.selected].volume);
        break;
    case ROW_CLEARCTRL:
        rt_fmt_cat(out, "TURN > = T");
        rt_fmt_cat_int(out, set.selected + 1);
        break;
    case ROW_CLEAR:
        rt_fmt_cat(out, "TURN > = T");
        rt_fmt_cat_int(out, set.selected + 1);
        break;
    case ROW_NEW: rt_fmt_cat(out, "TURN > = ERASE"); break;
    default: break;
    }
}

static void say_row(int row)
{
    char v[28];
    row_value(row, v);
    app_say(ROW_NAME[row], v);
}

/* Bars/time change: stopped only, snapshot first, notes past the
 * new end are erased (undo brings them back). */
/* Song bars/time. Tracks with their own length keep it (clamped
 * to the new song length); tracks following the song move with
 * it. Notes/controllers past a shrinking end are erased first,
 * while the old lengths still describe them (undo restores). */
static void set_bars_time(int bars, int time_sig)
{
    uint32_t new_plen;
    int t;
    if (transport != TR_STOPPED) {
        app_say("STOP FIRST", "THEN CHANGE");
        return;
    }
    snapshot_undo();
    new_plen = (uint32_t)bars * (time_sig == TIME_44 ? 4u : 3u)
        * RT8_PPQN;
    for (t = 0; t < RT8_TRACKS; t++) {
        uint32_t old_t = rt8_track_ticks(&pattern, t);
        uint32_t new_t = pattern.tracks[t].bars
            ? (uint32_t)(pattern.tracks[t].bars > bars
                             ? bars : pattern.tracks[t].bars)
                  * (time_sig == TIME_44 ? 4u : 3u) * RT8_PPQN
            : new_plen;
        if (new_t < old_t)
            rt8_track_erase_range(&pattern, t, new_t, old_t);
        if (pattern.tracks[t].bars > bars)
            pattern.tracks[t].bars = (uint8_t)bars;
    }
    pattern.bars = (uint8_t)bars;
    pattern.beats_per_bar = time_sig == TIME_44 ? 4 : 3;
    set.time_sig = (uint8_t)time_sig;
    if (step_cursor >= new_plen) step_cursor = 0;
    if (ed_cursor >= rt8_track_ticks(&pattern, set.selected))
        ed_cursor = 0;
    abs_tick = 0;
    pattern_changed();
    settings_dirty = 1;
}

/* One track's own loop length, same steps as song bars. */
static void set_track_bars(int t, int32_t dir)
{
    static const int BARS[] = {1, 2, 3, 4, 6, 8, 12, 16, 24,
                               32, 48, 64, 96, 128};
    int i = 0, n = (int)(sizeof(BARS) / sizeof(BARS[0]));
    int cur = rt8_track_bars(&pattern, t);
    char v[28];
    if (transport != TR_STOPPED) {
        app_say("STOP FIRST", "THEN TRACK BARS");
        return;
    }
    while (i < n - 1 && BARS[i] < cur) i++;
    i = (int)clamp_i32(i + dir, 0, n - 1);
    if (BARS[i] == cur && pattern.tracks[t].bars) return;
    snapshot_undo();
    (void)rt8_track_set_bars(&pattern, t, BARS[i]);
    if (t == set.selected
        && ed_cursor >= rt8_track_ticks(&pattern, t))
        ed_cursor = 0;
    pattern_changed();
    v[0] = 0;
    rt_fmt_cat(v, "TRACK ");
    rt_fmt_cat_int(v, t + 1);
    rt_fmt_cat(v, " ");
    rt_fmt_cat_int(v, BARS[i]);
    rt_fmt_cat(v, " BARS");
    app_say(v, "ARP = UNDO");
    redraw = 1;
}

static void change_slot(int slot)
{
    if (transport != TR_STOPPED) {
        app_say("STOP FIRST", "THEN CHANGE SONG");
        return;
    }
    if (slot == set.slot) return;
    if (pattern_dirty && save_slot(set.slot) != 0) {
        app_say("SAVE FAILED", "SONG NOT CHANGED");
        return;
    }
    set.slot = (uint8_t)slot;
    settings_dirty = 1;
    load_slot(slot);
    abs_tick = 0;
    step_cursor = 0;
    settings_save();
    {
        char v[28] = "SLOT ";
        rt_fmt_cat_int(v, slot + 1);
        app_say(v, load_result == 1 ? "EMPTY - NEW SONG"
                 : load_result == 0 ? "LOADED" : "BAD DATA - NEW");
    }
}

static int ble_want;           /* looking for the other unit */
static uint32_t ble_scan_since, ble_retry_at;
static int ble_was_conn, ble_was_ready;

static void row_adjust(int row, int32_t dir, int fine)
{
    int32_t step = dir > 0 ? 1 : -1;
    if (dir == 0) return;
    switch (row) {
    case ROW_SLOT:
        change_slot(clamp_i32(set.slot + step, 0, SLOT_COUNT - 1));
        return;
    case ROW_BARS: {
        /* Song-length steps to 128 bars. One detent = one step
         * (14 steps end to end, no tedious spinning); a fast
         * spin's detents add up. Bars are room - the note cap
         * (~2,000 saved per slot) is the real limit, said out
         * loud once the song gets long. */
        static const int BARS[] = {1, 2, 3, 4, 6, 8, 12, 16, 24,
                                   32, 48, 64, 96, 128};
        int i = 0, n = (int)(sizeof(BARS) / sizeof(BARS[0]));
        while (i < n - 1 && BARS[i] < pattern.bars) i++;
        i = clamp_i32(i + dir, 0, n - 1);
        set_bars_time(BARS[i], set.time_sig);
        if (pattern.bars >= 32) {
            char v[28];
            v[0] = 0;
            rt_fmt_cat_int(v, pattern.bars);
            rt_fmt_cat(v, " BARS");
            app_say(v, "2000 NOTES MAX/SLOT");
            redraw = 1;
            return;
        }
        break;
    }
    case ROW_TIME:
        set_bars_time(pattern.bars,
                      clamp_i32(set.time_sig + step, 0, TIME_68));
        break;
    case ROW_TEMPO:
        pattern.bpm_x10 = (uint16_t)clamp_i32(
            pattern.bpm_x10 + step * (fine ? 1 : 10), 300, 3000);
        pattern_dirty = 1;
        break;
    case ROW_CLOCK:
        if (transport != TR_STOPPED) {
            app_say("STOP FIRST", "THEN CHANGE CLOCK");
            return;
        }
        set.clock_ext = step > 0 ? 1 : 0;
        settings_dirty = 1;
        break;
    case ROW_USBHOST: {
        int on = step > 0;
        if (transport != TR_STOPPED) {
            app_say("STOP FIRST", "THEN USB HOST");
            return;
        }
        if (on == set.usb_host_on) break;
        all_notes_off();
        set.usb_host_on = (uint8_t)on;
        settings_dirty = 1;
        settings_save();
        plat_usb_host(on);
        app_say(on ? "USB HOST ON" : "USB HOST OFF",
                on ? "CONNECT OTHER FM-1" : "COMPUTER AGAIN");
        redraw = 1;
        return;
    }
    case ROW_BLE: {
        int on = step > 0;
        if (on == set.ble_on) break;
        if (!on) all_notes_off();
        set.ble_on = (uint8_t)on;
        if (!on) ble_want = 0;
        settings_dirty = 1;
        settings_save();
        plat_ble_enable(on);
        app_say(on ? "BLUETOOTH ON" : "BLUETOOTH OFF",
                on ? "SHOWS AS FM-1 ...." : "");
        redraw = 1;
        return;
    }
    case ROW_BLEOTHER:
        if (!set.ble_on) {
            app_say("TURN BLUETOOTH ON", "LINE ABOVE");
            return;
        }
        if (step > 0) {
            if (plat_ble_device() == BLE_DEV_READY) {
                app_say("ALREADY LINKED", set.ble_name);
                return;
            }
            ble_want = 1;
            set.ble_auto = 1;
            settings_dirty = 1;
            settings_save();
            app_say("LOOKING FOR", "OTHER FM-1...");
        } else {
            ble_want = 0;
            set.ble_auto = 0;
            settings_dirty = 1;
            settings_save();
            plat_ble_scan(0);
            plat_ble_disconnect();
            app_say("BLE OTHER OFF", "");
        }
        redraw = 1;
        return;
    case ROW_COUNTIN:
        set.countin_on = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_CLICK:
        set.click_mode = (uint8_t)clamp_i32(set.click_mode + step,
                                            0, CLICK_ON);
        settings_dirty = 1;
        if (set.click_mode != CLICK_OFF) click_trigger(1);
        break;
    case ROW_CLICKVOL:
        set.click_vol = (uint8_t)clamp_i32(
            set.click_vol + step * (fine ? 1 : 5), 0, 100);
        settings_dirty = 1;
        click_trigger(0);
        break;
    case ROW_RECMODE:
        set.replace_mode = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_GRID:
        set.quant_grid = (uint8_t)clamp_i32(set.quant_grid + step,
                                            0, RT8_Q_16T);
        settings_dirty = 1;
        break;
    case ROW_STRENGTH:
        set.quant_strength = (uint8_t)clamp_i32(
            set.quant_strength + step * (fine ? 1 : 5), 0, 100);
        settings_dirty = 1;
        break;
    case ROW_QREC:
        set.quant_on_rec = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_THRU:
        set.thru_on = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_DRUMS:
        set.drums_on = step > 0 ? 1 : 0; settings_dirty = 1;
        if (set.drums_on) drum_trigger(36, 100);
        break;
    case ROW_DRUMTUNE:
        set.drum_tune = (int8_t)clamp_i32(
            set.drum_tune + dir, -12, 12);
        settings_dirty = 1;
        rt8_drums_set_global(&drums, set.drum_tune,
                             set.drum_decay);
        drum_trigger(38, 100);  /* hear it: snare */
        break;
    case ROW_DRUMDECAY:
        set.drum_decay = (uint8_t)clamp_i32(
            set.drum_decay + dir * (fine ? 1 : 4), 0, 127);
        settings_dirty = 1;
        rt8_drums_set_global(&drums, set.drum_tune,
                             set.drum_decay);
        drum_trigger(46, 100);  /* hear it: open hat tail */
        break;
    case ROW_DRUMKIT:
        /* Read-only here: kits come and go by the loader page.
         * Turning PRESET just lets John hear the kick as it is. */
        drum_trigger(36, 100);
        break;
    case ROW_STEP:
        set.step_entry_on = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_FOLLOW:
        set.ed_follow = step > 0 ? 1 : 0; settings_dirty = 1; break;
    case ROW_CHANNEL: {
        rt8_track_t *tr = &pattern.tracks[set.selected];
        tr->channel = (uint8_t)clamp_i32(tr->channel + step, 0, 15);
        pattern_dirty = 1;
        break;
    }
    case ROW_TRACKBARS:
        set_track_bars(set.selected, dir);
        return;
    case ROW_TRACKVOL: {
        rt8_track_t *tr = &pattern.tracks[set.selected];
        tr->volume = (uint8_t)clamp_i32(
            tr->volume + dir * (fine ? 1 : 4), 0, 127);
        send_track_volume(set.selected);
        pattern_dirty = 1;
        break;
    }
    case ROW_CLEARCTRL:
        if (step > 0) {
            uint32_t f;
            int removed;
            snapshot_undo();
            f = plat_lock();
            removed = rt8_ctrl_clear(&pattern, set.selected,
                                     RT8_CTRL_CC, -1);
            plat_unlock(f);
            track_ctrl_off(set.selected);
            pattern_changed();
            app_say(removed ? "PEDAL/BEND CLEARED" : "NO PEDAL/BEND",
                    "ARP = UNDO");
            return;
        }
        break;
    case ROW_CLEAR:
        if (step > 0) {
            uint32_t f;
            snapshot_undo();
            f = plat_lock();
            rt8_track_clear(&pattern, set.selected);
            plat_unlock(f);
            all_notes_off();
            all_ctrl_off();
            pattern_changed();
            app_say("TRACK CLEARED", "ARP = UNDO");
            return;
        }
        break;
    case ROW_NEW:
        if (step > 0) {
            if (transport != TR_STOPPED) {
                app_say("STOP FIRST", "THEN NEW SONG");
                return;
            }
            snapshot_undo();
            {
                uint16_t bpm = pattern.bpm_x10;
                uint8_t bars = pattern.bars;
                uint8_t beats = pattern.beats_per_bar;
                rt8_pattern_init(&pattern);
                pattern.bpm_x10 = bpm;
                pattern.bars = bars;
                pattern.beats_per_bar = beats;
            }
            abs_tick = 0;
            step_cursor = 0;
            pattern_changed();
            app_say("NEW SONG", "ARP = UNDO");
            return;
        }
        break;
    default:
        break;
    }
    say_row(row);
    redraw = 1;
}

static void tap_tempo(void)
{
    uint32_t now = plat_ms();
    int i;
    if (tap_count && now - tap_times[tap_count - 1] > 2000)
        tap_count = 0;
    if (tap_count == 4) {
        for (i = 0; i < 3; i++) tap_times[i] = tap_times[i + 1];
        tap_count = 3;
    }
    tap_times[tap_count++] = now;
    if (tap_count >= 2) {
        uint32_t span = tap_times[tap_count - 1] - tap_times[0];
        if (span) {
            uint32_t bpm_x10 = 600000u * (uint32_t)(tap_count - 1) / span;
            if (bpm_x10 >= 300 && bpm_x10 <= 3000) {
                char v[28];
                pattern.bpm_x10 = (uint16_t)bpm_x10;
                pattern_dirty = 1;
                rt_fmt_bpm(v, (int32_t)bpm_x10);
                app_say("TEMPO", v);
            }
        }
    }
    redraw = 1;
}

static void do_quantize(void)
{
    uint32_t f;
    char v[28] = "TRACK ";
    if (set.quant_grid == RT8_Q_OFF) {
        app_say("QUANTIZE OFF", "K2 PICKS GRID");
        return;
    }
    snapshot_undo();
    f = plat_lock();
    rt8_quantize_track(&pattern, set.selected, set.quant_grid,
                       set.quant_strength);
    plat_unlock(f);
    pattern_changed();
    rt_fmt_cat_int(v, set.selected + 1);
    rt_fmt_cat(v, " ");
    rt_fmt_cat(v, GRID_NAME[set.quant_grid]);
    app_say("QUANTIZED", v);
}

static void do_undo(void)
{
    uint32_t f;
    int rc;
    f = plat_lock();
    rc = rt8_undo_restore(&undo, &pattern);
    plat_unlock(f);
    if (rc != 0) {
        app_say("NOTHING", "TO UNDO");
        return;
    }
    all_notes_off();
    all_ctrl_off();             /* pedal/bend of the old state */
    send_all_volumes();
    ed_grab = -1;
    ed_from_pitch = -1;
    ed_pitch_burst = 0;
    plen = rt8_pattern_ticks(&pattern);
    if (plen == 0) plen = RT8_PPQN * 4;
    if (step_cursor >= plen) step_cursor = 0;
    if (ed_cursor >= rt8_track_ticks(&pattern, set.selected))
        ed_cursor = 0;
    /* Keep the editor cursor honest after an undo/redo: if a note
     * sits at the cursor tick, the pitch readout follows it. */
    {
        const rt8_track_t *tr = &pattern.tracks[set.selected];
        int i;
        for (i = 0; i < tr->count; i++)
            if (tr->notes[i].start == ed_cursor) {
                ed_pitch = tr->notes[i].note;
                break;
            }
    }
    pattern_dirty = 1;
    app_say("UNDO", "ARP AGAIN = REDO");
    redraw = 1;
}

static void do_save(void)
{
    if (transport != TR_STOPPED) {
        autosave_pending = 1;
        app_say("WILL SAVE", "WHEN YOU STOP");
        return;
    }
    if (save_slot(set.slot) == 0) {
        char v[28] = "SLOT ";
        rt_fmt_cat_int(v, set.slot + 1);
        app_say("SAVED", v);
    } else if (save_result == -2) {
        app_say("TOO MANY NOTES", "FOR ONE SLOT");
    } else {
        app_say("SAVE FAILED", "TRY AGAIN");
    }
    redraw = 1;
}

static void do_play(void)
{
    uint32_t f;
    if (transport == TR_PLAYING || transport == TR_COUNTIN) {
        f = plat_lock();
        transport_stop(1);
        plat_unlock(f);
        app_say("STOPPED", autosave_pending ? "SAVING..." : "");
        return;
    }
    if (set.clock_ext) {
        app_say("EXT CLOCK", "PRESS PLAY ON GEAR");
        return;
    }
    f = plat_lock();
    transport_play_int();
    plat_unlock(f);
    app_say(rec_on ? "COUNT-IN" : "PLAYING",
            rec_on ? "THEN RECORD" : "");
}

static void do_rec(void)
{
    if (transport == TR_PLAYING) {
        if (recording) {
            uint32_t f = plat_lock();
            finish_take(1);
            plat_unlock(f);
            rec_on = 0;
            app_say("RECORD OFF", "STILL PLAYING");
        } else {
            if (!any_armed())
                pattern.tracks[set.selected].armed = 1;
            snapshot_undo();
            rec_on = 1;
            recording = 1;
            {
                int t;
                for (t = 0; t < RT8_TRACKS; t++)
                    rt8_rec_init(&rec_state[t]);
            }
            app_say("RECORDING", set.replace_mode ? "REPLACE" : "OVERDUB");
        }
    } else {
        rec_on = !rec_on;
        step_snapshot_done = 0;
        if (rec_on) step_cursor = 0;
        if (rec_on && !any_armed())
            pattern.tracks[set.selected].armed = 1;
        if (rec_on)
            app_say(set.step_entry_on ? "STEP ENTRY" : "RECORD READY",
                    set.step_entry_on ? "PLAY NOTES IN"
                                      : "PRESS PLAY");
        else
            app_say("RECORD OFF", "");
    }
    redraw = 1;
}

/* ------------------------------------------------------------------ */
/* Track editor page                                                   */
/* ------------------------------------------------------------------ */

/* Note names for the editor readout: C4 = middle C (60). */
static const char *const NOTE_NAME[12] = {
    "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
static void fmt_note(char *out, uint8_t note)
{
    out[0] = 0;
    rt_fmt_cat(out, NOTE_NAME[note % 12]);
    rt_fmt_cat_int(out, note / 12 - 1);
}
/* "C4" on a melodic track, "KICK" on the drum track. */
static void fmt_pitch(char *out, uint8_t note, int drums)
{
    int i;
    if (drums) {
        for (i = 0; i < DRUM_ROWS; i++)
            if (DRUM_NOTES[i] == note) {
                out[0] = 0;
                rt_fmt_cat(out, DRUM_NAME[i]);
                return;
            }
    }
    fmt_note(out, note);
}

/* The edited track's own loop length in ticks. */
static uint32_t ed_ticks(void)
{
    uint32_t t = rt8_track_ticks(&pattern, set.selected);
    return t ? t : plen;
}
static int ed_is_drums(void)
{
    return pattern.tracks[set.selected].channel == 9;
}
static uint32_t ed_grid(void)
{
    int g = rt8_quantize_grid_ticks(set.quant_grid);
    return g > 0 ? (uint32_t)g : RT8_PPQN / 4;   /* default 1/16 */
}
static int ed_drum_row(uint8_t note)
{
    int i;
    for (i = 0; i < DRUM_ROWS; i++)
        if (DRUM_NOTES[i] == note) return i;
    return -1;
}

/* Note under the cursor: exact cell first, then a note covering
 * the cursor, then one starting inside the cursor's grid step. */
static int ed_note_at_cursor(void)
{
    const rt8_track_t *tr = &pattern.tracks[set.selected];
    uint32_t g = ed_grid();
    int i, cover = -1, near = -1;
    if (ed_grab >= 0 && ed_grab < tr->count)
        return ed_grab;
    for (i = 0; i < tr->count; i++) {
        const rt8_note_t *n = &tr->notes[i];
        if (n->note != ed_pitch) continue;
        if (n->start == ed_cursor) return i;
        if (n->start < ed_cursor && ed_cursor < n->start + n->dur)
            cover = i;
        else if (n->start > ed_cursor && n->start < ed_cursor + g
                 && near < 0)
            near = i;
    }
    return cover >= 0 ? cover : near;
}

static void ed_audition(uint8_t note, uint8_t vel)
{
    uint8_t ch = pattern.tracks[set.selected].channel;
    uint8_t vol = pattern.tracks[set.selected].volume;
    uint8_t midi_vel, drum_vel;
    if (aud_on)
        send_note(aud_channel, aud_note, 0, 0);
    /* Same loudness law as playback, so what John hears in the
     * editor is what the song will do. */
    midi_vel = midi_vel_for(vel, vol);
    drum_vel = rt8_scale_vel(vel, vol);
    if (!midi_vel) midi_vel = 1;  /* audition always audible */
    if (!drum_vel) drum_vel = 1;
    send_note_drum(ch, note, midi_vel, drum_vel, 1);
    aud_channel = ch;
    aud_note = note;
    aud_on = 1;
    aud_until = plat_ms() + 220;
}

static void ed_snapshot_burst(void)
{
    if (!ed_snap_done) {
        snapshot_undo();
        ed_snap_done = 1;
    }
}

/* Enter the editor for the selected track: cursor on its first
 * note (or bar 1, middle C / kick for an empty track). */
static void ed_enter(void)
{
    const rt8_track_t *tr = &pattern.tracks[set.selected];
    ed_grab = -1;
    ed_snap_done = 0;
    ed_from_pitch = -1;
    ed_pitch_burst = 0;
    /* Loudness for the next added note starts from the note
     * under the cursor (or the last note played), not a flat
     * 100 every time the editor opens. */
    ed_vel = tr->count ? tr->notes[0].vel
             : last_vel ? last_vel : 100;
    ed_dur = (uint16_t)ed_grid();
    if (tr->count) {
        ed_cursor = tr->notes[0].start;
        ed_pitch = tr->notes[0].note;
    } else {
        ed_cursor = 0;
        ed_pitch = ed_is_drums() ? DRUM_NOTES[0] : 60;
    }
    page = PAGE_EDITOR;
    redraw = 1;
    {
        char v[28] = "EDIT TRACK ";
        rt_fmt_cat_int(v, set.selected + 1);
        /* Say the fix-it control out loud, every time. */
        app_say(v, ed_is_drums() ? "PRESET = DRUM"
                                 : "PRESET = NOTE");
    }
}

static void ed_cursor_moved(int audition)
{
    int idx;
    ed_snap_done = 0;
    if (ed_grab < 0) {
        /* Moving in time ends any pitch-fix burst. */
        ed_pitch_burst = 0;
        ed_from_pitch = -1;
    }
    if (ed_grab >= 0) {
        /* The grabbed note follows the cursor live. */
        uint32_t f = plat_lock();
        int ni = rt8_note_move(&pattern, set.selected, ed_grab,
                               ed_cursor, ed_pitch);
        plat_unlock(f);
        if (ni >= 0) ed_grab = ni;
        pattern_changed();
    }
    idx = ed_note_at_cursor();
    if (idx >= 0)
        ed_vel = pattern.tracks[set.selected].notes[idx].vel;
    if (audition && idx >= 0)
        ed_audition(pattern.tracks[set.selected].notes[idx].note,
                    pattern.tracks[set.selected].notes[idx].vel);
    redraw = 1;
}

/* PRESET in the editor (0.6.0, John's ask): fix a bad note.
 * If a note is under the cursor (or grabbed), PRESET changes
 * THAT note - a semitone per click on a melodic track (C4 ->
 * C#4), one drum row per click on the drum track - and he hears
 * each step. The screen shows FROM -> TO until he moves on.
 * One undo (ARP) covers the whole burst of turns. With no note
 * under the cursor, PRESET just moves the cursor pitch/row,
 * ready for SEL to add a note there. */
static void ed_pitch_step(int32_t dir)
{
    int idx = ed_note_at_cursor();
    int drums = ed_is_drums();
    uint8_t new_pitch;
    if (drums) {
        int row = ed_drum_row(ed_pitch);
        int32_t steps = dir;
        if (steps > 4) steps = 4;
        if (steps < -4) steps = -4;
        if (row < 0) {
            /* A recorded drum with no row of its own: start from
             * the nearest row in pitch. */
            int i;
            row = 0;
            for (i = 0; i < DRUM_ROWS; i++)
                if (DRUM_NOTES[i] <= ed_pitch) row = i;
        }
        row = (int)clamp_i32(row + steps, 0, DRUM_ROWS - 1);
        new_pitch = DRUM_NOTES[row];
    } else {
        int32_t p = dir;
        if (idx < 0 && (p >= 6 || p <= -6))
            p *= 4;             /* fast spin on empty cell flies */
        new_pitch = (uint8_t)clamp_i32(ed_pitch + p, 0, 127);
    }
    if (idx < 0) {
        ed_pitch = new_pitch;
        ed_from_pitch = -1;
        ed_pitch_burst = 0;
        redraw = 1;
        return;
    }
    if (new_pitch == pattern.tracks[set.selected].notes[idx].note) {
        ed_pitch = new_pitch;
        redraw = 1;
        return;
    }
    if (!ed_pitch_burst) {
        if (ed_grab < 0)
            snapshot_undo();    /* grab already snapshotted */
        ed_pitch_burst = 1;
        ed_from_pitch =
            pattern.tracks[set.selected].notes[idx].note;
    }
    {
        uint32_t f = plat_lock();
        int ni = rt8_note_move(
            &pattern, set.selected, idx,
            pattern.tracks[set.selected].notes[idx].start,
            new_pitch);
        plat_unlock(f);
        if (ni >= 0) {
            idx = ni;
            if (ed_grab >= 0) ed_grab = ni;
        }
    }
    ed_cursor = pattern.tracks[set.selected].notes[idx].start;
    ed_pitch = new_pitch;
    pattern_changed();
    ed_audition(new_pitch,
                pattern.tracks[set.selected].notes[idx].vel);
    {
        char a[28], b[12];
        fmt_pitch(a, (uint8_t)ed_from_pitch, drums);
        rt_fmt_cat(a, " -> ");
        fmt_pitch(b, new_pitch, drums);
        rt_fmt_cat(a, b);
        app_say(a, drums ? "PRESET = DRUM" : "PRESET = NOTE");
    }
    redraw = 1;
}

static void ed_add_or_toggle(void)
{
    uint32_t f;
    int rc;
    snapshot_undo();
    ed_snap_done = 1;
    ed_pitch_burst = 0;
    ed_from_pitch = -1;
    f = plat_lock();
    rc = rt8_note_toggle(&pattern, set.selected, ed_cursor, ed_pitch,
                         ed_dur, ed_vel);
    plat_unlock(f);
    if (rc < 0) {
        app_say("TRACK FULL", "DELETE A NOTE");
        return;
    }
    pattern_changed();
    if (rc == 1) {
        ed_audition(ed_pitch, ed_vel);
        app_say("NOTE ADDED", "ARP = UNDO");
        /* Step forward, ready for the next note (step entry). */
        ed_cursor = (ed_cursor + ed_grid()) % ed_ticks();
        ed_snap_done = 0;
    } else {
        app_say("NOTE DELETED", "ARP = UNDO");
    }
    redraw = 1;
}

static void ed_delete_note(void)
{
    int idx = ed_note_at_cursor();
    uint32_t f;
    if (idx < 0) {
        app_say("NO NOTE HERE", "SEL ADDS ONE");
        return;
    }
    snapshot_undo();
    ed_snap_done = 1;
    ed_pitch_burst = 0;
    ed_from_pitch = -1;
    f = plat_lock();
    (void)rt8_note_delete(&pattern, set.selected, idx);
    plat_unlock(f);
    if (ed_grab == idx) ed_grab = -1;
    pattern_changed();
    app_say("NOTE DELETED", "ARP = UNDO");
    redraw = 1;
}

static void ed_grab_drop(void)
{
    int idx;
    if (ed_grab >= 0) {
        ed_grab = -1;
        ed_snap_done = 0;
        ed_pitch_burst = 0;
        app_say("NOTE DROPPED", "ARP = UNDO");
        redraw = 1;
        return;
    }
    idx = ed_note_at_cursor();
    if (idx < 0) {
        app_say("NO NOTE HERE", "SEL ADDS ONE");
        return;
    }
    snapshot_undo();            /* one undo for the whole move */
    ed_snap_done = 1;
    ed_pitch_burst = 1;         /* snapshot already taken */
    ed_grab = idx;
    ed_cursor = pattern.tracks[set.selected].notes[idx].start;
    ed_pitch = pattern.tracks[set.selected].notes[idx].note;
    ed_from_pitch = ed_pitch;
    ed_audition(ed_pitch,
                pattern.tracks[set.selected].notes[idx].vel);
    app_say("MOVING NOTE",
            ed_is_drums() ? "PRESET=DRUM ENV DROPS"
                          : "PRESET=NOTE ENV DROPS");
    redraw = 1;
}

/* Bar the editor window shows: playhead's bar while following,
 * else the cursor's bar. */
static uint32_t ed_win_bar(void)
{
    uint32_t bar = bar_ticks();
    if (!bar) return 0;
    if (set.ed_follow && transport == TR_PLAYING && ed_grab < 0)
        return (abs_tick % ed_ticks()) / bar;
    return ed_cursor / bar;
}

static void ed_jump_note(int32_t dir)
{
    const rt8_track_t *tr = &pattern.tracks[set.selected];
    int i, best = -1;
    if (!tr->count) {
        app_say("TRACK EMPTY", "SEL ADDS NOTE");
        return;
    }
    if (dir > 0) {
        for (i = 0; i < tr->count; i++)
            if (tr->notes[i].start > ed_cursor
                || (tr->notes[i].start == ed_cursor
                    && tr->notes[i].note > ed_pitch)) {
                best = i;
                break;
            }
        if (best < 0) best = 0;
    } else {
        for (i = tr->count - 1; i >= 0; i--)
            if (tr->notes[i].start < ed_cursor
                || (tr->notes[i].start == ed_cursor
                    && tr->notes[i].note < ed_pitch)) {
                best = i;
                break;
            }
        if (best < 0) best = tr->count - 1;
    }
    ed_cursor = tr->notes[best].start;
    ed_pitch = tr->notes[best].note;
    ed_vel = tr->notes[best].vel;
    ed_pitch_burst = 0;
    ed_from_pitch = -1;
    if (ed_grab >= 0) {
        /* Jumping while holding a note moves that note here. */
        ed_cursor_moved(1);
    } else {
        ed_snap_done = 0;
        ed_audition(ed_pitch, tr->notes[best].vel);
        redraw = 1;
    }
}

static void handle_panel(void)
{
    uint32_t keys, buttons, pressed;
    int k;
    touch_poll();
    keys = touch_keys();
    for (k = 0; k < NKEYS; k++) {
        uint32_t bit = 1u << k;
        int note;
        if ((keys & bit) && (prev_keys & bit) && panel_vel[k]) {
            /* Still held: has the full landing velocity arrived
             * since first contact? The top row's probe peak
             * grows for a few ms after the digital edge, and a
             * bounced analog key re-presses with a new velocity
             * the state API would otherwise hide. A firmer
             * landing raises the recorded note; a later, clearly
             * separate re-press retriggers it. */
            uint8_t vel = touch_vel((uint32_t)k);
            if (vel == 0) vel = 100;
            if (vel != panel_vel[k]) {
                if (!panel_step[k] && touch_sensed((uint32_t)k)
                    && plat_ms() - panel_down_ms[k] > 80u) {
                    uint8_t vol =
                        pattern.tracks[set.selected].volume;
                    send_note(panel_chan[k], panel_note[k], 0, 0);
                    live_note(panel_note[k], 0, 0);
                    panel_chan[k] =
                        pattern.tracks[set.selected].channel;
                    send_note_drum(panel_chan[k], panel_note[k],
                                   midi_vel_for(vel, vol),
                                   rt8_scale_vel(vel, vol), 1);
                    live_note(panel_note[k], vel, 1);
                    panel_vel[k] = vel;
                    panel_down_ms[k] = plat_ms();
                } else if (vel > panel_vel[k]) {
                    panel_vel[k] = vel;
                    live_note_vel(panel_note[k], vel);
                    if (panel_step[k])
                        ed_vel = vel;
                }
                redraw = 1;
            }
            continue;
        }
        if (!((keys ^ prev_keys) & bit)) continue;
        note = 53 + k + set.octave * 12;
        if (keys & bit) {
            uint8_t vel;
            if (note < 0 || note > 127) continue;
            vel = touch_vel((uint32_t)k);
            if (vel == 0) vel = 100;
            panel_note[k] = (uint8_t)note;
            panel_chan[k] = pattern.tracks[set.selected].channel;
            panel_vel[k] = vel;
            panel_down_ms[k] = plat_ms();
            panel_step[k] = page == PAGE_EDITOR
                && transport == TR_STOPPED;
            last_vel = vel;
            if (panel_step[k]) {
                /* Step entry in the editor: the key's pitch (the
                 * drum row on a drum track) lands at the cursor
                 * and the cursor steps forward. Re-playing over
                 * a note already there updates its loudness to
                 * this touch instead of silently keeping the old
                 * one. */
                uint8_t pitch = ed_is_drums() ? ed_pitch
                                              : (uint8_t)note;
                int idx = rt8_note_find(&pattern, set.selected,
                                        ed_cursor, pitch);
                ed_snapshot_burst();
                if (idx < 0) {
                    uint32_t f = plat_lock();
                    if (rt8_pattern_add_note(
                            &pattern, set.selected, ed_cursor,
                            ed_dur, pitch, vel) == 0) {
                        step_last_start = ed_cursor;
                        step_last_note = pitch;
                        step_last_mask =
                            (uint8_t)(1u << set.selected);
                        step_last_ms = plat_ms();
                    }
                    plat_unlock(f);
                } else {
                    uint32_t f = plat_lock();
                    (void)rt8_note_set(
                        &pattern, set.selected, idx,
                        pattern.tracks[set.selected]
                            .notes[idx].dur,
                        vel);
                    plat_unlock(f);
                    step_last_start = ed_cursor;
                    step_last_note = pitch;
                    step_last_mask =
                        (uint8_t)(1u << set.selected);
                    step_last_ms = plat_ms();
                }
                pattern_changed();
                panel_note[k] = pitch;
                ed_pitch = pitch;
                ed_vel = vel;
                ed_audition(pitch, vel);
                ed_cursor = (ed_cursor + ed_grid()) % ed_ticks();
                ed_snap_done = 0;
                ed_pitch_burst = 0;
                ed_from_pitch = -1;
            } else {
                uint8_t vol = pattern.tracks[set.selected].volume;
                send_note_drum(panel_chan[k], (uint8_t)note,
                               midi_vel_for(vel, vol),
                               rt8_scale_vel(vel, vol), 1);
                live_note((uint8_t)note, vel, 1);
            }
        } else {
            if (!panel_step[k] && panel_vel[k]) {
                send_note(panel_chan[k], panel_note[k], 0, 0);
                live_note(panel_note[k], 0, 0);
            }
            panel_vel[k] = 0;
            panel_step[k] = 0;
        }
        redraw = 1;
    }
    prev_keys = keys;

    buttons = plat_buttons();
    pressed = buttons & ~prev_buttons;
    {
        uint32_t released = prev_buttons & ~buttons;
        /* Hold REC about a second = delete the selected track.
         * A normal tap still does REC's usual job, on release.
         * The progress bar (drawn while held) plus the full
         * second make an accidental delete near-impossible, and
         * ARP undoes it. */
        if (pressed & (1u << B_REC)) {
            rec_down = 1;
            rec_hold_fired = 0;
            rec_press_ms = plat_ms();
        }
        if (rec_down && !rec_hold_fired
            && plat_ms() - rec_press_ms >= 1000) {
            uint32_t f;
            char v[28] = "TRACK ";
            rec_hold_fired = 1;
            hold_deletes++;
            snapshot_undo();
            f = plat_lock();
            rt8_track_clear(&pattern, set.selected);
            plat_unlock(f);
            all_notes_off();
            all_ctrl_off();
            ed_grab = -1;
            pattern_changed();
            rt_fmt_cat_int(v, set.selected + 1);
            rt_fmt_cat(v, " DELETED");
            app_say(v, "ARP = UNDO");
        }
        if (released & (1u << B_REC)) {
            if (rec_down && !rec_hold_fired)
                do_rec();
            rec_down = 0;
            redraw = 1;
        }
        if (rec_down && plat_ms() - rec_press_ms > 200)
            redraw = 1;         /* progress bar */
        pressed &= ~(1u << B_REC);
    }
    prev_buttons = buttons;
    if (pressed & (1u << B_GLO) || pressed & (1u << B_HOME)) {
        page = PAGE_LOGO;               /* the picture, any time */
        pressed &= ~((1u << B_GLO) | (1u << B_HOME));
        redraw = 1;
    }
    if (pressed & (1u << B_OCTDN)) {
        if (page == PAGE_EDITOR && !ed_is_drums()
            && ed_note_at_cursor() >= 0) {
            /* A note is picked: OCT moves IT down an octave. */
            ed_pitch_step(-12);
        } else if (page == PAGE_EDITOR) {
            /* No note picked: bar jump, cursor one bar back. */
            uint32_t bar = bar_ticks();
            ed_cursor = ed_cursor >= bar ? ed_cursor - bar
                                         : ed_cursor + ed_ticks() - bar;
            ed_cursor_moved(1);
            {
                char v[28] = "BAR ";
                rt_fmt_cat_int(v, (int32_t)(ed_cursor / bar) + 1);
                rt_fmt_cat(v, "/");
                rt_fmt_cat_int(v,
                    rt8_track_bars(&pattern, set.selected));
                app_say(v, "OCT = BAR JUMP");
            }
        } else {
            if (set.octave > -2) set.octave--;
            settings_dirty = 1;
            app_say("OCTAVE", set.octave < 0 ? "-" : "+");
        }
        pressed &= ~(1u << B_OCTDN);
    }
    if (pressed & (1u << B_OCTUP)) {
        if (page == PAGE_EDITOR && !ed_is_drums()
            && ed_note_at_cursor() >= 0) {
            ed_pitch_step(12);  /* picked note up an octave */
        } else if (page == PAGE_EDITOR) {
            uint32_t bar = bar_ticks();
            ed_cursor += bar;
            if (ed_cursor >= ed_ticks()) ed_cursor -= ed_ticks();
            ed_cursor_moved(1);
            {
                char v[28] = "BAR ";
                rt_fmt_cat_int(v, (int32_t)(ed_cursor / bar) + 1);
                rt_fmt_cat(v, "/");
                rt_fmt_cat_int(v,
                    rt8_track_bars(&pattern, set.selected));
                app_say(v, "OCT = BAR JUMP");
            }
        } else {
            if (set.octave < 2) set.octave++;
            settings_dirty = 1;
            app_say("OCTAVE", set.octave < 0 ? "-" : "+");
        }
        pressed &= ~(1u << B_OCTUP);
    }
    if (pressed && page == PAGE_LOGO) {
        /* Selecting something else leaves the picture, and the
         * button still does its job. Keys and knobs never leave.
         * SEQ/EDIT from the picture just go to their page. */
        if (pressed & (1u << B_EDIT)) {
            ed_enter();
            pressed &= ~(1u << B_EDIT);
        } else {
            page = PAGE_TRACKS;
        }
        pressed &= ~(1u << B_SEQ);
        redraw = 1;
    }
    if (pressed & (1u << B_SEQ)) {
        if (page == PAGE_TRACKS)
            tap_tempo();                /* SEQ again in time = tap */
        else {
            page = PAGE_TRACKS;
            ed_grab = -1;
            redraw = 1;
        }
    }
    if (pressed & (1u << B_EDIT)) {
        /* EDIT cycles: tracks -> editor -> mixer -> setup -> tracks */
        if (page == PAGE_TRACKS)
            ed_enter();
        else if (page == PAGE_EDITOR) {
            page = PAGE_MIXER;
            ed_grab = -1;
            app_say("MIXER", "PRESET = VOLUME");
            redraw = 1;
        } else if (page == PAGE_MIXER) {
            page = PAGE_SETUP;
            redraw = 1;
        } else {
            page = PAGE_TRACKS;
            redraw = 1;
        }
    }
    if (pressed & (1u << B_PLAY)) do_play();
    /* REC is handled above: tap = record, hold = delete track */
    if (pressed & (1u << B_SAVE)) do_save();
    if (pressed & (1u << B_FX)) do_quantize();
    if (pressed & (1u << B_ARP)) do_undo();
    if ((pressed & (1u << B_ENV)) && page == PAGE_EDITOR) {
        ed_grab_drop();
    } else if (pressed & (1u << B_ENV)) {
        rt8_track_t *tr = &pattern.tracks[set.selected];
        char v[28] = "TRACK ";
        tr->armed = !tr->armed;
        pattern_dirty = 1;
        rt_fmt_cat_int(v, set.selected + 1);
        app_say(v, tr->armed ? "ARMED TO RECORD" : "NOT ARMED");
    }
    if ((pressed & (1u << B_LFO)) && page == PAGE_EDITOR) {
        ed_delete_note();
    } else if (pressed & (1u << B_LFO)) {
        rt8_track_t *tr = &pattern.tracks[set.selected];
        char v[28] = "TRACK ";
        tr->muted = !tr->muted;
        if (tr->muted)
            track_ctrl_off(set.selected);   /* no stuck sustain */
        else if (transport == TR_PLAYING)
            chase_controllers(abs_tick);
        pattern_dirty = 1;
        rt_fmt_cat_int(v, set.selected + 1);
        app_say(v, tr->muted ? "MUTED" : "HEARD");
    }
    if ((pressed & (1u << B_SEL)) && page == PAGE_EDITOR) {
        ed_add_or_toggle();
    } else if (pressed & (1u << B_SEL)) {
        rt8_track_t *tr = &pattern.tracks[set.selected];
        char v[28] = "TRACK ";
        int i;
        tr->solo = !tr->solo;
        for (i = 0; i < RT8_TRACKS; i++)
            if (!track_audible(i)) track_ctrl_off(i);
        if (transport == TR_PLAYING)
            chase_controllers(abs_tick);
        pattern_dirty = 1;
        rt_fmt_cat_int(v, set.selected + 1);
        app_say(v, tr->solo ? "SOLO" : "SOLO OFF");
    }

    /* Encoders. On the logo page knobs do nothing: the picture
     * stays until a button selects something else. */
    {
        int32_t sel = plat_enc(EN_SELECT);
        int32_t algo = plat_enc(EN_ALGO);
        int32_t preset = plat_enc(EN_PRESET);
        int32_t k1 = plat_enc(EN_K1);
        int32_t k2 = plat_enc(EN_K2);
        int32_t k3 = plat_enc(EN_K3);
        int32_t k4 = plat_enc(EN_K4);
        if (page == PAGE_LOGO) {
            /* drain only */
        } else if (page == PAGE_EDITOR) {
            if (sel) {          /* move in time, by grid steps;
                                 * a fast spin accelerates so
                                 * 128 bars is a flick, not a
                                 * workout (OCT jumps whole bars) */
                int32_t steps = sel;
                int32_t cur;
                if (steps >= 6 || steps <= -6) steps *= 16;
                else if (steps >= 3 || steps <= -3) steps *= 4;
                cur = (int32_t)ed_cursor
                    + steps * (int32_t)ed_grid();
                cur %= (int32_t)ed_ticks();
                if (cur < 0) cur += (int32_t)ed_ticks();
                ed_cursor = (uint32_t)cur;
                ed_cursor_moved(1);
            }
            if (preset)         /* fix the note / pick pitch */
                ed_pitch_step(preset);
            if (algo) {         /* change track being edited */
                set.selected = (uint8_t)clamp_i32(
                    set.selected + algo, 0, RT8_TRACKS - 1);
                settings_dirty = 1;
                ed_enter();
            }
            if (k1) {           /* K1 LOUDNESS: note here, else
                                   the next added note's */
                int idx = ed_note_at_cursor();
                ed_vel = (uint8_t)clamp_i32(
                    (idx >= 0
                         ? pattern.tracks[set.selected]
                               .notes[idx].vel
                         : ed_vel) + k1 * 4, 1, 127);
                if (idx >= 0) {
                    uint32_t f;
                    ed_snapshot_burst();
                    f = plat_lock();
                    (void)rt8_note_set(
                        &pattern, set.selected, idx,
                        pattern.tracks[set.selected].notes[idx].dur,
                        ed_vel);
                    plat_unlock(f);
                    pattern_changed();
                }
                /* Hear the new loudness as it changes, like
                 * PRESET pitch fixing - turning K1 blind was
                 * half the problem. */
                ed_audition(idx >= 0
                                ? pattern.tracks[set.selected]
                                      .notes[idx].note
                                : ed_pitch,
                            ed_vel);
                redraw = 1;
            }
            if (k2) {           /* length: note here, else add-len */
                int idx = ed_note_at_cursor();
                int32_t step = (int32_t)ed_grid() / 2;
                int32_t dur = (idx >= 0
                    ? pattern.tracks[set.selected].notes[idx].dur
                    : ed_dur) + k2 * (step ? step : 1);
                ed_dur = (uint16_t)clamp_i32(dur, 6,
                    (int32_t)ed_ticks() > 65535 ? 65535
                                                : (int32_t)ed_ticks());
                if (idx >= 0) {
                    uint32_t f;
                    ed_snapshot_burst();
                    f = plat_lock();
                    (void)rt8_note_set(
                        &pattern, set.selected, idx, ed_dur,
                        pattern.tracks[set.selected].notes[idx].vel);
                    plat_unlock(f);
                    pattern_changed();
                }
                redraw = 1;
            }
            if (k3)             /* editor grid = quantize grid */
                row_adjust(ROW_GRID, k3, 0);
            if (k4)             /* jump to next/previous note */
                ed_jump_note(k4);
        } else if (page == PAGE_MIXER) {
            if (sel) {
                set.selected = (uint8_t)clamp_i32(
                    set.selected + sel, 0, RT8_TRACKS - 1);
                settings_dirty = 1;
                redraw = 1;
            }
            if (preset) row_adjust(ROW_TRACKVOL, preset, 0);
            if (k1) row_adjust(ROW_TRACKVOL, k1, 1);
            if (algo) row_adjust(ROW_TEMPO, algo, 0);
            if (k4) set_track_bars(set.selected, k4);
            if (k2) row_adjust(ROW_GRID, k2, 0);
            if (k3) row_adjust(ROW_STRENGTH, k3, 0);
        } else if (page == PAGE_SETUP) {
            if (sel) {
                setup_row = clamp_i32(setup_row + sel, 0, ROW_COUNT - 1);
                say_row(setup_row);
                redraw = 1;
            }
            if (preset) row_adjust(setup_row, preset, 0);
            if (k1) row_adjust(setup_row, k1, 1);
            if (algo) row_adjust(ROW_TEMPO, algo, 0);
            if (k2) row_adjust(ROW_GRID, k2, 0);
            if (k3) row_adjust(ROW_STRENGTH, k3, 0);
            if (k4) row_adjust(ROW_CLICKVOL, k4, 0);
        } else {
            if (sel) {
                char v[28] = "TRACK ";
                set.selected = (uint8_t)clamp_i32(set.selected + sel,
                                                  0, RT8_TRACKS - 1);
                settings_dirty = 1;
                rt_fmt_cat_int(v, set.selected + 1);
                if (pattern.tracks[set.selected].channel == 9)
                    rt_fmt_cat(v, " DRUMS");
                else {
                    rt_fmt_cat(v, " CH");
                    rt_fmt_cat_int(
                        v, pattern.tracks[set.selected].channel + 1);
                }
                app_say(v, pattern.tracks[set.selected].armed
                        ? "ARMED" : "EDIT = EDITOR");
                redraw = 1;
            }
            if (algo) row_adjust(ROW_TEMPO, algo, 0);
            if (preset) row_adjust(ROW_CHANNEL, preset, 0);
            if (k1) row_adjust(ROW_CLICKVOL, k1, 0);
            if (k2) row_adjust(ROW_GRID, k2, 0);
            if (k3) row_adjust(ROW_STRENGTH, k3, 0);
            if (k4) {
                if (transport == TR_STOPPED && set.step_entry_on
                    && rec_on) {
                    int grid = rt8_quantize_grid_ticks(set.quant_grid);
                    int32_t step = grid > 0 ? grid : RT8_PPQN / 4;
                    int32_t cur = (int32_t)step_cursor + k4 * step;
                    cur %= (int32_t)plen;
                    if (cur < 0) cur += (int32_t)plen;
                    step_cursor = (uint32_t)cur;
                    app_say("STEP", "K4 MOVES");
                    redraw = 1;
                } else {
                    row_adjust(ROW_BARS, k4, 0);
                }
            }
        }
    }

    /* Lights: PLAY green while playing, REC solid recording /
     * blinking ready, the page button lit, GLO lit on the picture. */
    {
        uint32_t lit = 0;
        if (transport == TR_PLAYING || transport == TR_COUNTIN)
            lit |= 1u << B_PLAY;
        if (recording || (rec_on && (plat_ms() / 400) % 2 == 0))
            lit |= 1u << B_REC;
        if (page == PAGE_LOGO) lit |= 1u << B_GLO;
        if (page == PAGE_TRACKS) lit |= 1u << B_SEQ;
        if (page == PAGE_SETUP || page == PAGE_EDITOR
            || page == PAGE_MIXER)
            lit |= 1u << B_EDIT;
        if (pattern_dirty && transport == TR_STOPPED)
            lit |= 1u << B_SAVE;
        plat_glow(1);
        plat_leds(lit, keys);
    }
}

/* ------------------------------------------------------------------ */
/* Screens. Canvas pool holds 240x144: draw in two bands.              */
/* ------------------------------------------------------------------ */

static int draw_yoff;
#define d_text(x, y, f, s, c) cv_text((x), (y) - draw_yoff, (f), (s), (c))
#define d_rect(x, y, w, h, c) cv_rect((x), (y) - draw_yoff, (w), (h), (c))
#define d_line(x0, y0, x1, y1, c) \
    cv_line((x0), (y0) - draw_yoff, (x1), (y1) - draw_yoff, (c))

#define COL_BLUE RGB(40, 120, 255)
#define COL_YELLOW RGB(255, 200, 30)
#define COL_RED RGB(240, 60, 50)

static void draw_logo(void)
{
    /* PackBits decode, writing only this band's rows. */
    uint32_t i = 0, pos = 0;
    while (pos < (uint32_t)LOGO_W * LOGO_H && i < LOGO_PACKED_LEN) {
        uint8_t h = logo_packed[i++];
        uint32_t run, j;
        if (h < 128) {
            run = (uint32_t)h + 1;
            for (j = 0; j < run && pos < (uint32_t)LOGO_W * LOGO_H; j++) {
                uint32_t x = pos % LOGO_W, y = pos / LOGO_W;
                if ((int32_t)y >= draw_yoff
                    && (int32_t)y < draw_yoff + (draw_yoff ? 96 : 144))
                    cv_pset((int32_t)x, (int32_t)y - draw_yoff,
                            logo_palette[logo_packed[i]]);
                i++;
                pos++;
            }
        } else if (h > 128) {
            uint8_t idx = logo_packed[i++];
            run = 257u - h;
            for (j = 0; j < run && pos < (uint32_t)LOGO_W * LOGO_H; j++) {
                uint32_t x = pos % LOGO_W, y = pos / LOGO_W;
                if ((int32_t)y >= draw_yoff
                    && (int32_t)y < draw_yoff + (draw_yoff ? 96 : 144))
                    cv_pset((int32_t)x, (int32_t)y - draw_yoff,
                            logo_palette[idx]);
                pos++;
            }
        }
    }
    /* Footer hint over the black at the foot of the artwork. */
    d_rect(0, 222, 240, 18, C_BLACK);
    d_text(8, 225, &FONT_XS, "SEQ = RECORDER", COL_YELLOW);
    d_text(150, 225, &FONT_XS, "V" APP_VERSION, C_GRAY);
    if (transport == TR_PLAYING)
        d_text(96, 225, &FONT_XS, recording ? "REC" : "PLAY", COL_RED);
}

static void draw_header(void)
{
    char t[40];
    d_rect(0, 0, 240, 4, COL_BLUE);
    d_rect(0, 4, 240, 3, COL_YELLOW);
    if (plat_ms() < msg_until && msg[0][0]) {
        int len = 0;
        const felucca_font_t *f;
        while (msg[0][len]) len++;
        f = len > 13 ? &FONT_S : &FONT_B;
        {
            int32_t x = d_text(10, 10, f, msg[0], C_WHITE);
            d_text(x + 8, 10, f, msg[1], COL_YELLOW);
        }
        return;
    }
    d_text(10, 10, &FONT_B, "JCB RT8", C_WHITE);
    {
        char b[16];
        rt_fmt_bpm(b, set.clock_ext && ext_bpm_x10
                ? (int32_t)ext_bpm_x10 : pattern.bpm_x10);
        t[0] = 0;
        rt_fmt_cat(t, "SLOT ");
        rt_fmt_cat_int(t, set.slot + 1);
        rt_fmt_cat(t, set.clock_ext ? " EXT " : " INT ");
        if (set.usb_host_on)
            rt_fmt_cat(t, plat_usb_host_state() == USBH_CONNECTED
                       ? "USBH " : "USBH? ");
        if (set.ble_on)
            rt_fmt_cat(t, plat_ble_device() == BLE_DEV_READY
                          || plat_ble_connected() ? "BLE " : "BLE? ");
        rt_fmt_cat(t, b);
    }
    d_text(240 - 10 - text_w(&FONT_XS, t), 14, &FONT_XS, t, C_HI);
}

static void draw_tracks(void)
{
    char t[48];
    uint32_t pos = transport == TR_COUNTIN ? countin_pos
        : plen ? abs_tick % plen : 0;
    uint32_t bar = bar_ticks() ? pos / bar_ticks() + 1 : 1;
    uint32_t beat = (pos % bar_ticks()) / click_interval() + 1;
    int i;
    draw_header();
    /* Big bar / beat. */
    t[0] = 0;
    if (transport == TR_COUNTIN) {
        rt_fmt_cat(t, "COUNT ");
        rt_fmt_cat_int(t, (int32_t)beat);
    } else {
        rt_fmt_cat(t, "BAR ");
        rt_fmt_cat_int(t, (int32_t)bar);
        rt_fmt_cat(t, "/");
        rt_fmt_cat_int(t, pattern.bars);
        rt_fmt_cat(t, "  BEAT ");
        rt_fmt_cat_int(t, (int32_t)beat);
    }
    d_text(10, 34, &FONT_M, t,
           transport == TR_COUNTIN ? COL_YELLOW : C_WHITE);
    d_text(196, 38, &FONT_S,
           recording ? "REC" : transport == TR_PLAYING ? "PLAY"
           : rec_on ? "READY" : "STOP",
           recording ? COL_RED : C_HI);
    /* Track grid. */
    for (i = 0; i < RT8_TRACKS; i++) {
        const rt8_track_t *tr = &pattern.tracks[i];
        int y = 66 + i * 17;
        int act = plat_ms() - track_act_ms[i] < 180;
        if (i == set.selected)
            d_rect(6, y - 2, 228, 16, RGB(24, 34, 64));
        t[0] = 0;
        rt_fmt_cat_int(t, i + 1);
        d_text(12, y, &FONT_XS, t, i == set.selected ? C_WHITE : C_GRAY);
        if (tr->channel == 9)
            d_text(28, y, &FONT_XS, "DRUMS", COL_YELLOW);
        else {
            t[0] = 0;
            rt_fmt_cat(t, "CH");
            rt_fmt_cat_int(t, tr->channel + 1);
            d_text(30, y, &FONT_XS, t, C_GRAY);
        }
        /* Note count as a bar (512 = full). */
        d_rect(66, y + 2, 52, 8, C_LINE);
        if (tr->count)
            d_rect(66, y + 2,
                   1 + (int)(tr->count * 50 / RT8_MAX_NOTES_PER_TRACK),
                   8, act ? COL_YELLOW : COL_BLUE);
        t[0] = 0;
        rt_fmt_cat_int(t, tr->count);
        d_text(122, y, &FONT_XS, t, C_GRAY);
        /* This track's own loop length and mixer volume. */
        t[0] = 0;
        rt_fmt_cat_int(t, rt8_track_bars(&pattern, i));
        rt_fmt_cat(t, "B");
        d_text(146, y, &FONT_XS, t,
               rt8_track_bars(&pattern, i) != pattern.bars
                   ? COL_YELLOW : C_DIM);
        t[0] = 0;
        rt_fmt_cat(t, "V");
        rt_fmt_cat_int(t, tr->volume);
        d_text(162, y, &FONT_XS, t,
               tr->volume != 100 ? C_HI : C_DIM);
        d_text(186, y, &FONT_XS, "A", tr->armed ? COL_RED : C_DIM);
        d_text(200, y, &FONT_XS, "M", tr->muted ? COL_YELLOW : C_DIM);
        d_text(214, y, &FONT_XS, "S", tr->solo ? C_HI : C_DIM);
    }
    t[0] = 0;
    rt_fmt_cat(t, "Q ");
    rt_fmt_cat(t, GRID_NAME[set.quant_grid]);
    rt_fmt_cat(t, " ");
    rt_fmt_cat_int(t, set.quant_strength);
    rt_fmt_cat(t, "%  ");
    rt_fmt_cat(t, set.replace_mode ? "REPLACE" : "OVERDUB");
    if (!last_vel) {
        rt_fmt_cat(t, "  ");
        rt_fmt_cat_int(t, pattern.bars);
        rt_fmt_cat(t, " BARS ");
        rt_fmt_cat(t, TIME_NAME[set.time_sig]);
    }
    if (!last_vel && set.step_entry_on && rec_on
        && transport == TR_STOPPED) {
        rt_fmt_cat(t, "  STEP ");
        rt_fmt_cat_int(t, (int32_t)(step_cursor / bar_ticks()) + 1);
        rt_fmt_cat(t, ".");
        rt_fmt_cat_int(t, (int32_t)((step_cursor % bar_ticks())
                                 / click_interval()) + 1);
    }
    d_text(10, 202, &FONT_XS, t, C_HI);
    if (last_vel) {
        /* The last note played in, soft or hard, in plain
         * numbers - so touch can be checked at a glance. */
        t[0] = 0;
        rt_fmt_cat(t, "LOUDNESS ");
        rt_fmt_cat_int(t, last_vel);
        d_text(240 - 10 - text_w(&FONT_XS, t), 202, &FONT_XS, t,
               COL_YELLOW);
    }
    d_text(10, 214, &FONT_XS, "EDIT EDITOR/MIXER  ENV ARM  SEL SOLO",
           C_GRAY);
    d_text(10, 226, &FONT_XS, "HOLD REC=DELETE TRACK  ARP UNDO", C_DIM);
}

static void draw_setup(void)
{
    int i, first = setup_row - 3;
    draw_header();
    d_text(10, 34, &FONT_M, "SETUP", C_WHITE);
    d_text(150, 40, &FONT_XS, "SELECT + PRESET", C_GRAY);
    if (first < 0) first = 0;
    if (first > ROW_COUNT - 8) first = ROW_COUNT - 8;
    for (i = 0; i < 8; i++) {
        int row = first + i;
        int y = 62 + i * 19;
        char v[28];
        if (row == setup_row)
            d_rect(6, y - 2, 228, 17, RGB(24, 34, 64));
        d_text(12, y, &FONT_XS, row == setup_row ? ">" : " ",
               COL_YELLOW);
        d_text(26, y, &FONT_XS, ROW_NAME[row],
               row == setup_row ? C_WHITE : C_GRAY);
        row_value(row, v);
        d_text(240 - 12 - text_w(&FONT_XS, v), y, &FONT_XS, v, C_HI);
    }
    d_text(10, 214, &FONT_XS, "K1 FINE  ALGO TEMPO  K2 QUANT", C_GRAY);
    d_text(10, 226, &FONT_XS, "SEQ TRACKS  GLO PICTURE", C_DIM);
}

/* Editor: one bar across, pitch rows down (drum rows on a
 * channel-10 track). Cursor cell outlined yellow; the note under
 * it is lit; a grabbed note is red. Playhead line while playing. */
static void draw_editor(void)
{
    const rt8_track_t *tr = &pattern.tracks[set.selected];
    char t[48];
    uint32_t g = ed_grid();
    uint32_t bar = bar_ticks();
    /* Follow: while playing (and not holding a grabbed note) the
     * window shows the playhead's bar; the cursor stays where it
     * was left. EDIT FOLLOW in setup turns this off. */
    uint32_t win_bar = ed_win_bar();
    uint32_t win_start = win_bar * bar;
    int steps = (int)(bar / g);
    int gx = 46, gw = 236 - gx;
    int gy = 54, gh = 120;
    /* Drums: 8 readable rows on show, window follows the picked
     * drum through all 15 (PRESET steps, window scrolls). */
    int rows = ed_is_drums() ? 8 : 13;
    int rh = gh / rows;
    int drum_bottom = 0;
    if (ed_is_drums()) {
        int row = ed_drum_row(ed_pitch);
        if (row < 0) row = 0;
        drum_bottom = row <= 3 ? 0
            : row >= DRUM_ROWS - 4 ? DRUM_ROWS - 8 : row - 3;
    }
    int top_pitch = ed_pitch + 6;
    int i, r;
    int sel_idx = ed_note_at_cursor();
    if (steps < 1) steps = 1;
    if (top_pitch > 127) top_pitch = 127;
    if (top_pitch - 12 < 0) top_pitch = 12;
    draw_header();
    t[0] = 0;
    rt_fmt_cat(t, "EDIT T");
    rt_fmt_cat_int(t, set.selected + 1);
    rt_fmt_cat(t, ed_is_drums() ? " DRUMS" : " CH");
    if (!ed_is_drums())
        rt_fmt_cat_int(t, tr->channel + 1);
    d_text(10, 34, &FONT_M, t, C_WHITE);
    t[0] = 0;
    rt_fmt_cat(t, "BAR ");
    rt_fmt_cat_int(t, (int32_t)win_bar + 1);
    rt_fmt_cat(t, "/");
    rt_fmt_cat_int(t, rt8_track_bars(&pattern, set.selected));
    d_text(240 - 10 - text_w(&FONT_XS, t), 40, &FONT_XS, t, C_HI);
    /* Row labels + grid lines. */
    for (r = 0; r < rows; r++) {
        int y = gy + r * rh;
        d_line(gx, y, gx + gw, y, C_LINE);
        if (ed_is_drums()) {
            int row = drum_bottom + 7 - r;
            d_text(2, y + 2, &FONT_XS, DRUM_NAME[row],
                   DRUM_NOTES[row] == ed_pitch ? COL_YELLOW
                                                : C_GRAY);
        } else {
            int pitch = top_pitch - r;
            if (pitch % 12 == 0 || pitch == ed_pitch) {
                char nb[8];
                fmt_note(nb, (uint8_t)pitch);
                d_text(8, y + 1, &FONT_XS, nb,
                       pitch == ed_pitch ? COL_YELLOW : C_DIM);
            }
        }
    }
    d_line(gx, gy + gh, gx + gw, gy + gh, C_LINE);
    for (i = 0; i <= steps; i++) {
        int x = gx + gw * i / steps;
        uint32_t tick = win_start + (uint32_t)i * g;
        d_line(x, gy, x, gy + gh,
               tick % click_interval() == 0 ? C_DIM : C_LINE);
    }
    /* Notes in this bar. */
    for (i = 0; i < tr->count; i++) {
        const rt8_note_t *n = &tr->notes[i];
        int x, w, y;
        if (n->start < win_start || n->start >= win_start + bar)
            continue;
        if (ed_is_drums()) {
            int row = ed_drum_row(n->note);
            if (row < 0) {
                /* Same-voice notes (e.g. snare 40) sit on their
                 * voice's row instead of vanishing. */
                int v = drum_voice_for_note(n->note), j;
                if (v < 0) continue;
                for (j = 0; j < DRUM_ROWS; j++)
                    if (drum_voice_for_note(DRUM_NOTES[j]) == v)
                        row = j;
                if (row < 0) continue;
            }
            if (row < drum_bottom || row > drum_bottom + 7)
                continue;
            r = drum_bottom + 7 - row;
        } else {
            if (n->note > top_pitch || n->note < top_pitch - 12)
                continue;
            r = top_pitch - n->note;
        }
        x = gx + (int)((n->start - win_start) * (uint32_t)gw / bar);
        w = (int)(n->dur * (uint32_t)gw / bar);
        if (w < 3) w = 3;
        if (x + w > gx + gw) w = gx + gw - x;
        y = gy + r * rh + 1;
        /* Brighter = louder, so touch shows in the grid. */
        d_rect(x, y, w, rh - 2,
               i == ed_grab ? COL_RED
               : i == sel_idx ? COL_YELLOW
               : n->vel >= 100 ? RGB(90, 170, 255)
               : n->vel >= 60 ? COL_BLUE
               : RGB(25, 60, 130));
    }
    /* Playhead. */
    if (transport == TR_PLAYING) {
        uint32_t pos = abs_tick % ed_ticks();
        if (pos >= win_start && pos < win_start + bar) {
            int x = gx + (int)((pos - win_start) * (uint32_t)gw / bar);
            d_line(x, gy, x, gy + gh, COL_YELLOW);
        }
    }
    /* Cursor cell outline (4 lines), when the cursor's bar is
     * the one on show (follow may be showing the playhead). */
    if (ed_cursor >= win_start && ed_cursor < win_start + bar) {
        int cx = gx + (int)((ed_cursor - win_start)
                            * (uint32_t)gw / bar);
        int cw = gw / steps;
        int cr = ed_is_drums()
            ? drum_bottom + 7
                - (ed_drum_row(ed_pitch) < 0 ? drum_bottom
                                             : ed_drum_row(ed_pitch))
            : top_pitch - ed_pitch;
        int cy = gy + cr * rh;
        if (cw < 4) cw = 4;
        d_line(cx, cy, cx + cw, cy, COL_YELLOW);
        d_line(cx, cy + rh, cx + cw, cy + rh, COL_YELLOW);
        d_line(cx, cy, cx, cy + rh, COL_YELLOW);
        d_line(cx + cw, cy, cx + cw, cy + rh, COL_YELLOW);
    }
    /* Pedal/bend lane under the grid: a yellow span while the
     * sustain pedal is down in this bar, blue dots for pitch
     * bend (higher dot = bent up). */
    {
        int ly = gy + gh + 3;
        uint16_t state = 0;
        int have = rt8_ctrl_state_at(&pattern, set.selected,
                                     win_start, RT8_CTRL_CC,
                                     RT8_CC_SUSTAIN, &state);
        uint32_t seg = win_start;
        int down = have && state >= 64;
        d_text(2, ly - 3, &FONT_XS, "PED", down ? COL_YELLOW : C_DIM);
        for (i = 0; i <= tr->ctrl_count; i++) {
            uint32_t at = i < tr->ctrl_count
                ? tr->ctrls[i].start : win_start + bar;
            if (i < tr->ctrl_count
                && (tr->ctrls[i].type != RT8_CTRL_CC
                    || tr->ctrls[i].num != RT8_CC_SUSTAIN))
                continue;
            if (at < win_start) continue;
            if (at > win_start + bar) at = win_start + bar;
            if (down && at > seg) {
                int x0 = gx + (int)((seg - win_start)
                                    * (uint32_t)gw / bar);
                int x1 = gx + (int)((at - win_start)
                                    * (uint32_t)gw / bar);
                if (x1 <= x0) x1 = x0 + 2;
                d_rect(x0, ly, x1 - x0, 4, COL_YELLOW);
            }
            if (i < tr->ctrl_count) {
                down = tr->ctrls[i].value >= 64;
                seg = at;
            }
            if (at >= win_start + bar) break;
        }
        for (i = 0; i < tr->ctrl_count; i++) {
            const rt8_ctrl_t *e = &tr->ctrls[i];
            int x, y;
            if (e->type != RT8_CTRL_BEND) continue;
            if (e->start < win_start || e->start >= win_start + bar)
                continue;
            x = gx + (int)((e->start - win_start)
                           * (uint32_t)gw / bar);
            y = ly + 8 - (int)(e->value * 8u / 16383u);
            d_rect(x, y, 3, 3, COL_BLUE);
        }
    }
    /* Big readout: what the cursor is on, and FROM -> TO while
     * fixing a note, so the change can never be missed. */
    t[0] = 0;
    rt_fmt_cat(t, "BAR ");
    rt_fmt_cat_int(t, (int32_t)(ed_cursor / bar) + 1);
    rt_fmt_cat(t, ".");
    rt_fmt_cat_int(t, (int32_t)((ed_cursor % bar)
                                 / click_interval()) + 1);
    rt_fmt_cat(t, " ");
    if (ed_from_pitch >= 0 && ed_from_pitch != ed_pitch
        && sel_idx >= 0) {
        char nb[12];
        fmt_pitch(nb, (uint8_t)ed_from_pitch, ed_is_drums());
        rt_fmt_cat(t, nb);
        rt_fmt_cat(t, " -> ");
        fmt_pitch(nb, ed_pitch, ed_is_drums());
        rt_fmt_cat(t, nb);
    } else if (sel_idx >= 0) {
        char nb[12];
        fmt_pitch(nb, ed_pitch, ed_is_drums());
        rt_fmt_cat(t, nb);
    } else {
        char nb[12];
        fmt_pitch(nb, ed_pitch, ed_is_drums());
        rt_fmt_cat(t, nb);
        rt_fmt_cat(t, " EMPTY");
    }
    if (!(ed_from_pitch >= 0 && ed_from_pitch != ed_pitch
          && sel_idx >= 0)) {
        /* K1's job, in plain words, with the number: this
         * note's loudness, or the next added note's. */
        rt_fmt_cat(t, " LOUDNESS ");
        rt_fmt_cat_int(t, sel_idx >= 0
                              ? tr->notes[sel_idx].vel : ed_vel);
    }
    d_text(10, 190, &FONT_S, t,
           ed_from_pitch >= 0 && ed_from_pitch != ed_pitch
               ? COL_YELLOW : C_HI);
    d_text(10, 208, &FONT_XS,
           ed_grab >= 0
               ? (ed_is_drums()
                      ? "MOVING: SELECT TIME PRESET DRUM"
                      : "MOVING: SELECT TIME PRESET NOTE")
               : (ed_is_drums()
                      ? "SELECT TIME  PRESET DRUM  OCT BAR"
                      : sel_idx >= 0
                            ? "SELECT TIME PRESET NOTE OCT OCTAVE"
                            : "SELECT TIME  PRESET NOTE  OCT BAR"),
           ed_grab >= 0 ? COL_RED : C_GRAY);
    d_text(10, 222, &FONT_XS,
           ed_grab >= 0 ? "ENV DROP  ARP UNDO  K4 NEXT NOTE"
                        : "SEL ADD/DEL K1 LOUDNESS ARP UNDO",
           C_DIM);
}

/* Mixer: eight faders. SELECT picks the track, PRESET is its
 * volume (K1 fine), K4 its loop bars. Volume goes out as CC7
 * and scales note velocity; drums sound at the scaled level. */
static void draw_mixer(void)
{
    char t[48];
    int i;
    draw_header();
    d_text(10, 34, &FONT_M, "MIXER", C_WHITE);
    t[0] = 0;
    rt_fmt_cat(t, "TRACK ");
    rt_fmt_cat_int(t, set.selected + 1);
    rt_fmt_cat(t, " VOL ");
    rt_fmt_cat_int(t, pattern.tracks[set.selected].volume);
    rt_fmt_cat(t, "  ");
    rt_fmt_cat_int(t, rt8_track_bars(&pattern, set.selected));
    rt_fmt_cat(t, " BARS");
    d_text(240 - 10 - text_w(&FONT_XS, t), 40, &FONT_XS, t, C_HI);
    for (i = 0; i < RT8_TRACKS; i++) {
        const rt8_track_t *tr = &pattern.tracks[i];
        int x = 16 + i * 27;
        int top = 66, h = 104;
        int fh = (int)tr->volume * h / 127;
        int act = plat_ms() - track_act_ms[i] < 180;
        if (i == set.selected)
            d_rect(x - 3, top - 6, 24, h + 34, RGB(24, 34, 64));
        d_rect(x + 6, top, 6, h, C_LINE);
        if (fh > 0)
            d_rect(x + 6, top + h - fh, 6, fh,
                   tr->muted ? C_DIM
                   : act ? COL_YELLOW : COL_BLUE);
        d_rect(x + 2, top + h - fh - 2, 14, 5,
               i == set.selected ? COL_YELLOW : C_WHITE);
        t[0] = 0;
        rt_fmt_cat_int(t, i + 1);
        d_text(x + 5, top + h + 6, &FONT_XS, t,
               i == set.selected ? C_WHITE : C_GRAY);
        t[0] = 0;
        rt_fmt_cat_int(t, tr->volume);
        d_text(x, top + h + 18, &FONT_XS, t,
               i == set.selected ? C_WHITE : C_DIM);
        if (tr->channel == 9)
            d_text(x + 2, top - 16, &FONT_XS, "DRM", COL_YELLOW);
        if (tr->muted)
            d_text(x + 5, top - 16, &FONT_XS, "M", COL_RED);
        else if (tr->solo)
            d_text(x + 5, top - 16, &FONT_XS, "S", C_HI);
    }
    d_text(10, 214, &FONT_XS, "SELECT TRACK  PRESET VOLUME  K4 BARS",
           C_GRAY);
    d_text(10, 226, &FONT_XS, "LFO MUTE  SEL SOLO  EDIT SETUP", C_DIM);
}

/* Hold-REC progress: a red bar filling over the footer. */
static void draw_hold_progress(void)
{
    uint32_t held = plat_ms() - rec_press_ms;
    char t[40] = "KEEP HOLDING = DELETE T";
    if (!rec_down || rec_hold_fired || held <= 200
        || page == PAGE_LOGO)
        return;
    if (held > 1000) held = 1000;
    rt_fmt_cat_int(t, set.selected + 1);
    d_rect(0, 206, 240, 34, C_BLACK);
    d_text(10, 210, &FONT_XS, t, COL_RED);
    d_rect(10, 226, 220, 8, C_LINE);
    d_rect(10, 226, (int)(220 * held / 1000), 8, COL_RED);
}

static void draw(void)
{
    int band;
    for (band = 0; band < 2; band++) {
        draw_yoff = band ? 144 : 0;
        cv_begin(240, band ? 96 : 144, C_BLACK);
        if (page == PAGE_LOGO) draw_logo();
        else if (page == PAGE_SETUP) draw_setup();
        else if (page == PAGE_EDITOR) draw_editor();
        else if (page == PAGE_MIXER) draw_mixer();
        else draw_tracks();
        draw_hold_progress();
        cv_blit(0, (uint32_t)draw_yoff);
    }
    draw_yoff = 0;
}

/* ------------------------------------------------------------------ */
/* Init / frame                                                        */
/* ------------------------------------------------------------------ */

void app_init(void)
{
    int t;
    settings_load();
    rt8_drums_init(&drums, 44100);
    rt8_drums_set_global(&drums, set.drum_tune, set.drum_decay);
    kit_make_empty();
    kit_load_from_flash();      /* John's kit, or built-in */
    for (t = 0; t < RT8_TRACKS; t++)
        rt8_rec_init(&rec_state[t]);
    load_slot(set.slot);
    page = PAGE_LOGO;                   /* the picture stays up */
    transport = TR_STOPPED;
    rec_on = 0;
    recording = 0;
    abs_tick = 0;
    step_cursor = 0;
    ed_cursor = 0;
    ed_pitch = 60;
    ed_grab = -1;
    ed_vel = 100;
    ed_dur = RT8_PPQN / 4;
    aud_on = 0;
    rec_down = 0;
    setup_row = 0;
    prev_keys = 0;
    prev_buttons = 0;
    last_vel = 0;
    step_last_mask = 0;
    memset(panel_vel, 0, sizeof(panel_vel));
    memset(panel_step, 0, sizeof(panel_step));
    autosave_pending = 0;
    redraw = 1;
}

void app_ui_init(void)
{
    touch_on(1);
    lcd_fill(0, 0, 240, 240, C_BLACK);
    redraw = 1;
}

void app_frame(void)
{
    static uint32_t last_beat_pos = 0xFFFFFFFFu;
    static int host_applied;
    if (!host_applied) {
        host_applied = 1;
        if (set.usb_host_on)
            plat_usb_host(1);   /* boot is always a device first */
        if (set.ble_on && set.ble_auto)
            ble_want = 1;       /* find the other unit again */
    }
    uint32_t pos;
    handle_panel();
    if (aud_on && plat_ms() >= aud_until) {
        send_note(aud_channel, aud_note, 0, 0);
        aud_on = 0;
    }
    /* USB host link changes (the other FM-1 on the cable). */
    {
        int m = plat_usb_host_msg();
        if (m == USBH_MSG_MIDI) {
            const char *nm = plat_usb_host_name();
            int ch;
            /* Clean slate on the other unit: no stuck notes. */
            for (ch = 0; ch < 16; ch++)
                plat_midi_send(0x0Bu | (uint32_t)(0xB0 | ch) << 8
                               | 123u << 16, TO_USB);
            app_say("CONNECTED", nm[0] ? nm : "USB MIDI");
            redraw = 1;
        } else if (m == USBH_MSG_NOMIDI) {
            app_say("NO MIDI THERE", "CHECK OTHER FM-1");
            redraw = 1;
        } else if (m == USBH_MSG_LOW) {
            app_say("USB POWER LOW", "USE POWERED ADAPTER");
            redraw = 1;
        } else if (m == USBH_MSG_LOST) {
            app_say("OTHER FM-1 GONE", "CHECK CABLE");
            redraw = 1;
        } else if (m == USBH_MSG_ON) {
            app_say("USB HOST ON", "CONNECT OTHER FM-1");
            redraw = 1;
        } else if (m == USBH_MSG_OFF) {
            app_say("USB HOST OFF", "COMPUTER AGAIN");
            redraw = 1;
        }
        if (plat_usb_lost()) {
            /* Session ended: notes we owed are unreachable; clear
             * them so nothing sticks here, and if the other unit
             * was the clock boss, stop rather than hang. */
            int i;
            for (i = 0; i < SOUNDING_MAX; i++)
                sounding[i].active = 0;
            if (set.clock_ext && transport != TR_STOPPED)
                transport_stop(0);
            redraw = 1;
        }
    }
    /* Bluetooth: peripheral link, and finding/reconnecting the
     * other unit as central. */
    if (set.ble_on) {
        int conn = plat_ble_connected();
        int ready = plat_ble_device() == BLE_DEV_READY;
        int pk = plat_ble_passkey();
        if (conn && !ble_was_conn) {
            app_say("BLE LINKED", "OTHER UNIT IN");
            redraw = 1;
        } else if (!conn && ble_was_conn) {
            app_say("BLE LINK GONE", "");
            redraw = 1;
        }
        ble_was_conn = conn;
        if (ready && !ble_was_ready) {
            int ch;
            ble_want = 0;
            for (ch = 0; ch < 16; ch++)
                plat_midi_send(0x0Bu | (uint32_t)(0xB0 | ch) << 8
                               | 123u << 16, TO_BLE_DEV);
            app_say("BLE CONNECTED", set.ble_name);
            redraw = 1;
        } else if (!ready && ble_was_ready) {
            app_say("BLE OTHER GONE", set.ble_auto
                    ? "WILL RECONNECT" : "");
            if (set.ble_auto) {
                ble_want = 1;
                ble_retry_at = plat_ms() + 3000;
            }
            redraw = 1;
        }
        ble_was_ready = ready;
        if (pk >= 0) {
            char v[28] = "CODE ";
            rt_fmt_cat_int(v, pk);
            app_say("BLE PAIRING", v);
        }
        if (ble_want && !ready
            && plat_ble_state() == BLE_READY
            && plat_ms() >= ble_retry_at) {
            int dev = plat_ble_device();
            if (dev == BLE_DEV_OFF) {
                plat_ble_scan(1);
                ble_scan_since = plat_ms();
            } else if (dev == BLE_DEV_SCANNING) {
                int i, best = -1, best_rssi = -999;
                char nm[21];
                for (i = 0; i < 8; i++) {
                    int rssi = -999;
                    if (!plat_ble_found(i, nm, &rssi)) continue;
                    if (set.ble_name[0]
                        && !rt_strcmp(nm, set.ble_name)) {
                        best = i;       /* the remembered unit */
                        break;
                    }
                    if (rssi > best_rssi) {
                        best_rssi = rssi;
                        best = i;
                    }
                }
                if (best >= 0
                    && (set.ble_name[0]
                        || plat_ms() - ble_scan_since > 1500)) {
                    char nm2[21];
                    if (plat_ble_found(best, nm2, 0)) {
                        int j;
                        for (j = 0; j < 20 && nm2[j]; j++)
                            set.ble_name[j] = nm2[j];
                        set.ble_name[j] = 0;
                        settings_dirty = 1;
                        settings_save();
                    }
                    plat_ble_connect(best);
                } else if (plat_ms() - ble_scan_since > 15000) {
                    plat_ble_scan(0);
                    ble_retry_at = plat_ms() + 10000;
                    if (!set.ble_auto) ble_want = 0;
                    app_say("BLE NOT FOUND",
                            "OTHER UNIT ON? BT ON?");
                    redraw = 1;
                }
            }
        }
    }
    ann_tick(plat_ms());
    if (autosave_pending && transport == TR_STOPPED) {
        autosave_pending = 0;
        if (save_slot(set.slot) == 0)
            app_say("SAVED", "SONG KEPT");
        else if (save_result == -2)
            app_say("TOO MANY NOTES", "NOT SAVED");
        else
            app_say("SAVE FAILED", "PRESS SAVE");
    }
    if (msg_until && plat_ms() >= msg_until) {
        msg_until = 0;
        redraw = 1;
    }
    pos = transport == TR_COUNTIN ? countin_pos
        : plen ? abs_tick % plen : 0;
    if (transport != TR_STOPPED
        && pos / click_interval() != last_beat_pos) {
        last_beat_pos = pos / click_interval();
        if (page != PAGE_LOGO)
            redraw = 1;
    }
    if (redraw) {
        redraw = 0;
        draw();
    }
}

void app_input_only(void)
{
    handle_panel();
}

/* ------------------------------------------------------------------ */
/* Companion files: slot1.rt8 .. slot8.rt8, drumkit.rt8k               */
/*                                                                     */
/* fm1-base's companion service speaks the wire protocol (pack7      */
/* included, docs/COMPANION.md); we only say what the files are.     */
/* Reading the current slot exports the live pattern (even unsaved); */
/* writing a slot validates the whole .rt8 first, then commits it   */
/* to flash A/B, so a bad or cut-off send changes nothing.          */
/* File 8 is the drum kit (0.7.0): same deal - received whole into  */
/* a pool staging buffer, validated (format, CRC, the update-       */
/* loader "AT" sector rule), then committed to its own flash A/B    */
/* pair in XDATA1 and pointed at by the engine. An empty kit (204   */
/* bytes) or deleting the file clears back to the built-in kit.     */
/* Reading it returns the kit in flash, or the empty kit when       */
/* there is none, so the loader page always gets a good file.       */
/* ------------------------------------------------------------------ */

static const char *const SLOT_NAME[SLOT_COUNT] = {
    "slot1.rt8", "slot2.rt8", "slot3.rt8", "slot4.rt8",
    "slot5.rt8", "slot6.rt8", "slot7.rt8", "slot8.rt8"
};
#define KIT_FILE_INDEX 8
static uint32_t rx_size, rx_next;
static int rx_slot = -1;        /* 0..7 song, 8 kit, -1 none */
static uint32_t export_size;    /* serial_buf holds the live pattern */

int app_file_busy(void)
{
    return transport != TR_STOPPED;
}

int app_file(uint32_t i, plat_file_info_t *f)
{
    int n;
    if (i == KIT_FILE_INDEX) {
        uint32_t ks = kit_flash_size(0);
        f->name = "drumkit.rt8k";
        f->kind = PLAT_FK_SAMPLE;
        f->flags = PLAT_FF_READ | PLAT_FF_WRITE | PLAT_FF_DELETE;
        f->size = ks ? ks : (uint32_t)sizeof(empty_kit);
        f->room = KIT_ROOM;
        return 0;
    }
    if (i >= SLOT_COUNT) return -1;
    f->name = SLOT_NAME[i];
    f->kind = PLAT_FK_PATTERN;
    f->flags = PLAT_FF_READ | PLAT_FF_WRITE;
    if ((int)i == set.slot) {
        export_size = serialize_live();
        f->size = export_size;
        f->room = export_size > SLOT_ROOM ? export_size : SLOT_ROOM;
    } else {
        n = plat_file_size(&slot_files[i]);
        f->size = n > 0 ? (uint32_t)n : 0;
        f->room = SLOT_ROOM;
    }
    return 0;
}

int app_file_read(uint32_t i, uint32_t off, uint8_t *dst, uint32_t n)
{
    if (i == KIT_FILE_INDEX) {
        const uint8_t *data;
        uint32_t ks = kit_flash_size(&data);
        if (!ks) { data = empty_kit; ks = sizeof(empty_kit); }
        if (off > ks || n > ks - off) return -1;
        memcpy(dst, data + off, n);
        return 0;
    }
    if (i >= SLOT_COUNT) return -1;
    if ((int)i == set.slot) {
        if (off == 0)
            export_size = serialize_live();
        if (off + n > export_size) return -1;
        memcpy(dst, serial_buf + off, n);
        return 0;
    }
    return plat_file_read(&slot_files[i], off, dst, n);
}

int app_file_begin(uint32_t i, uint32_t size)
{
    if (i == KIT_FILE_INDEX) {
        if (size < sizeof(empty_kit) || size > KIT_ROOM)
            return -1;
        rx_slot = KIT_FILE_INDEX;
        rx_size = size;
        rx_next = 0;
        app_say("RECEIVING KIT", "DRUM SAMPLES");
        return 0;
    }
    if (i >= SLOT_COUNT || size == 0 || size > SLOT_ROOM)
        return -1;
    rx_slot = (int)i;
    rx_size = size;
    rx_next = 0;
    export_size = 0;
    app_say("RECEIVING SONG", SLOT_NAME[i]);
    return 0;
}

int app_file_write(uint32_t i, uint32_t off, const uint8_t *src,
                   uint32_t n)
{
    if ((int)i != rx_slot || off != rx_next || off + n > rx_size)
        return -1;
    memcpy(i == KIT_FILE_INDEX ? kit_buf + off : serial_buf + off,
           src, n);
    rx_next += n;
    return 0;
}

int app_file_commit(uint32_t i, uint32_t size, uint32_t crc)
{
    if ((int)i != rx_slot || size != rx_size || rx_next != rx_size)
        return -1;
    rx_slot = -1;
    if (i == KIT_FILE_INDEX) {
        int present;
        /* Validate everything before anything is written: the
         * begin CRC over the whole blob, the engine's format
         * check, and the update-loader sector rule. A bad or
         * cut-off send changes nothing - the kit in flash and
         * the kit playing stay as they were. */
        if (rt8_crc32(kit_buf, size) != crc
            || rt8_drums_validate_kit(kit_buf, size, &present) != 0) {
            app_say("BAD DRUM KIT", "NOTHING CHANGED");
            return -1;
        }
        if (kit_flash_clash(kit_buf, size)) {
            app_say("KIT NOT SENT", "TRY ANOTHER RATE");
            return -1;
        }
        if (plat_file_begin(&kit_file, size) != 0
            || plat_file_write(&kit_file, 0, kit_buf, size) != 0
            || plat_file_commit(&kit_file, size, crc) != 0) {
            app_say("KIT SAVE FAILED", "NOTHING CHANGED");
            return -1;
        }
        present = kit_load_from_flash();
        if (present > 0) {
            char v[28] = "";
            rt_fmt_cat_int(v, present);
            rt_fmt_cat(v, present == 1 ? " DRUM YOURS"
                                       : " DRUMS YOURS");
            app_say("DRUM KIT IN", v);
        } else {
            app_say("BUILT-IN KIT", "ALL 16 DRUMS");
        }
        redraw = 1;
        return 0;
    }
    if (rt8_crc32(serial_buf, size) != crc)
        return -1;
    /* Validate the whole pattern before anything is written. */
    if (rt8_deserialize(&scratch, serial_buf, size) != 0) {
        app_say("BAD SONG FILE", "NOTHING CHANGED");
        return -1;
    }
    if (plat_file_begin(&slot_files[i], size) != 0
        || plat_file_write(&slot_files[i], 0, serial_buf, size) != 0
        || plat_file_commit(&slot_files[i], size, crc) != 0) {
        app_say("SAVE FAILED", "NOTHING CHANGED");
        return -1;
    }
    if ((int)i == set.slot) {
        snapshot_undo();
        pattern = scratch;
        plen = rt8_pattern_ticks(&pattern);
        if (plen == 0) plen = RT8_PPQN * 4;
        abs_tick = 0;
        step_cursor = 0;
        pattern_dirty = 0;
    }
    app_say("SONG RECEIVED", SLOT_NAME[i]);
    redraw = 1;
    return 0;
}

int app_file_delete(uint32_t i)
{
    if (i == KIT_FILE_INDEX) {
        /* Clear the kit back to built-in. Flash first: if the
         * delete fails, the kit keeps playing and stays put. */
        if (plat_file_delete(&kit_file) != 0) {
            app_say("KIT NOT CLEARED", "TRY AGAIN");
            return -1;
        }
        kit_swapping = 1;
        rt8_drums_clear_kit(&drums);
        kit_swapping = 0;
        app_say("BUILT-IN KIT", "ALL 16 DRUMS");
        redraw = 1;
        return 0;
    }
    return -1;                  /* slots are replaced, not deleted */
}

/* ------------------------------------------------------------------ */
/* Host simulator checks                                               */
/* ------------------------------------------------------------------ */

#ifdef PLAT_HOST
int app_expect(const char *what, int *got)
{
    int t, total = 0;
    for (t = 0; t < RT8_TRACKS; t++)
        total += pattern.tracks[t].count;
    if (!rt_strcmp(what, "logo")) *got = page == PAGE_LOGO;
    else if (!rt_strcmp(what, "page")) *got = page;
    else if (!rt_strcmp(what, "playing"))
        *got = transport == TR_PLAYING;
    else if (!rt_strcmp(what, "countin"))
        *got = transport == TR_COUNTIN;
    else if (!rt_strcmp(what, "recording")) *got = recording;
    else if (!rt_strcmp(what, "rec_on")) *got = rec_on;
    else if (!rt_strcmp(what, "pos_tick"))
        *got = plen ? (int)(abs_tick % plen) : 0;
    else if (!rt_strcmp(what, "pos_bar"))
        *got = (int)((plen ? abs_tick % plen : 0) / bar_ticks()) + 1;
    else if (!rt_strcmp(what, "bpm_x10")) *got = pattern.bpm_x10;
    else if (!rt_strcmp(what, "ext_bpm_x10")) *got = (int)ext_bpm_x10;
    else if (!rt_strcmp(what, "clock_ext")) *got = set.clock_ext;
    else if (!rt_strcmp(what, "usb_host")) *got = set.usb_host_on;
    else if (!rt_strcmp(what, "usbh_state"))
        *got = plat_usb_host_state();
    else if (!rt_strcmp(what, "ble_on")) *got = set.ble_on;
    else if (!rt_strcmp(what, "ble_dev")) *got = plat_ble_device();
    else if (!rt_strcmp(what, "ble_conn"))
        *got = plat_ble_connected();
    else if (!rt_strcmp(what, "slot")) *got = set.slot + 1;
    else if (!rt_strcmp(what, "selected")) *got = set.selected + 1;
    else if (!rt_strcmp(what, "notes")) *got = total;
    else if (!rt_strcmp(what, "bars")) *got = pattern.bars;
    else if (!rt_strcmp(what, "beats")) *got = pattern.beats_per_bar;
    else if (!rt_strcmp(what, "undo_valid")) *got = undo.valid;
    else if (!rt_strcmp(what, "dirty")) *got = pattern_dirty;
    else if (!rt_strcmp(what, "save_result")) *got = save_result;
    else if (!rt_strcmp(what, "load_result")) *got = load_result;
    else if (!rt_strcmp(what, "quant_grid")) *got = set.quant_grid;
    else if (!rt_strcmp(what, "quant_strength"))
        *got = set.quant_strength;
    else if (!rt_strcmp(what, "thru")) *got = set.thru_on;
    else if (!rt_strcmp(what, "replace")) *got = set.replace_mode;
    else if (!rt_strcmp(what, "click_vol")) *got = set.click_vol;
    else if (!rt_strcmp(what, "sounding")) *got = sounding_count();
    else if (!rt_strcmp(what, "step_cursor")) *got = (int)step_cursor;
    else if (!rt_strcmp(what, "drum_trigs")) *got = (int)drum_trigs;
    else if (!rt_strcmp(what, "kit_drums"))
        *got = rt8_drums_kit_present_count(&drums);
    else if (!rt_strcmp(what, "kit_bytes"))
        *got = (int)kit_flash_size(0);
    else if (!rt_strcmp(what, "click_trigs")) *got = (int)click_trigs;
    else if (!rt_strcmp(what, "thru_count")) *got = (int)thru_count;
    else if (!rt_strcmp(what, "octave")) *got = set.octave;
    else if (!rt_strcmp(what, "setup_row")) *got = setup_row;
    else if (!rt_strcmp(what, "editor")) *got = page == PAGE_EDITOR;
    else if (!rt_strcmp(what, "mixer")) *got = page == PAGE_MIXER;
    else if (!rt_strcmp(what, "pedal_down")) *got = live_pedal_down;
    else if (!rt_strcmp(what, "ed_cursor")) *got = (int)ed_cursor;
    else if (!rt_strcmp(what, "ed_pitch")) *got = ed_pitch;
    else if (!rt_strcmp(what, "ed_grab")) *got = ed_grab;
    else if (!rt_strcmp(what, "ed_bar"))
        *got = (int)(ed_cursor / bar_ticks()) + 1;
    else if (!rt_strcmp(what, "ed_follow")) *got = set.ed_follow;
    else if (!rt_strcmp(what, "win_bar")) *got = (int)ed_win_bar() + 1;
    else if (!rt_strcmp(what, "ed_vel")) *got = ed_vel;
    else if (!rt_strcmp(what, "last_vel")) *got = last_vel;
    else if (!rt_strcmp(what, "hold_deletes")) *got = (int)hold_deletes;
    else if (what[0] && what[1]) {
        /* notesN / armedN / mutedN / soloN / channelN / firstN */
        static const char *const PRE[] = {
            "notes", "armed", "muted", "solo", "channel", "first",
            "pitch", "vel", "dur", "ctrl", "vol", "tbars",
            "velmin", "velmax"
        };
        int k, n = -1, which = -1;
        for (k = 0; k < 14; k++) {
            int j = 0;
            while (PRE[k][j] && what[j] == PRE[k][j]) j++;
            if (PRE[k][j] == 0 && what[j] >= '1' && what[j] <= '8'
                && what[j + 1] == 0) {
                which = k;
                n = what[j] - '1';
            }
        }
        if (which < 0) return 0;
        switch (which) {
        case 0: *got = pattern.tracks[n].count; break;
        case 1: *got = pattern.tracks[n].armed; break;
        case 2: *got = pattern.tracks[n].muted; break;
        case 3: *got = pattern.tracks[n].solo; break;
        case 4: *got = pattern.tracks[n].channel + 1; break;
        case 5:
            *got = pattern.tracks[n].count
                ? (int)pattern.tracks[n].notes[0].start : -1;
            break;
        case 6:
            *got = pattern.tracks[n].count
                ? (int)pattern.tracks[n].notes[0].note : -1;
            break;
        case 7:
            *got = pattern.tracks[n].count
                ? (int)pattern.tracks[n].notes[0].vel : -1;
            break;
        case 8:
            *got = pattern.tracks[n].count
                ? (int)pattern.tracks[n].notes[0].dur : -1;
            break;
        case 9: *got = pattern.tracks[n].ctrl_count; break;
        case 10: *got = pattern.tracks[n].volume; break;
        case 11: *got = rt8_track_bars(&pattern, n); break;
        case 12: case 13: {
            int i, v = -1;
            for (i = 0; i < pattern.tracks[n].count; i++) {
                int nv = pattern.tracks[n].notes[i].vel;
                if (v < 0 || (which == 12 ? nv < v : nv > v))
                    v = nv;
            }
            *got = v;
            break;
        }
        default: *got = -1; break;
        }
    } else
        return 0;
    return 1;
}
#endif
