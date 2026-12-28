#!/usr/bin/env python3
"""Generate the RT8 built-in drum kit: core/drum_samples.h.

Original procedural synthesis, rendered OFFLINE to int8 PCM. The
spirit is the dry, punchy 8-bit sampled machines of the mid-80s
(Roland TR-505 named by John as the reference feel): short, dry,
no reverb, a little grit. No samples from any commercial drum
machine are used or imitated sample-for-sample; every waveform
below is synthesized from oscillators and seeded noise by this
script, so the kit is reproducible byte-for-byte.

Rates are per-voice (16-22.05 kHz): low drums do not need the
bandwidth, hats/cymbals do. Durations are dry-machine short; the
engine's decay knob can only gate them shorter (or, past centre,
let more of the baked tail through), so tails are baked a touch
longer than the nominal hit.

Usage: python3 tools/make_drum_samples.py   (writes the header,
prints per-voice bytes/seconds and the kit total)

MIT licensed.
"""
import math
import random
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "core" / "drum_samples.h"
SR = 44100  # synthesis rate; each voice is resampled to its own rate


# ---------------------------------------------------------------- DSP
class Noise:
    def __init__(self, seed):
        self.rng = random.Random(seed)

    def next(self):
        return self.rng.uniform(-1.0, 1.0)


def hp(x, sr, fc):
    """One-pole highpass, in place-ish (returns new list)."""
    a = 1.0 / (1.0 + 2.0 * math.pi * fc / sr)
    y, px, py = [], 0.0, 0.0
    for v in x:
        py = a * (py + v - px)
        px = v
        y.append(py)
    return y


def lp(x, sr, fc):
    a = (2.0 * math.pi * fc / sr) / (1.0 + 2.0 * math.pi * fc / sr)
    y, py = [], 0.0
    for v in x:
        py += a * (v - py)
        y.append(py)
    return y


def bp(x, sr, lo, hi):
    return lp(hp(x, sr, lo), sr, hi)


def env_exp(n, sr, tau, attack_s=0.0002):
    out = []
    att = max(1, int(attack_s * sr))
    for i in range(n):
        e = math.exp(-i / (sr * tau))
        if i < att:
            e *= i / att
        out.append(e)
    return out


def pitch_sine(n, sr, f0, f1, tau_f):
    out, phase = [], 0.0
    for i in range(n):
        f = f1 + (f0 - f1) * math.exp(-i / (sr * tau_f))
        phase += f / sr
        out.append(math.sin(2.0 * math.pi * phase))
    return out


def tri(phase):
    p = phase - math.floor(phase)
    return 2.0 * abs(2.0 * p - 1.0) - 1.0


def metal(n, sr, base, ratios, seed_phase=0.0):
    """Inharmonic triangle cluster: the classic cheap cymbal."""
    phases = [seed_phase * (i + 1) * 0.37 for i in range(len(ratios))]
    out = []
    for _ in range(n):
        s = 0.0
        for i, r in enumerate(ratios):
            phases[i] += base * r / sr
            s += tri(phases[i])
        out.append(s / len(ratios))
    return out


def square_mix(n, sr, freqs):
    phases = [0.0] * len(freqs)
    out = []
    for _ in range(n):
        s = 0.0
        for i, f in enumerate(freqs):
            phases[i] += f / sr
            s += 1.0 if (phases[i] % 1.0) < 0.5 else -1.0
        out.append(s / len(freqs))
    return out


def mix(*layers):
    """layers: (samples, gain) pairs, all same length."""
    n = len(layers[0][0])
    return [sum(g * s[i] for s, g in layers) for i in range(n)]


def apply_env(x, e):
    return [a * b for a, b in zip(x, e)]


def drive(x, amount):
    """Mild tanh saturation for punch/grit, level-compensated."""
    return [math.tanh(amount * v) / math.tanh(amount) for v in x]


