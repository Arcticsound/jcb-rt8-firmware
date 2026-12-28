# JCB RT8 MIDI Recorder - FM-1 firmware

An 8-track MIDI loop recorder for the M-VAVE FM-1, in the spirit of
the Alesis MMT-8. Version 0.7.1
(touch sensitivity on playback; 0.7.0 sample drums: original built-in kit + import of John's own
drum samples; 0.6.0 added editor note fixing, 0.5.1 the
pencil-sketch intro picture). Almost no DSP - a metronome click
and a sample drum kit for channel-10 tracks (playing samples is
lighter than the synth kit it replaced; storage is the limit) -
so it stays light and stable. The sequencer core is
`../core/rt8.c`, the drum engine `../core/drums.c`; this
directory is the fm1-base app around it (`app/app.c`), the logo
conversion, simulator tests, and a demo.

## Build (least invasive route)

The vendored fm1-base in the MIRAGE-1 tree is used read-only; the
build writes only into `jcb-rt8/firmware/app/build/` (plus
`jcb-rt8/firmware/firmware.json`). The toolchain/venv already
inside that fm1-base are reused as-is. No copy of fm1-base needed.

```sh
cd jcb-rt8
python3 tools/sync_firmware_sources.py   # core rt8 + drums -> firmware/app/
python3 tools/make_logo.py               # intro picture -> firmware/app/logo.h
cd <fm1-base checkout>
python3 tools/build.py ../../../jcb-rt8/firmware/app --host   # simulator
python3 tools/build.py ../../../jcb-rt8/firmware/app          # device .fwsc
```

Outputs: `firmware/app/build/host/jcb-rt8_host`,
`firmware/app/build/jcb-rt8.bin`, `firmware/app/build/jcb-rt8.fwsc`
(package identity `FM-1_32`, distinct from MIRAGE-1's `FM-1_31`;
USB product "JCB RT8").

Core portability notes: `core/drums.c` is freestanding-clean
(no `<string.h>`, no libm, no float, and no 64-bit division -
the target has no `__udivdi3`/`__divdi3`; its divisions are
bounded 32-bit, `mul_div_u32`). Two older notes (worked around
here without editing `core/rt8.c`):

- `core/rt8.c` includes `<string.h>`, which the freestanding FM-1
  target does not have, and uses `memmove`, which the platform libc
  does not provide. The sync script rewrites the include into
  freestanding declarations in the synced copy; `app.c` provides a
  bounded `memmove`.
- `rt8_us_per_tick()` uses a 64-bit divide (`__udivdi3`), which the
  target has no libcall for. `app.c` computes the same value in
  32 bits and does not call the core function, so it is
  garbage-collected out of the image.

## Tests

```sh
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim.txt /tmp/rt8sim    # record/quantize/undo/
                                              # clock/save/slots/EXT
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim2.txt /tmp/rt8sim   # quantize-on-record,
                                              # overdub, autosave,
                                              # replace, 3/4+6/8, Continue
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim3.txt /tmp/rt8sim3   # editor/hold-REC/drums
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim4.txt /tmp/rt8sim4   # 128 bars: set/edit/
                                              # follow/save/shrink
firmware/app/tests/sim5.txt /tmp/rt8sim5
                                              # USB HOST: two FM-1s,
                                              # clock/notes both ways
firmware/app/tests/sim6.txt /tmp/rt8sim6
                                              # Bluetooth: peripheral
                                              # + central sync
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim7.txt /tmp/rt8sim7   # pedal/bend/mod,
                                              # mixer, 2-bar drums,
                                              # clear ctrl, reboot
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim8.txt /tmp/rt8sim8  # PRESET note fix
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim9.txt /tmp/rt8sim9  # sample kit: built-in
                                              # at boot, DRUM KIT row
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/sim10.txt /tmp/rt8sim10 # touch: soft/hard
                                              # every input, playback
firmware/app/build/host/jcb-rt8_host \
    firmware/app/tests/demo.txt firmware/demo # demo.wav + screenshots
node tools/test_loader.mjs                    # pack7 + kit golden bytes
make test && make test-drums                  # core + drum engine
# companion files against the simulator (ls shows drumkit.rt8k
# 204/45024; put/get a kit byte-identical, rm clears it):
cd <fm1-base checkout>
python3 tools/fm1_companion.py ls --serve-cmd \
  "firmware/app/build/host/jcb-rt8_host --serve"
```

