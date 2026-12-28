# RT8 core design

Why the portable core is shaped the way it is. The user is
non-technical and a previous firmware froze on him, so every
choice here trades features for "it cannot get stuck or lose the
music."

## Timing model: 96 PPQN

Everything is integer ticks at 96 per quarter note.

- 96 is divisible by every grid musicians actually use at this
  resolution: quarter 96, 8th 48, 16th 24, 32nd 12, 8th-triplet
  32, 16th-triplet 16. Quantize grids are exact integers, never
  approximations.
- A pattern is `bars × beats_per_bar × 96` ticks (bars 1–128,
  beats 3/4/6; 128 bars of 4/4 = 49,152 ticks, of 6/8 = 73,728).
  128 is the clean ceiling: bars stays one byte in the pattern
  and the saved format (0.1.0/0.2.0 songs load unchanged, format
  still v1), note durations stay u16 (max 65,535 ticks, so a
  note held over a whole 128-bar 6/8 loop saturates instead of
  wrapping), and MIDI Song Position (14-bit 16ths) addresses
  1,023 bars of 4/4, well past the limit. Bars are room; notes
  are the real limit (512/track RAM, ~2,037/slot flash). Because every allowed beats-per-bar value times
  96 is divisible by every grid, grid lines always land inside
  the loop and the last grid line is the loop end itself — which
  is what makes "quantize wraps to tick 0" well-defined.
- MIDI clock is 24 ppqn, exactly 4 ticks per clock, so external
  sync divides cleanly. `rt8_ext_bpm_x10` converts a clock
  interval to tempo and rejects anything outside 20–300 BPM, so
  noise on the cable reads as "no clock," not a tempo jump.
- Tempo is stored as `bpm_x10` (tenths) and tick period as
  integer microseconds (`rt8_us_per_tick`, rounded to nearest).
  No floating point anywhere: the same code runs identically on
  the host tests and the MCU, with no FPU or soft-float surprises.
- Ticks handed to the recorder may be pattern-relative or a
  monotonic counter. Note-off computes duration wrap-aware either
  way, clamps at the loop end, and enforces a 6-tick minimum so a
  short tap is never recorded as a zero-length (invisible) note.

Notes are stored sorted by (start, note) and insertion keeps them
sorted. Playback is then a linear scan with a per-track cursor —
no searching, no allocation, worst-case work per tick is bounded
by the notes starting on that tick.

## Fixed storage, no malloc

`rt8_pattern_t` is a fixed ~49 KB struct (8 tracks ×
(512 notes + 256 controller events) × 8 bytes, plus headers). There is no heap to fragment, no
allocation that can fail mid-performance, and no pointer that can
dangle. A full track refuses new notes with `-1`; the music
already there is untouched. Callers allocate the pattern and the
undo slot statically — the API never puts a whole pattern on the
stack (undo swaps in 64-byte chunks for exactly this reason).

Every entry point validates before it mutates: bad indexes,
NULLs, note/velocity out of range, corrupt serialized data. In
particular `rt8_deserialize` runs a full validation pass (magic,
version, length, CRC32, every field range, sorted starts) before
writing a single byte of the destination, so loading a corrupt
flash slot leaves the current pattern playing.

## Quantize

Quantize moves each note start toward the nearest grid line by a
strength percentage (0–100, clamped; movement rounded to the
nearest tick):

- Nearest-line with ties going to the later line matches how
  players feel "on the beat" and is easy to explain.
- Strength below 100 keeps some human timing; 50% is the classic
  "tighten but don't sterilize" setting.
- A start near the loop end whose nearest line is the loop end
  wraps to tick 0, so a note played a hair early for the downbeat
  lands on the downbeat instead of being stuck at the end.
- Durations are preserved (quantize is about *when*, not *how
  long*); a duration may then extend past the loop end and
  playback clamps/wraps the note-off.
- After moving, the track is re-sorted (insertion sort, ≤512
  notes, stable) and exact duplicates — same pitch landing on the
  same tick — merge into one note keeping the longest duration
  and highest velocity. Without merging, quantizing a flam or a
  doubled take would leave stacked identical notes that retrigger
  weirdly.

Quantize is destructive, so callers are expected to snapshot for
undo first (see below). The core does not snapshot automatically:
when to snapshot is a UI decision (e.g. once per button press,
not once per track inside `rt8_quantize_all`).

## Undo scope: one level, swap semantics

Undo is a single snapshot slot (`rt8_undo_t`, pattern-sized).
`rt8_undo_restore` **swaps** the live pattern with the snapshot
instead of copying it out, which gives redo for free: restore
again and the edit comes back; again and it's undone. Taking a
new snapshot overwrites the slot.

Scope decisions:

- **Whole-pattern snapshots**, not per-track or per-edit diffs.
  A diff/undo-stack engine is exactly the kind of clever code
  that corrupts state; a whole-pattern memcpy cannot be half-applied.
  It also means undo covers *everything* uniformly — quantize,
  erase, clear, tempo/bar changes, a bad recording pass.
- **One level only.** Multi-level history would need either
  several pattern-sized slots or a diff format, and "undo, undo, undo"
  is rarely what a loop-recorder user wants; "oops, put it back"
  is. One level plus redo-by-swap covers that with zero
  bookkeeping to get wrong.
- The caller decides when to snapshot — normally right before a
  destructive operation. Restoring with no snapshot is a harmless
  `-1`, so the UI can wire the undo button unconditionally.

## Serialization

A versioned, explicit-little-endian binary format with a CRC32
trailer (see README for the layout), sized `RT8_SERIAL_MAX`
32,820 bytes worst case and 52 bytes empty. Explicit byte layout
(not a struct dump) means flash images survive compiler/packing
changes and can be read by the companion app. CRC32 is bitwise —
no 1 KB table — because saving is infrequent and even a full
pattern checksums in ~260k simple iterations.

## What is deliberately not here

- No playback engine, MIDI I/O, or UI: the firmware owns those
  and drives this core.
- No song mode / pattern chaining, no per-note probability or
  micro-timing beyond ticks. (Controller recording arrived in
  0.5.0 behind the serialization version bump, as planned.)

## Controllers, mixer, per-track lengths (0.5.0)

- **Controller events** live beside notes, sorted, fixed-size
  (256/track). Sustain pedal is stored as state changes only
  (normalized 0/127) and quantizes with the notes; bend and
  other CCs are thinned on entry (one event per 6 ticks per
  controller, tiny changes dropped, return-to-center always
  kept) so a wiggly wheel cannot eat the event room. CC7 is
  the mixer's and CC120/123 are panic — never recorded.
  `rt8_ctrl_state_at` chases state wrap-aware for mid-loop
  starts; the firmware sends pedal-up/bend-center on stop,
  mute, delete and undo, and closes a take with a pedal-up /
  bend-center if the player punches out still holding them.
  In a saved slot, notes + controller events share the
  ~2,000-event room (8 bytes each) — said plainly to the user.
- **Mixer volume** per track (0–127, 100 = as recorded) is
  sent as CC7 at song start and on change, and scales outgoing
  velocity (including the internal drums). Both, because some
  gear ignores CC7 and some sounds only respond to it.
- **Per-track bars**: each track loops at its own length inside
  the song (song length = longest track / set explicitly).
  Track bars 0 means "follow the song", which is what old songs
  migrate to and what the global BARS knob moves; setting a
  track's bars makes it explicit. Recording, editor, quantize
  and erase all wrap at the track's own loop.
- Serialization v2 adds track bars/volume/controller events;
  v1 files load unchanged in behaviour.