def noise_burst(n, seed):
    nz = Noise(seed)
    return [nz.next() for _ in range(n)]


# ---------------------------------------------------------------- voices
# (name, rate, seconds, synth fn) in engine voice order (app.c DV_*).
def v_kick(n, sr):
    body = apply_env(pitch_sine(n, sr, 152, 47, 0.030),
                     env_exp(n, sr, 0.088))
    click = apply_env(hp(noise_burst(n, 11), sr, 2500),
                      env_exp(n, sr, 0.0022))
    return drive(mix((body, 1.0), (click, 0.35)), 1.35)


def v_snare(n, sr):
    snap = apply_env(bp(noise_burst(n, 22), sr, 1300, 8200),
                     env_exp(n, sr, 0.046))
    body = apply_env(pitch_sine(n, sr, 198, 152, 0.020),
                     env_exp(n, sr, 0.030))
    return drive(mix((snap, 1.15), (body, 0.55)), 1.25)


def _hat(n, sr, tau, seed):
    m = hp(metal(n, sr, 6250, [1.0, 1.342, 1.671, 2.137, 2.714],
                 seed_phase=seed), sr, 6800)
    nz = hp(noise_burst(n, seed), sr, 7500)
    return apply_env(mix((m, 0.9), (nz, 0.35)), env_exp(n, sr, tau))


def v_chat(n, sr):
    return _hat(n, sr, 0.0115, 33)


def v_ohat(n, sr):
    return _hat(n, sr, 0.085, 44)


def v_clap(n, sr):
    nz = bp(noise_burst(n, 55), sr, 950, 3600)
    out = [0.0] * n
    # Three fast bursts then a ringing tail, the hand-clap shape.
    for b, t0 in enumerate((0.0, 0.011, 0.022)):
        start = int(t0 * sr)
        tau = 0.0075 if b < 2 else 0.068
        for i in range(start, n):
            out[i] += nz[i] * math.exp(-(i - start) / (sr * tau))
    # soften the very front of each burst a hair (no digital tick)
    return drive(out, 1.2)


def v_rim(n, sr):
    body = apply_env(pitch_sine(n, sr, 1740, 1490, 0.010),
                     env_exp(n, sr, 0.0105))
    click = apply_env(hp(noise_burst(n, 66), sr, 3000),
                      env_exp(n, sr, 0.0016))
    return mix((body, 0.85), (click, 0.6))


def v_crash(n, sr):
    m = hp(metal(n, sr, 4350, [1.0, 1.342, 1.671, 2.137, 2.714, 3.361],
                 seed_phase=7), sr, 4600)
    nz = hp(noise_burst(n, 77), sr, 5200)
    x = mix((m, 0.85), (nz, 0.55))
    return apply_env(x, env_exp(n, sr, 0.185, attack_s=0.0006))


def v_ride(n, sr):
    m = hp(metal(n, sr, 845, [1.0, 1.483, 2.094, 2.941, 4.120],
                 seed_phase=3), sr, 2600)
    ping = apply_env(pitch_sine(n, sr, 6280, 6180, 0.05),
                     env_exp(n, sr, 0.045))
    nz = apply_env(hp(noise_burst(n, 88), sr, 6500),
                   env_exp(n, sr, 0.030))
    x = apply_env(m, env_exp(n, sr, 0.150))
    return mix((x, 0.95), (ping, 0.30), (nz, 0.30))


def _tom(f0, f1, seed):
    def fn(n, sr):
        body = apply_env(pitch_sine(n, sr, f0, f1, 0.050),
                         env_exp(n, sr, 0.100))
        harm = apply_env(pitch_sine(n, sr, f0 * 1.98, f1 * 1.98, 0.03),
                         env_exp(n, sr, 0.035))
        click = apply_env(hp(noise_burst(n, seed), sr, 2200),
                          env_exp(n, sr, 0.0035))
        return drive(mix((body, 1.0), (harm, 0.22), (click, 0.22)), 1.2)
    return fn


