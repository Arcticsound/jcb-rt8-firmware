# JCB RT8

![JCB RT8 intro picture](docs/card.png)

**JCB RT8 MIDI Recorder** by **John** — an 8-track MIDI loop
recorder for the M-VAVE FM-1, in the spirit of the Alesis MMT-8.
Version **0.7.1**. Package identity `FM-1_3200`.

You play notes in, it loops them back out to your computer or
synths, track by track. It has a metronome click and a built-in
sample drum kit. Everything else — piano, strings, bass — comes
from your computer or your other gear, played by the RT8 over
USB MIDI.

![Tracks page with LOUDNESS readout](docs/tracks-loudness.png)
![Track editor: fix a bad note with PRESET](docs/editor-pitch-fix.png)
![Setup: drum kit](docs/setup-drumkit.png)
![Mixer page](docs/demo-mixer.png)

## What it does

- 8 tracks, real-time loop recording (overdub or replace),
  count-in, punch in/out, quantize with strength, one-button
  undo/redo (ARP).
- Touch sensitivity is recorded and kept on playback: soft
  stays soft, hard stays hard. The tracks page shows LOUDNESS;
  in the editor, K1 is LOUDNESS.
- 1 to 128 bars, 4/4, 3/4 or 6/8; each track can loop at its
  own length (a 2-bar drum loop under 16-bar chords).
- Sustain pedal, pitch bend, mod wheel and other controllers
  record and play back with the notes.
- Track editor: see and fix every note. Land on a bad note and
  turn PRESET to change it — C4 becomes C#4, one semitone per
  click, and you hear each step.
- Mixer page: a volume fader per track, saved with the song.
  Volume 100 means "exactly as recorded".
- Built-in sample drum kit on track 8 (channel 10): kick,
  snare, clap, rim, hats, crash, ride, toms, conga, cowbell,
  tambourine, shaker and clave — original sampled sounds in
  the dry, punchy spirit of the mid-80s 8-bit drum machines.
  Replace any drum with your own WAV file from the loader page.
  Kit tune and decay in setup.
- MIDI clock in and out over USB; USB host mode syncs a second
  FM-1 (or other USB-MIDI gear) with one cable, no computer;
  Bluetooth MIDI sync too.
- 8 song slots in the unit, plus a loader page
  (`tools/rt8-loader.html`) to save songs and drum kits to your
  computer and send them back.
- An intro picture page that stays on at power-on; GLO brings
  it back any time without stopping the song.

## Install (buttons only)

> **Back up first.** Installing JCB RT8 replaces whatever
> firmware is on your FM-1 — it can only hold one at a time.
> Your way back is a full backup (the `.bin` and its matching
> `.json`) made with M-Flasher before you install. Keep it
> safe, and keep a second copy.

1. Charge the FM-1. Use a USB-C **data** cable straight into
   the computer, no hub. Close any DAW that might grab the
   FM-1's MIDI ports.
2. Make the full backup in M-Flasher (free, Windows/macOS/
   Linux) and keep the `.bin` + `.json` together.
3. Download `jcb-rt8.fwsc` from the latest release (the
   Windows kit zip there also holds the loader page and a
   plain-words manual, `README-WINDOWS.txt`).
4. In M-Flasher: **DOWNLOAD MODE → FLASH FIRMWARE → CHOOSE
   FILE → `jcb-rt8.fwsc` → REVIEW & FLASH → WRITE.**
5. Never unplug while it writes. If Windows shows a disk like
   "WL82 UBOOT", never format it — that is download mode.
6. The FM-1 restarts into the intro picture with **V0.7.1** at
   the bottom. Press **SEQ** for the recorder, **GLO** for the
   picture any time.

Works on both FM-1 flash chips (Puya P25Q80 and the newer
UC25HQ80). The package carries its own update loader, so you
can always leave again the same way.

## Controls in plain words

- **GLO** picture/home · **SEQ** tracks page (tap = tap tempo)
  · **EDIT** editor / mixer / setup · **PLAY** play/stop ·
  **REC** record (hold = delete whole track, ARP brings it
  back) · **ARP** undo/redo · **ENV** arm · **LFO** mute ·
  **SEL** solo / place note · **FX** quantize now ·
  **OCT−/OCT+** octave / bar jump.
- Knobs: **SELECT** track or time, **PRESET** channel or note
  pitch, **ALGO** tempo, **K1** click volume / LOUDNESS,
  **K2** quantize grid, **K3** quantize strength, **K4** bars /
  next note. The screen labels what each knob does on the
  page you are on.

## Known limits

- About 2,000 notes/events per saved song slot — bars are
  room, notes are the limit.
- Your own drum kit holds about 2.8 seconds of samples total
  across the 16 drums (short one-shots fit easily).
- The round MIDI jack is input only (the FM-1 has no MIDI
  out jack); notes and clock go out over USB and Bluetooth.
- While USB HOST is on, the computer cannot see the RT8;
  turn it off for the loader page. Bluetooth clock is less
  tight than cable.
- One undo level.

## Source layout

```
core/            portable sequencer + drum engines (C11)
firmware/app/    FM-1 app on fm1-base (app.c, fm1.toml, tests)
tools/           loader page, logo/sample generators, tests
tests/           host tests for the core
docs/            design notes, firmware notes, screenshots
demo/            demo pattern (MIDI)
```

Build notes are in `docs/FIRMWARE.md`. The app builds with
[fm1-base](https://github.com/) (MPL-2.0) on felucca-bsp
(MPL-2.0); `make test` runs the portable core tests.

## Licenses and sounds

JCB RT8 app code is MIT (see `LICENSE`). The fm1-base platform
and felucca-bsp it is built on are MPL-2.0 (see
`LICENSE-MPL-2.0.txt`). The built-in drum sounds are original
to this firmware — no samples from any commercial drum machine
are included. Your own imported samples stay yours. The intro
artwork is the author's.

JCB RT8 is independent custom firmware. It is not made,
endorsed, or supported by M-VAVE, Alesis, or Roland; those
names are mentioned descriptively only. Installing custom
firmware is at your own risk.
