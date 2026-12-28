/*
 * rt8.h - JCB RT8 MIDI Recorder, portable core.
 *
 * Tiny, allocation-free pattern engine for the FM-1 firmware.
 * C11, no malloc, no floating point. All storage is caller-owned:
 * allocate rt8_pattern_t / rt8_undo_t statically (they are ~32 KB
 * each), never on a small embedded stack.
 *
 * Timing: 96 ticks per quarter note (PPQN). A pattern is a loop of
 * bars * beats_per_bar * 96 ticks. Note starts are ticks inside the
 * loop, always kept sorted by (start, note) within each track.
 *
 * Every function is defensive: NULL pointers and out-of-range
 * arguments are rejected/no-ops rather than crashing. Stability
 * over features.
 */
#ifndef RT8_H
#define RT8_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT8_PPQN 96
#define RT8_TRACKS 8
#define RT8_MAX_NOTES_PER_TRACK 512
/* Controller events (sustain pedal, pitch bend, mod wheel, other
 * CCs) per track. Bend/mod streams are thinned on the way in
 * (see rt8_ctrl_add), so 256 is minutes of pedal work or a long
 * bend phrase. In a saved slot, notes and controller events
 * share the same ~2,000-event room (8 bytes each). */
#define RT8_MAX_CTRL_PER_TRACK 256
#define RT8_CC_SUSTAIN 64
#define RT8_CC_MOD 1
#define RT8_BEND_CENTER 8192

/* Longest pattern, in bars. 128 bars is a whole song at any
 * normal tempo, and it is the clean ceiling for this design:
 * bars is one byte in the pattern and in the saved format
 * (so 0.1.0/0.2.0 songs load unchanged), a 128-bar 6/8 loop is
 * 73,728 ticks (note starts are u32, durations u16 = up to
 * 65,535 ticks, ~170 bars of 4/4), and MIDI Song Position
 * (14-bit, in 16th notes) addresses 1,023 bars of 4/4, so
 * external sync position never runs out before the loop does.
 * Bars are room; notes are the real limit (512 per track in
 * RAM, about 2,000 per saved slot in flash). */
#define RT8_MAX_BARS 128

/* Shortest note the recorder will store (a 64th note at 96 PPQN). */
#define RT8_MIN_DUR_TICKS 6

/* Serialization format version written by rt8_serialize().
 * Version 2 adds per-track bars, mixer volume and controller
 * events; rt8_deserialize still reads version 1 (0.1.0-0.4.0
 * songs: every track gets the song's bars, volume 100, no
 * controller events). */
#define RT8_SERIAL_VERSION 2

/* Worst-case serialized size: 16-byte header, per track an 8-byte
 * header plus 8 bytes per note and per controller event, 4-byte
 * CRC32 trailer. */
#define RT8_SERIAL_MAX \
    (16u + (uint32_t)RT8_TRACKS * \
               (8u + (uint32_t)RT8_MAX_NOTES_PER_TRACK * 8u \
                + (uint32_t)RT8_MAX_CTRL_PER_TRACK * 8u) + 4u)

/* One note. start/dur are in ticks within the pattern loop.
 * Invariants (maintained by the add/record/quantize functions):
 *   start < pattern ticks, dur >= 1, note <= 127, 1 <= vel <= 127.
 * dur may extend past the loop end after quantization (duration is
 * preserved); playback must clamp or wrap the note-off. */
typedef struct {
    uint32_t start;
    uint16_t dur;
    uint8_t note;
    uint8_t vel;
} rt8_note_t;

/* One controller event: sustain pedal / mod wheel / any CC, or
 * pitch bend. Sorted by (start, type, num) within the track.
 * value: 0..127 for CC (pedal is stored normalized 0 or 127),
 * 0..16383 for bend (8192 = center). */
enum { RT8_CTRL_CC = 0, RT8_CTRL_BEND = 1 };
typedef struct {
    uint32_t start;
    uint16_t value;
    uint8_t type;     /* RT8_CTRL_* */
    uint8_t num;      /* CC number; 0 for bend */
} rt8_ctrl_t;