def v_conga(n, sr):
    body = apply_env(pitch_sine(n, sr, 252, 196, 0.035),
                     env_exp(n, sr, 0.072))
    slap = apply_env(bp(noise_burst(n, 99), sr, 1400, 5200),
                     env_exp(n, sr, 0.006))
    return drive(mix((body, 1.0), (slap, 0.4)), 1.2)


def v_cowb(n, sr):
    x = square_mix(n, sr, [587.0, 587.0 * 1.483])
    x = bp(x, sr, 420, 5200)
    # two-stage decay: bright strike, hollow ring
    e = [0.75 * math.exp(-i / (sr * 0.042))
         + 0.55 * math.exp(-i / (sr * 0.105)) for i in range(n)]
    att = max(1, int(0.0003 * sr))
    for i in range(att):
        e[i] *= i / att
    return apply_env(x, e)


def v_tamb(n, sr):
    m = hp(metal(n, sr, 6850, [1.0, 1.342, 1.671, 2.137],
                 seed_phase=5), sr, 7200)
    nz = hp(noise_burst(n, 111), sr, 7800)
    x = mix((m, 0.8), (nz, 0.4))
    return apply_env(x, env_exp(n, sr, 0.044, attack_s=0.003))


def v_shaker(n, sr):
    nz = bp(noise_burst(n, 122), sr, 4600, 9800)
    out = []
    peak = int(0.016 * sr)  # beads arrive: swell, then fall
    for i in range(n):
        if i < peak:
            e = (i / peak) ** 1.6
        else:
            e = math.exp(-(i - peak) / (sr * 0.034))
        out.append(nz[i] * e)
    return out


def v_clave(n, sr):
    body = apply_env(pitch_sine(n, sr, 2190, 1965, 0.020),
                     env_exp(n, sr, 0.026))
    click = apply_env(hp(noise_burst(n, 133), sr, 3200),
                      env_exp(n, sr, 0.0014))
    return mix((body, 0.95), (click, 0.30))


VOICES = [
    # name     rate   secs  synth            peak
    ("KICK",   16000, 0.20, v_kick,          0.98),
    ("SNARE",  22050, 0.16, v_snare,         0.96),
    ("HAT",    22050, 0.045, v_chat,         0.92),
    ("OPEN",   22050, 0.23, v_ohat,          0.92),
    ("CLAP",   22050, 0.18, v_clap,          0.96),
    ("RIM",    22050, 0.05, v_rim,           0.94),
    ("CRASH",  22050, 0.58, v_crash,         0.94),
    ("RIDE",   22050, 0.40, v_ride,          0.92),
    ("TOM_L",  16000, 0.23, _tom(118, 72, 201), 0.96),
    ("TOM_M",  16000, 0.21, _tom(148, 92, 202), 0.96),
    ("TOM_H",  16000, 0.19, _tom(186, 116, 203), 0.96),
    ("CONGA",  18000, 0.16, v_conga,         0.94),
    ("COWB",   18000, 0.18, v_cowb,          0.92),
    ("TAMB",   22050, 0.14, v_tamb,          0.90),
    ("SHAKER", 22050, 0.13, v_shaker,        0.90),
    ("CLAVE",  22050, 0.07, v_clave,         0.94),
]


