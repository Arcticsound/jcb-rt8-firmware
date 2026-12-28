#!/usr/bin/env python3
"""Generate demo/demo_pattern.mid for the JCB RT8 MIDI Recorder.

Pure Python stdlib. Writes a Standard MIDI File (format 1,
96 PPQN to match the RT8 core) holding a musical 4-bar loop,
Am - F - C - G at 120 BPM, one RT8 track per MIDI track:

    track 1 (ch 1)  Bass
    track 2 (ch 2)  Chords
    track 3 (ch 3)  Melody
    track 4 (ch 4)  Hats   (GM note 42, as notes)
    track 5 (ch 5)  Kick   (GM note 36, as notes)
    track 6 (ch 6)  Snare  (GM note 38, as notes)
    track 7 (ch 7)  Arp
    track 8 (ch 10) Drums (2-bar loop, played twice: the RT8
                    per-track-length idea in MIDI form)
Chords carry sustain-pedal (CC64) changes, melody carries pitch
bend, and every track starts with its mixer volume (CC7).

The drum tracks use General MIDI drum note numbers on their own
channels (the RT8 keeps tracks on channels 1-8), so routing those
channels to a drum kit makes them sound as named.

Usage: python3 tools/make_demo.py [output.mid]
Default output: ../demo/demo_pattern.mid relative to this script.
"""

import struct
import sys
from pathlib import Path

PPQN = 96
BAR = 4 * PPQN          # 384 ticks, 4/4
BARS = 4
LOOP = BAR * BARS       # 1536 ticks
TEMPO_US = 500_000      # 120 BPM

# One chord per bar: Am, F, C, G.
BASS_ROOTS = [33, 29, 36, 31]                       # A1 F1 C2 G1
CHORDS = [[57, 60, 64], [53, 57, 60],
          [55, 60, 64], [55, 59, 62]]               # triads
PADS = [[45, 52, 57], [41, 48, 53],
        [43, 48, 55], [43, 50, 55]]                 # lower voicings
ARPS = [[57, 60, 64, 69], [53, 57, 60, 65],
        [55, 60, 64, 67], [55, 59, 62, 67]]         # chord tones + octave


def bass_notes():
    notes = []
    steps = [0, 0, 12, 0, 7, 0, 12, 7]  # root/octave/fifth eighths
    for bar, root in enumerate(BASS_ROOTS):
        for i, step in enumerate(steps):
            notes.append((bar * BAR + i * 48, 40, root + step,
                          105 if i % 2 == 0 else 90))
    return notes


def chord_notes():
    notes = []
    for bar, triad in enumerate(CHORDS):
        for hit in (0, 192):  # two half-note stabs per bar
            for note in triad:
                notes.append((bar * BAR + hit, 180, note, 78))
    return notes


def melody_notes():
    # (eighth-note offset in bar, length in eighths, MIDI note)
    phrases = [
        [(0, 1, 69), (1, 1, 72), (2, 1, 76), (3, 1, 74),
         (4, 1, 72), (5, 1, 71), (6, 1, 69), (7, 1, 67)],   # Am
        [(0, 1, 69), (1, 1, 72), (2, 1, 77), (3, 1, 76),
         (4, 1, 74), (5, 1, 72), (6, 2, 69)],               # F
        [(0, 1, 67), (1, 1, 72), (2, 1, 76), (3, 1, 79),
         (4, 1, 76), (5, 1, 74), (6, 1, 72), (7, 1, 71)],   # C
        [(0, 1, 74), (1, 1, 71), (2, 1, 67), (3, 1, 71),
         (4, 1, 74), (5, 2, 79), (7, 1, 71)],               # G
    ]
    notes = []
    for bar, phrase in enumerate(phrases):
        for offset, length, note in phrase:
            notes.append((bar * BAR + offset * 48, length * 48 - 6,
                          note, 100))
    return notes