typedef struct {
    rt8_note_t notes[RT8_MAX_NOTES_PER_TRACK];
    rt8_ctrl_t ctrls[RT8_MAX_CTRL_PER_TRACK];
    uint16_t count;   /* notes, 0..RT8_MAX_NOTES_PER_TRACK */
    uint16_t ctrl_count;
    uint8_t channel;  /* MIDI channel 0..15 */
    uint8_t muted, solo, armed; /* booleans, stored as 0/1 */
    uint8_t bars;     /* this track's own loop length, 1..128;
                         0 = follow the song's bars (old songs) */
    uint8_t volume;   /* mixer level 0..127, 100 = as recorded */
} rt8_track_t;

typedef struct {
    rt8_track_t tracks[RT8_TRACKS];
    uint8_t bars;          /* song length 1..RT8_MAX_BARS: the
                              longest track (or set explicitly);
                              shorter tracks loop inside it */
    uint8_t beats_per_bar; /* 3, 4 or 6 */
    uint16_t bpm_x10;      /* tempo * 10, e.g. 1200 = 120.0 BPM */
} rt8_pattern_t;

/* ---- Pattern basics ------------------------------------------------- */

/* Total loop length in ticks: bars * beats_per_bar * RT8_PPQN.
 * Returns 0 for NULL or a pattern with zero bars/beats. */
uint32_t rt8_pattern_ticks(const rt8_pattern_t *p);

/* One track's loop length in ticks: its own bars (or the song's
 * bars when track bars is 0), times beats. 0 for invalid. */
uint32_t rt8_track_ticks(const rt8_pattern_t *p, int track);
uint8_t rt8_track_bars(const rt8_pattern_t *p, int track);

/* Set a track's own loop length (1..128 bars). Notes/controllers
 * starting past the new end are erased. The song length grows to
 * the longest track. Returns 0, or -1 if invalid. */
int rt8_track_set_bars(rt8_pattern_t *p, int track, int bars);

/* Mixer: scale a velocity by a track volume (100 = unchanged,
 * 0 = silent, 127 = a little hotter with a soft knee so hard
 * notes are not all clamped to 127 and dynamics survive;
 * vel 0 and volume 0 both give 0 so note-offs stay note-offs). */
uint8_t rt8_scale_vel(uint8_t vel, uint8_t volume);

/* ---- Controller events (pedal / bend / mod / CC) ------------------ */

/* Add a controller event at tick (wrapped into the track loop),
 * keeping sort order. Pedal (CC64) is stored as state changes
 * only, normalized to 0/127: a repeat of the current state is a
 * no-op success. Bend and other CCs are thinned: an event within
 * 6 ticks of the previous same-controller event replaces it, and
 * a tiny change (bend < 32 of 16383, CC < 2) that is not a return
 * to center/zero is dropped, so a wiggly wheel cannot eat the
 * event room. Returns 0 stored-or-thinned, -1 full/invalid.
 * CC7 (volume) is the mixer's, and CC120/123 are panic buttons:
 * all three are refused here so they can never be recorded. */
int rt8_ctrl_add(rt8_pattern_t *p, int track, uint32_t tick,
                 uint8_t type, uint8_t num, uint16_t value);

/* Controller state at a loop position (for chasing when playback
 * starts mid-loop): last event of this type/num at or before pos,
 * wrapping to the loop end. Returns 1 and sets *value if found. */
int rt8_ctrl_state_at(const rt8_pattern_t *p, int track, uint32_t pos,
                      uint8_t type, uint8_t num, uint16_t *value);

/* Delete controller events: num < 0 deletes every controller on
 * the track; otherwise only that CC (type RT8_CTRL_CC) or bend
 * (type RT8_CTRL_BEND). Returns how many were removed. */
int rt8_ctrl_clear(rt8_pattern_t *p, int track, int type, int num);

/* Reset to defaults: 4 bars, 4/4, 120.0 BPM, tracks 1-7 on MIDI
 * channels 0..6, track 8 on channel 9 (MIDI channel 10, the drum
 * channel, so the drum track is there without any setup), track 0
 * armed, everything else empty/clear. */
void rt8_pattern_init(rt8_pattern_t *p);

/* Insert a note into a track keeping (start, note) sort order.
 * The caller is responsible for wrapping start into the pattern;
 * use rt8_pattern_add_note() if that has not been done.
 * Returns 0 on success, -1 if the track is full or an argument is
 * invalid (NULL, dur == 0, note > 127, vel == 0 or vel > 127). */
int rt8_track_add(rt8_track_t *t, uint32_t start, uint16_t dur,
                  uint8_t note, uint8_t vel);