def finish(x, sr, rate, peak):
    """Anti-alias + resample to the voice rate, DC-remove, end-fade,
    peak-normalize, quantize to int8."""
    # Gentle lowpass below the target Nyquist before decimation.
    x = lp(x, sr, rate * 0.44)
    x = lp(x, sr, rate * 0.44)
    n_out = int(round(len(x) * rate / sr))
    out = []
    for i in range(n_out):
        pos = i * sr / rate
        j = int(pos)
        frac = pos - j
        a = x[j]
        b = x[j + 1] if j + 1 < len(x) else a
        out.append(a + (b - a) * frac)
    # DC removal: subtract the mean (the engine also does this at
    # load for user samples; built-ins arrive already centred).
    mean = sum(out) / len(out)
    out = [v - mean for v in out]
    # 3 ms raised-cosine end fade so the tail lands on exact zero.
    fade = min(len(out), int(0.003 * rate))
    for i in range(fade):
        k = len(out) - fade + i
        out[k] *= 0.5 * (1.0 + math.cos(math.pi * (i + 1) / fade))
    # First sample exactly zero: the engine's attack micro-fade
    # then shapes the transient instead of stepping to it.
    out[0] = 0.0
    pk = max(abs(v) for v in out) or 1.0
    scale = peak * 127.0 / pk
    return [max(-128, min(127, int(round(v * scale)))) for v in out]


def main():
    rendered = []
    total_bytes = 0
    total_secs = 0.0
    for name, rate, secs, fn, peak in VOICES:
        n = int(secs * SR)
        data = finish(fn(n, SR), SR, rate, peak)
        rendered.append((name, rate, data))
        total_bytes += len(data)
        total_secs += len(data) / rate
        rms = math.sqrt(sum(v * v for v in data) / len(data)) / 127.0
        print(f"{name:7s} rate={rate:5d} len={len(data):6d} "
              f"({len(data)/rate:.3f}s) peak={max(abs(v) for v in data)} "
              f"rms={rms:.3f} mean={sum(data)/len(data):+.3f}")
    print(f"TOTAL   {total_bytes} bytes, {total_secs:.3f} s of audio")

    lines = []
    lines.append("/*")
    lines.append(" * drum_samples.h - RT8 built-in drum kit, int8 PCM.")
    lines.append(" * GENERATED by tools/make_drum_samples.py - do not edit;")
    lines.append(" * edit the recipes there and re-run it.")
    lines.append(" *")
    lines.append(" * Original procedural synthesis rendered offline, in")
    lines.append(" * the dry punchy spirit of the mid-80s 8-bit sampled")
    lines.append(" * machines (TR-505 feel). No samples from any")
    lines.append(" * commercial drum machine. Per-voice rates 16-22.05")
    lines.append(f" * kHz; {total_bytes} bytes total, "
                 f"{total_secs:.2f} s of audio.")
    lines.append(" * Voice order matches drums.h RT8_DV_* / app.c DV_*.")
    lines.append(" */")
    lines.append("#ifndef RT8_DRUM_SAMPLES_H")
    lines.append("#define RT8_DRUM_SAMPLES_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append(f"#define RT8_DRUM_BUILTIN_BYTES {total_bytes}u")
    lines.append("")
    for name, rate, data in rendered:
        lines.append(f"/* {name}: {len(data)} samples @ {rate} Hz "
                     f"({len(data)/rate:.3f} s) */")
        lines.append(f"static const int8_t rt8_drum_smp_{name.lower()}"
                     f"[{len(data)}] = {{")
        for i in range(0, len(data), 16):
            chunk = ",".join(str(v) for v in data[i:i + 16])
            lines.append(f"    {chunk},")
        lines.append("};")
        lines.append("")
    lines.append("typedef struct {")
    lines.append("    const int8_t *data;")
    lines.append("    uint32_t len;")
    lines.append("    uint16_t rate;")
    lines.append("} rt8_drum_builtin_t;")
    lines.append("")
    lines.append("static const rt8_drum_builtin_t "
                 "rt8_drum_builtin[16] = {")
    for name, rate, data in rendered:
        lines.append(f"    {{ rt8_drum_smp_{name.lower()}, "
                     f"{len(data)}u, {rate}u }}, /* {name} */")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* RT8_DRUM_SAMPLES_H */")
    OUT.write_text("\n".join(lines) + "\n")
    print(f"wrote {OUT} ({OUT.stat().st_size} bytes of C)")


if __name__ == "__main__":
    main()