def hat_notes():
    notes = []
    for step in range(LOOP // 24):  # every 16th
        accent = step % 2 == 1      # offbeat 8ths louder
        notes.append((step * 24, 6, 42, 72 if accent else 46))
    return notes


def kick_notes():
    notes = []
    for bar in range(BARS):
        for beat in (0, 96, 192, 288):  # four on the floor
            notes.append((bar * BAR + beat, 20, 36, 115))
    return notes


def snare_notes():
    notes = []
    for bar in range(BARS):
        for beat in (96, 288):          # beats 2 and 4
            notes.append((bar * BAR + beat, 20, 38, 105))
    # little fill at the end of bar 4
    notes.append((3 * BAR + 336, 12, 38, 80))
    notes.append((3 * BAR + 360, 12, 38, 90))
    return notes


def arp_notes():
    notes = []
    pattern = [0, 1, 2, 3, 2, 1]  # up-down, 16th notes
    for bar, tones in enumerate(ARPS):
        for step in range(16):
            notes.append((bar * BAR + step * 24, 18,
                          tones[pattern[step % len(pattern)]], 62))
    return notes


def drum_notes():
    # One 2-bar loop; build_midi repeats it under the 4-bar song.
    notes = []
    for bar in range(2):
        for beat in (0, 192):
            notes.append((bar * BAR + beat, 20, 36, 115))
        for beat in (96, 288):
            notes.append((bar * BAR + beat, 20, 38, 105))
        for step in range(16):
            notes.append((bar * BAR + step * 24, 6, 42,
                          72 if step % 2 else 46))
    return notes


def pad_notes():
    notes = []
    for bar, voicing in enumerate(PADS):
        for note in voicing:
            notes.append((bar * BAR, BAR - 12, note, 55))
    return notes


# (name, channel, GM program, notes, mixer volume, extra events)
# Notes are (start, dur, note, vel); extras are (tick, bytes).
def pedal_events():
    ev = []
    for bar in range(BARS):
        ev.append((bar * BAR, bytes([0xB1, 64, 127])))
        ev.append((bar * BAR + 360, bytes([0xB1, 64, 0])))
    return ev


def bend_events():
    ev = []
    for bar in range(BARS):
        base = bar * BAR + 96
        for i, val in enumerate((8192, 9000, 10000, 10922,
                                 10000, 9000, 8192)):
            ev.append((base + i * 12,
                       bytes([0xE2, val & 0x7F, val >> 7])))
    return ev


TRACKS = [
    ("Bass",   0, 32,   bass_notes(),   100, []),
    ("Chords", 1, 4,    chord_notes(),  90,  pedal_events()),
    ("Melody", 2, 80,   melody_notes(), 110, bend_events()),
    ("Hats",   3, None, hat_notes(),    70,  []),
    ("Kick",   4, None, kick_notes(),   100, []),
    ("Snare",  5, None, snare_notes(),  95,  []),
    ("Arp",    6, 81,   arp_notes(),    65,  []),
    ("Drums2Bar", 9, None,
     drum_notes() + [(s + 2 * BAR, d, n, v)
                     for s, d, n, v in drum_notes()], 100, []),
]


def vlq(value):
    """MIDI variable-length quantity."""
    if value < 0:
        raise ValueError("negative delta time")
    out = [value & 0x7F]
    value >>= 7
    while value:
        out.append(0x80 | (value & 0x7F))
        value >>= 7
    return bytes(reversed(out))


def meta(kind, data):
    return b"\xff" + bytes([kind]) + vlq(len(data)) + data


def chunk(tag, data):
    return tag + struct.pack(">I", len(data)) + data


def track_chunk(name, channel, program, notes, volume=100,
                extras=()):
    events = []  # (tick, order, bytes); note-offs sort before note-ons
    events.append((0, 0, meta(0x03, name.encode("ascii"))))
    if program is not None:
        events.append((0, 1, bytes([0xC0 | channel, program])))
    events.append((0, 1, bytes([0xB0 | channel, 7, volume])))
    for tick, data in extras:
        events.append((tick, 1, data))
    for start, dur, note, vel in notes:
        if not (0 <= start < LOOP and dur >= 1 and start + dur <= LOOP):
            raise ValueError(f"note outside loop: {name} {start}+{dur}")
        if not (0 <= note <= 127 and 1 <= vel <= 127):
            raise ValueError(f"bad note/velocity: {name} {note} {vel}")
        events.append((start, 2, bytes([0x90 | channel, note, vel])))
        events.append((start + dur, 1, bytes([0x80 | channel, note, 0])))
    events.sort(key=lambda e: (e[0], e[1]))

    out = bytearray()
    last = 0
    for tick, _order, data in events:
        out += vlq(tick - last)
        out += data
        last = tick
    out += vlq(LOOP - last)          # pad the track to the loop end
    out += meta(0x2F, b"")           # end of track
    return chunk(b"MTrk", bytes(out))


def build_midi():
    conductor = bytearray()
    conductor += vlq(0) + meta(0x03, b"RT8 Demo Am-F-C-G")
    conductor += vlq(0) + meta(0x58, bytes([4, 2, 24, 8]))  # 4/4
    conductor += vlq(0) + meta(0x51, TEMPO_US.to_bytes(3, "big"))
    conductor += vlq(LOOP) + meta(0x2F, b"")

    header = chunk(b"MThd", struct.pack(">HHH", 1, 1 + len(TRACKS), PPQN))
    body = chunk(b"MTrk", bytes(conductor))
    for name, channel, program, notes, volume, extras in TRACKS:
        body += track_chunk(name, channel, program, notes,
                            volume, extras)
    return header + body


def main(argv):
    if len(argv) > 1:
        out_path = Path(argv[1])
    else:
        out_path = Path(__file__).resolve().parent.parent / "demo" \
            / "demo_pattern.mid"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    data = build_midi()
    out_path.write_bytes(data)
    total = sum(len(t[3]) for t in TRACKS)
    print(f"wrote {out_path} ({len(data)} bytes, "
          f"{len(TRACKS)} tracks + conductor, {total} notes, "
          f"{BARS} bars at {PPQN} PPQN, 120 BPM)")
    for name, channel, _program, notes, _v, _e in TRACKS:
        print(f"  ch {channel + 1}: {name} ({len(notes)} notes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