/* Add a note to a pattern track. start wraps modulo the pattern
 * length; dur is clamped so the note ends at or before the loop
 * end, with a minimum of 1 tick (dur == 0 is treated as 1).
 * Returns 0 on success, -1 if full/invalid (bad track index,
 * note > 127, vel == 0 or vel > 127, empty pattern). */
int rt8_pattern_add_note(rt8_pattern_t *p, int track, uint32_t start,
                         uint16_t dur, uint8_t note, uint8_t vel);

/* Remove notes whose start lies in [from, to). If to < from the
 * range wraps across the loop end: [from, end) plus [0, to).
 * from == to removes nothing; a forward range covering at least
 * the whole pattern (e.g. from=0, to=pattern ticks) removes all.
 * Returns the number removed, or -1 for invalid arguments. */
int rt8_track_erase_range(rt8_pattern_t *p, int track,
                          uint32_t from, uint32_t to);

/* Empty one track. Channel/muted/solo/armed are preserved. */
void rt8_track_clear(rt8_pattern_t *p, int track);

/* ---- Note editing (the track editor page) --------------------------- */

/* Index of the first note in a track with exactly this start and
 * pitch, or -1 if there is none (or arguments are invalid). */
int rt8_note_find(const rt8_pattern_t *p, int track, uint32_t start,
                  uint8_t note);

/* Delete the note at index in a track; later notes shift down.
 * Returns 0 on success, -1 for an invalid track/index. */
int rt8_note_delete(rt8_pattern_t *p, int track, int index);

/* Move the note at index to a new start (wrapped into the loop)
 * and pitch, keeping duration (clamped at the loop end, min 1)
 * and velocity. The track is re-sorted. Returns the note's new
 * index, or -1 for invalid arguments (pattern unchanged then). */
int rt8_note_move(rt8_pattern_t *p, int track, int index,
                  uint32_t new_start, uint8_t new_note);

/* Change a note's duration (clamped at the loop end, min 1; 0 is
 * treated as 1) and velocity. Returns 0, or -1 if invalid. */
int rt8_note_set(rt8_pattern_t *p, int track, int index,
                 uint16_t dur, uint8_t vel);

/* Step-grid toggle: if a note with this pitch starts exactly at
 * start (wrapped), delete it and return 0; otherwise add one with
 * this duration/velocity and return 1. -1 if invalid or full.
 * This is the drum-grid / step-entry building block. */
int rt8_note_toggle(rt8_pattern_t *p, int track, uint32_t start,
                    uint8_t note, uint16_t dur, uint8_t vel);

/* ---- Quantize ------------------------------------------------------- */

enum {
    RT8_Q_OFF = 0,
    RT8_Q_4,   /* quarter notes:        96 ticks */
    RT8_Q_8,   /* eighth notes:         48 ticks */
    RT8_Q_16,  /* sixteenth notes:      24 ticks */
    RT8_Q_32,  /* thirty-second notes:  12 ticks */
    RT8_Q_8T,  /* eighth triplets:      32 ticks */
    RT8_Q_16T  /* sixteenth triplets:   16 ticks */
};

/* Grid size in ticks for a quantize enum value.
 * Returns 0 for RT8_Q_OFF and for any unknown value. */
int rt8_quantize_grid_ticks(int grid);

/* Move note starts toward the nearest grid line. strength_pct is
 * clamped to 0..100 (100 = snap fully, 50 = move halfway, rounded
 * to the nearest tick). A start exactly between grid lines moves
 * to the later line; a start near the loop end may wrap to tick 0.
 * Durations are kept. Afterwards the track is re-sorted and exact
 * duplicates (same note and start) are merged, keeping the longest
 * duration and highest velocity of the merged notes.
 * No-op for RT8_Q_OFF, unknown grids, or an invalid track. */
void rt8_quantize_track(rt8_pattern_t *p, int track, int grid,
                        int strength_pct);

/* Quantize every track; same semantics as rt8_quantize_track(). */
void rt8_quantize_all(rt8_pattern_t *p, int grid, int strength_pct);

/* ---- Undo (single level, swap semantics) ---------------------------- */

/* One undo slot. Snapshot before a destructive edit, restore to
 * undo it. Restore SWAPS the current pattern with the snapshot,
 * so calling restore again redoes the edit, and again undoes it,
 * toggling forever. There is no multi-level history: a new
 * snapshot overwrites the old one. See README.md. */