## Design

- **Pages.** Logo home page at power-on (John's pencil-sketch
  intro picture, "Jcb RT8 / Real Time Midi Composer", full frame
  scaled to 240x222 above the 18-row footer bar, 256-colour
  palette + PackBits, ~54 KB in flash, decoded per canvas band;
  replaced the chrome JCB logo in 0.5.1). It stays until a button selects something else;
  keys and knobs never leave it. **GLO** (or HOME) always returns
  to the picture, even mid-song, without disturbing playback.
  **SEQ** = tracks page, **EDIT** cycles track editor -> mixer ->
  setup -> tracks.
- **Pedal / bend / mod (0.5.0, John's top priority).** Sustain
  pedal (CC64), pitch bend, mod wheel and other CCs record into
  armed tracks from every input (USB, USB host, BLE, TRS in),
  thinned by the core, and play back on the track channel.
  Pedal quantizes with the notes; bend/mod do not. The editor
  shows a pedal span + bend dots lane and a PED/BEND count;
  setup CLEAR PEDAL/BEND deletes a track's controllers (ARP
  undoes). Stop/mute/solo/delete/undo always send pedal-up +
  bend-center; punching out with the pedal down records the
  release. CC7/CC120/CC123 are never recorded.
- **Mixer (0.5.0).** EDIT, EDIT again: eight faders. SELECT =
  track, PRESET = volume (K1 fine), K4 = that track's loop
  bars, LFO mute, SEL solo. Saved with the song. Default 100 =
  as recorded. Loudness law (0.7.1, John's report: live touch
  was there, playback flat): recorded velocity was always
  stored exactly, but playback scaled velocity by volume AND
  sent CC7 = volume, applying mixer gain twice. Now external
  velocity goes out exact (soft-knee boost only above 100, so
  hard notes never clamp flat), CC7 carries the gain once
  (100 = CC7 127), and the internal drums - no CC7 - get the
  scaled velocity. Live, editor audition and playback match.
  Tracks page shows LOUDNESS (last note played in); editor K1
  is LOUDNESS and auditions as it turns; editor notes shade
  brighter when louder. Panel keys: a firmer landing reported
  while held (top-row probe peak, bounce re-press) raises the
  recorded note; re-playing over an editor note updates its
  loudness instead of keeping the old one.
- **Per-track bars (0.5.0).** Each track loops at its own
  length (setup TRACK BARS, or K4 on the mixer; stopped only):
  a 2-bar drum loop under 16-bar chords. Song length is the
  longest track / the global BARS setting; tracks that follow
  the song move with global BARS, explicit lengths stay.
  Tracks page shows each track's bars (yellow when it differs
  from the song) and volume. Old songs migrate: every track
  follows the song, volume 100.