typedef struct {
    rt8_pattern_t pattern;
    uint8_t valid; /* nonzero once a snapshot has been taken */
} rt8_undo_t;

void rt8_undo_snapshot(rt8_undo_t *u, const rt8_pattern_t *p);

/* Swap *p with the snapshot. Returns 0 on success, -1 if there is
 * no snapshot (or NULL arguments); *p is unchanged on failure. */
int rt8_undo_restore(rt8_undo_t *u, rt8_pattern_t *p);

/* ---- Recording helper ----------------------------------------------- */

/* Tracks notes currently held down while recording, per pitch.
 * Ticks may be pattern-relative (0..pattern ticks-1, wrapping at
 * the loop) or a monotonic tick counter; both are handled.
 * A repeated note-on for a held pitch restarts that note. */
typedef struct {
    uint32_t on_tick[128];
    uint8_t on_vel[128];
    uint8_t active[128];
} rt8_rec_t;

void rt8_rec_init(rt8_rec_t *r);

/* Remember a held note. Ignores note > 127 and vel == 0 or > 127
 * (a velocity-0 note-on is a note-off in MIDI; call
 * rt8_rec_note_off() for it). */
void rt8_rec_note_on(rt8_rec_t *r, uint8_t note, uint8_t vel,
                     uint32_t tick);

/* Update the velocity of a note still held, without restarting
 * it. Panel keys can report a firmer landing a few milliseconds
 * after the first contact (the top row's probe peak, a bounce);
 * the recorded note should keep that touch, not the first
 * partial reading. Returns 1 if a held note was updated. */
int rt8_rec_set_vel(rt8_rec_t *r, uint8_t note, uint8_t vel);

/* Close a held note and add it to the pattern track. Duration is
 * tick - on_tick, wrap-aware across the loop end, with a minimum
 * of RT8_MIN_DUR_TICKS (still clamped at the loop end). The held
 * note is cleared even if the track is full.
 * Returns 1 if a note was added, 0 if the pitch was not held,
 * the arguments are invalid (held state kept), or the track
 * could not take the note. */
int rt8_rec_note_off(rt8_rec_t *r, rt8_pattern_t *p, int track,
                     uint8_t note, uint32_t tick);

/* Close every held note at tick (loop end / stop pressed).
 * No-op for invalid arguments (held state kept). */
void rt8_rec_flush(rt8_rec_t *r, rt8_pattern_t *p, int track,
                   uint32_t tick);

/* ---- Clock math (integer only) -------------------------------------- */

/* Microseconds per tick (96 PPQN) at bpm_x10, rounded to nearest.
 * 120.0 BPM -> 5208. Returns 0 for bpm_x10 == 0. */
uint32_t rt8_us_per_tick(uint16_t bpm_x10);

/* Convert a MIDI clock interval (24 clocks per quarter note) in
 * microseconds to bpm_x10, rounded to nearest. Returns 0 for
 * absurd input: 0, or a result outside 20.0..300.0 BPM. */
uint32_t rt8_ext_bpm_x10(uint32_t us_per_clock24);

/* ---- Serialization (flash storage / export) ------------------------- */

/* Serialize a pattern, explicit little-endian:
 *   'R','T','8','P', version, bars, beats_per_bar, reserved,
 *   bpm_x10 (u16), track count, reserved, total length (u32),
 *   then per track: channel, flags (bit0 muted, bit1 solo,
 *   bit2 armed), count (u16), then count notes of
 *   start (u32), dur (u16), note, vel;
 *   finally CRC32 (u32) over all preceding bytes.
 * Validates the pattern first (bars 1..128, beats 3/4/6,
 * bpm_x10 100..4000, channels 0..15, counts, note ranges, sorted
 * starts). Returns bytes written, or 0 on invalid pattern, NULL,
 * or insufficient capacity (nothing is written then). */
uint32_t rt8_serialize(const rt8_pattern_t *p, uint8_t *buf,
                       uint32_t cap);

/* Parse a serialized pattern. Validates magic, version, total
 * length, CRC32 and every field range before touching *p, so a
 * corrupt buffer leaves the current pattern intact.
 * Returns 0 on success, -1 on any validation failure. */
int rt8_deserialize(rt8_pattern_t *p, const uint8_t *buf,
                    uint32_t len);

/* CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320), as in zlib.
 * rt8_crc32("123456789", 9) == 0xCBF43926. NULL/empty -> 0. */
uint32_t rt8_crc32(const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* RT8_H */