- **Track editor (0.2.0, pitch fix 0.6.0).** EDIT opens the
  selected track as a one-bar grid: time across, pitch rows down
  (15 drum rows on a channel-10 track, 8 on show, window scrolls
  with the picked drum), playhead while playing. SELECT =
  time cursor, ALGO = track, K1 velocity,
  K2 length, K3 grid, K4 jump to next/prev note. SEL adds/takes
  out a note at the cursor (cursor steps forward), ENV grabs a
  note so the knobs move it live (ENV drops), LFO deletes the
  note, panel keys step-enter at the cursor. Cursor landings,
  adds and moves audition the note (220 ms, frame-timed off).
  Undo snapshot before each edit (knob bursts snapshot once).
  **PRESET fixes the note under the cursor** (0.6.0, John's ask:
  "change a bad note to a good note"): semitone per click
  melodic, drum row per click on ch10, auditioned each step,
  screen shows FROM -> TO (C4 -> C#4 / KICK -> SNARE), one ARP
  undoes the whole burst; on an empty step PRESET picks the
  pitch/row for the next add, as before. OCT-/OCT+ move a picked
  melodic note an octave, else jump the cursor one bar (wraps);
  SELECT spins accelerate when fast; while playing the window
  follows the playhead's bar unless EDIT FOLLOW is off in setup
  (cursor stays put; a grabbed note pins the window).
- **Delete track (0.2.0).** Hold REC ~1 s: red progress bar from
  200 ms, then the selected track clears (snapshot first, ARP
  restores). Releasing early is a normal REC tap, acted on at
  release. Setup CLEAR TRACK remains.
- **Timing.** `APP_TICK_FAST` (10 kHz) polls MIDI in, advances the
  pattern tick by tick (96 PPQN), fires notes, and sends MIDI
  clock/start/stop by `plat_midi_rt`. Note-offs are owed through a
  sounding-note watchdog, so edits/mutes/erases can never stick a
  note. Pattern edits that could tear a scan run under `plat_lock`;
  structural edits (bars, time, slot, clock source) need a stop.
- **Recording.** Real-time from USB/TRS MIDI in (any channel) and
  the panel keys (velocity via APP_TOUCH), into every armed track.
  Loop overdub; replace mode erases the armed track as the loop
  passes. One-bar count-in with click (INT and EXT). Punch in/out
  with REC while playing. Undo snapshot before every take,
  quantize, clear, bars/time change, and song load; ARP toggles
  undo/redo.
- **Quantize.** Grid OFF/1/4/1/8/1/16/1/32/1/8T/1/16T, strength
  0-100%. FX quantizes the selected track now; quantize-on-record
  tidies armed tracks when the take ends (once, so partial
  strength does not creep).
- **Clock.** INT: tempo knob + tap (SEQ again in time), clock/
  start/stop out USB. EXT: follows incoming clock (smoothed,
  phase-corrected), Start/Continue/Stop and Song Position;
  count-in bar after Start if enabled; no clock echoed out.
  Song Position in: 14-bit 16ths address 1,023 bars of 4/4, so
  position covers the whole 128-bar loop and wraps into it.
  MIDI thru (TRS in -> USB out) never echoes back to its source
  port; USB in is not echoed to USB.
- **Pattern.** 1-128 bars (K4/setup steps 1,2,3,4,6,8,12,16,24,
  32,48,64,96,128; detents add up on a fast spin); 4/4, 3/4, 6/8
  (6/8 is 3 quarter-note
  beats per bar in the core, with an eighth-note click accenting
  1 and 4). Channel per track (default track n -> channel n),
  mute/solo/arm. Big bar/beat display and an 8-track status grid.
- **Drums (sample kit 0.7.0).** Track 8 defaults to channel 10
  and is labeled DRUMS on the tracks page and in the editor
  (0.1.0 songs with an empty track 8 on channel 8 are migrated
  on load; a track 8 with notes is untouched). Channel-10 notes
  trigger 16 sample voices (`core/drums.c`, synced into the app;
  o2 unit): kick, snare, closed/open hat, clap, rim, crash,
  ride, three toms, conga, cowbell, tambourine, shaker, clave
  (GM-ish note map incl. 35/36, 38/40, 42/44, 46), still going
  out USB MIDI. The built-in kit (63,169 B, ~3.16 s) is original
  procedural synthesis rendered offline to int8 PCM
  (`tools/make_drum_samples.py`) in the dry, punchy spirit of
  the mid-80s 8-bit sampled machines (TR-505 feel, descriptive
  only; no commercial samples). Velocity curve, preset
  level/pan per drum, setup DRUM TUNE (-12..+12) and DRUM DECAY
  (0-127, 64 normal) via `rt8_drums_set_global`, mixer volume
  applies. DX-1 clean-audio lessons: cubic interpolation,
  anti-image lowpass, DC removal, no output crush, headroom +
  gentle limiter, attack/end micro-fades, monophonic retrigger,
  closed hat chokes open, tails retire to exact silence. The
  click keeps its synth slot, summed after the drum limiter and
  clamped to the same 0.94 ceiling. Simple step entry (setup
  toggle): stopped + REC ready, each note lands on the quantize
  grid and the cursor advances; K4 moves the cursor.
- **User drum kit (0.7.0).** John's own WAVs, converted on the
  loader page (trim/DC/normalize/mono/windowed-sinc resample to
  10/16/22/33 kHz, 8-bit crush; nothing uploaded, no samples
  bundled). Blob `RT8K` v1: magic, u8 version=1, u8 count=16,
  u16 reserved=0, 16 entries {u32 offset, u32 length, u32 rate}
  LE, int8 data from byte 200 (0 = silence), trailing CRC32-
  IEEE. Empty drum = all zero = built-in fallback; empty kit =
  204 bytes = all built-in (loading it clears). Cap 45,024
  bytes total (~2.8 s at 16 kHz - the flash room, see below);
  per-drum 4..44,820 samples, rate 4000..48000. The kit is a
  `plat_file_t` A/B pair in XDATA1: A=0xE5000, B=0xF0000,
  n=0xB000 each (room 45,024 after the 32-byte head), clear of
  songs/settings/calibration/update staging, so sending a kit
  touches nothing else. Received whole into a 45,024-byte pool
  staging buffer, validated (engine validator + begin CRC +
  the update-loader rule: no "AT" at bytes 0xF06..0xF07 of any
  4 KiB sector once the file head is in front - blob offset
  3814, then every 4096; the loader page pre-checks and says
  so plainly, firmware refuses with an `app_say`), then
  begin/write/commit; a bad or cut-off send changes nothing.
  At boot the engine borrows the flash pointer (no RAM copy);
  invalid/none = built-in. Companion file 8 `drumkit.rt8k`
  (kind SAMPLE, READ|WRITE|DELETE; delete = clear to built-in;
  read returns the current blob or the empty 204-byte kit).
  Setup's last row, DRUM KIT, reads BUILT-IN or YOURS n OF 16
  (appended last so no existing row moved); PRESET auditions
  the kick. Processor answer for John: samples are lighter
  than the synth - storage is the limit.
- **Persistence.** 8 song slots, each a `plat_file_t` A/B pair
  (16 KiB per copy, ~2,000 notes) in the main data area
  0x97000..0xD7000, clear of panel calibration (0xDC000), update
  staging (0xE0000) and settings (0xFC000), and out of the XDATA
  windows the update loader scans. `rt8_serialize` CRC inside the
  file head's CRC; a torn write falls back to the older copy.
  Autosave on stop (never during playback - flash erases silence
  audio for ~17 ms); SAVE button saves now when stopped.
  **Warning:** this is the same flash MIRAGE-1 keeps its user bank
  in; saving RT8 songs can erase a MIRAGE-1 bank and vice versa.
- **Companion/loader.** `companion = true`; the 8 slots are files
  `slot1.rt8`..`slot8.rt8`, plus `drumkit.rt8k` (file 8, above).
  The platform speaks the wire protocol (pack7 included);
  `tools/rt8-loader.html` is a plain-words WebMIDI page to
  save/send songs and import drum samples, with an LSB-first
  pack7 and the kit format pinned by golden bytes
  (`tools/test_loader.mjs`). Reading the current slot exports
  the live pattern; writing validates the whole file before
  committing, so a bad send changes nothing. Busy (refused)
  while playing.
- **USB host (0.4.0).** `usb_host = true` + `APP_USB_HOST_NAME`;
  setup row USB HOST (after CLOCK) calls `plat_usb_host`. The
  port then hosts the other FM-1 (or any USB-MIDI gear): hosted
  input arrives as PORT_USB, so recording and EXT clock work
  unchanged, and `TO_USB` output (notes) goes to the device.
  Clock/transport cannot use `plat_midi_rt` in host mode - the
  platform drops it (`usb_midi_rt_kick`: `uh.on` -> discard) -
  so `send_rt()` routes clock/start/stop through the normal
  `plat_midi_send` queue when host mode is on (2 kHz host poll;
  slight jitter vs the RT path, unmeasured on hardware).
  Connect sends CC123 on all channels; `plat_usb_lost` clears
  owed note-offs and stops an EXT transport rather than hang.
  The setting persists (settings byte was `rsv` in 0.1.0-0.3.0)
  and is re-applied after boot (boot is always a device).
  While hosting there is no computer: no loader/companion.
  The FM-1 port supplies no VBUS (felucca-bsp docs/USB_HOST.md):
  a plain USB-C data cable may work between two battery units,
  otherwise a powered OTG adapter/hub is needed for power only.
  TRS is MIDI IN only (`include/plat.h`: "the TRS jack, which
  has no out"; `device/midi_uart.c` is RX-only) - no TRS sync
  out of an FM-1, switchable or otherwise.
- **Bluetooth MIDI (0.4.0).** `ble = true`, `ble_stack = "own"`
  (fm1-base's stack; the JieLi SDK is not in this build
  environment), `ble_pairing = true`, `ble_central = true`,
  OBJ_BLE at 0xDE000. Setup rows BLUETOOTH (radio on/off,
  persisted, `APP_BLE_AT_BOOT` reads the saved byte so the
  radio only starts if John left it on; advertises as
  "FM-1 XXXX" - the platform name, not configurable) and
  BLE OTHER (scan, connect strongest or the remembered name,
  auto-reconnect with backoff, passkey shown). Notes go to
  TO_USB|TO_BLE, clock/transport to TO_BLE via the queue;
  incoming BLE (peripheral or central link) records and
  EXT-clocks like USB. Settings record grew (ble fields);
  load is size-tolerant so 0.1.0-0.3.0 settings survive.
  BLE clock jitter: connection-interval bursts (~7.5-30 ms),
  documented for John; USB host is the tighter sync.

## Controls

Buttons:

| Button | Job |
| --- | --- |
| GLO / HOME | The JCB picture (home), any time |
| SEQ | Tracks page; press again in time = tap tempo |
| EDIT | Track editor (again = mixer, again = setup, again = tracks) |
| PLAY | Play / stop (INT). In EXT, transport follows your gear |
| REC | Tap: record ready / punch in / out. Hold ~1 s: delete selected track |
| SAVE | Save song to its slot (or "will save when you stop") |
| FX | Quantize selected track now |
| ARP | Undo (again = redo) |
| ENV | Arm selected track (editor: grab/drop note) |
| LFO | Mute selected track (editor: delete note) |
| SEL | Solo selected track (editor: add/take out note) |
| OCT- / OCT+ | Panel keyboard octave |

Knobs in the editor: SELECT = time cursor, PRESET = fix note
under cursor / pick pitch or drum row, ALGO = track, K1 =
velocity, K2 = note length, K3 = grid,
K4 = next/prev note. Knobs on the tracks page: SELECT = track 1-8, ALGO = tempo,
PRESET = selected track's MIDI channel, K1 = click volume,
K2 = quantize grid, K3 = quantize strength, K4 = bars
(or step cursor in step entry). On the setup page SELECT picks
the row and PRESET changes it (K1 = fine); ALGO/K2/K3/K4 keep
their tracks-page jobs. Setup rows: song slot, bars, time, tempo,
clock INT/EXT, USB host, Bluetooth, BLE other, count-in, click,
click volume, record mode, quantize grid/strength, quantize on
record, MIDI thru, drums, drum tune, drum decay, step entry,
edit follow, track
channel, track bars, track volume, clear pedal/bend, clear
track, new song (turn PRESET right for the clear/new rows),
drum kit (BUILT-IN / YOURS n OF 16; PRESET hears the kick).

## Sizes (0.7.1 device build)

Image 321,512 B of a 581,564 B app slot (0.7.0 was 319,832 B;
the built-in sample kit is most of the growth);
RAM .data+.bss 43,240 B of 98,304; pool 318,140 B of 344,064
(canvas 69 KB, pattern + undo + scratch + serialize buffer
~49 KB each, recorder state 6 KB, kit receive staging
45,024 B); RAM code 3,752 B of 32,768.
`.fwsc` package 616,895 B, identity FM-1_3200.
Simulator render load ~0.0-0.1% of real time with the kit
playing (host CPU; 0.6.0 synth measured ~0.3-0.4%); a dense
all-16-drums host render benchmark is ~1.1% of real time.
Hardware-unverified: built and simulator-tested only.

Licenses: app MIT, fm1-base/felucca-bsp MPL-2.0. Intro artwork
by the author. Built-in drum sounds are original procedural
synthesis rendered to samples; user kits are John's own files.
