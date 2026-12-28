/*
 * test_drums.c - host tests for core/drums.c (RT8 0.7.0 Part A).
 * Plain C11, no framework: CHECK() counts failures, main returns
 * nonzero if any. Build via `make test-drums` / `test-drums-asan`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "drums.h"

static int failures, checks;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

#define SR 44100
#define MAXF (SR * 2)
static int32_t buf[MAXF * 2];
static rt8_drums_t drums;      /* static: ~2 KB, keep off stack */
static rt8_drums_t drums2;

static double peak_of(const int32_t *b, int frames)
{
    double p = 0;
    int i;
    for (i = 0; i < frames * 2; i++) {
        double a = fabs((double)b[i]) / RT8_DRUM_FULL_SCALE;
        if (a > p) p = a;
    }
    return p;
}

static double peak_ch(const int32_t *b, int frames, int ch)
{
    double p = 0;
    int i;
    for (i = 0; i < frames; i++) {
        double a = fabs((double)b[2 * i + ch])
                 / RT8_DRUM_FULL_SCALE;
        if (a > p) p = a;
    }
    return p;
}

static double rms_win(const int32_t *b, int from, int to)
{
    double s = 0;
    int i, n = 0;
    for (i = from; i < to; i++) {
        double l = (double)b[2 * i] / RT8_DRUM_FULL_SCALE;
        double r = (double)b[2 * i + 1] / RT8_DRUM_FULL_SCALE;
        s += l * l + r * r;
        n += 2;
    }
    return n ? sqrt(s / n) : 0;
}

static int all_zero(const int32_t *b, int frames)
{
    int i;
    for (i = 0; i < frames * 2; i++)
        if (b[i] != 0) return 0;
    return 1;
}

/* Last frame index whose |sample| exceeds thresh (either ch). */
static int last_above(const int32_t *b, int frames, double thresh)
{
    int i, last = -1;
    int32_t t = (int32_t)(thresh * RT8_DRUM_FULL_SCALE);
    for (i = 0; i < frames; i++)
        if (abs(b[2 * i]) > t || abs(b[2 * i + 1]) > t) last = i;
    return last;
}

static void fresh(void)
{
    rt8_drums_init(&drums, SR);
    memset(buf, 0x55, sizeof(buf));
}

/* Render one voice alone for `frames`, return peak. */
static double render_voice(int voice, uint8_t vel, int frames)
{
    fresh();
    CHECK(rt8_drums_trigger(&drums, voice, vel) == 0,
          "trigger voice %d", voice);
    rt8_drums_render_i32(&drums, buf, (uint32_t)frames, 4096);
    return peak_of(buf, frames);
}

/* ---- kit blob builder (mirrors the documented format) ---- */
static uint8_t kit_blob[RT8_DRUM_KIT_MAX_BYTES];
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void kit_fix_crc(uint8_t *b, uint32_t len)
{
    wr32(b + len - 4, rt8_drums_crc32(b, len - 4));
}
/* Build a kit with a square-wave sample on each voice in mask.
 * Returns blob length. Square freq differs per voice. */
static uint32_t build_kit(uint8_t *b, uint32_t mask, int amp)
{
    uint32_t off = RT8_DRUM_KIT_HEADER;
    int v, i;
    memset(b, 0, RT8_DRUM_KIT_HEADER);
    memcpy(b, "RT8K", 4);
    b[4] = 1; b[5] = 16;   /* bytes 6-7 reserved, 0 */
    for (v = 0; v < 16; v++) {
        uint8_t *e = b + 8 + 12 * v;
        if (!(mask & (1u << v))) continue;
        wr32(e, off);
        wr32(e + 4, 2205);
        wr32(e + 8, 22050);
        for (i = 0; i < 2205; i++) {
            int period = 50 - v;   /* ~441..630 Hz square */
            b[off + (uint32_t)i] = (uint8_t)(int8_t)
                (((i / (period / 2)) % 2) ? amp : -amp);
        }
        off += 2205;
    }
    kit_fix_crc(b, off + 4);
    return off + 4;
}

int main(void)
{
    int v;
    double p;

    /* CRC known vector + built-in size sanity. */
    CHECK(rt8_drums_crc32((const uint8_t *)"123456789", 9)
          == 0xCBF43926u, "crc32 vector");
    CHECK(rt8_drums_crc32(NULL, 0) == 0, "crc32 empty");
    printf("built-in kit: %u bytes\n", rt8_drums_builtin_bytes());
    /* The built-in kit lives in firmware flash, so it may be
     * bigger than a user kit's 45,024-byte flash room. */
    CHECK(rt8_drums_builtin_bytes() > 40000
          && rt8_drums_builtin_bytes() < 70000,
          "builtin bytes in range");
    CHECK(RT8_DRUM_KIT_MAX_BYTES == 45024
          && RT8_DRUM_KIT_HEADER == 200
          && RT8_DRUM_SAMPLE_MIN == 4,
          "kit cap/header/min are the loader spec");

    /* Names/notes/mapping mirror app.c. */
    CHECK(strcmp(rt8_drums_voice_name(RT8_DV_KICK), "KICK") == 0,
          "name kick");
    CHECK(strcmp(rt8_drums_voice_name(RT8_DV_TOMM), "TOM M") == 0,
          "name tom m");
    CHECK(rt8_drums_voice_name(16) == NULL, "name bad voice");
    CHECK(rt8_drums_voice_note(RT8_DV_KICK) == 36, "note kick");
    CHECK(rt8_drums_voice_note(RT8_DV_TOMM) == 47, "note tom m");
    CHECK(rt8_drums_voice_note(RT8_DV_CLAVE) == 75, "note clave");
    CHECK(rt8_drums_voice_for_note(35) == RT8_DV_KICK, "alias 35");
    CHECK(rt8_drums_voice_for_note(40) == RT8_DV_SNARE, "alias 40");
    CHECK(rt8_drums_voice_for_note(44) == RT8_DV_CHAT, "alias 44");
    CHECK(rt8_drums_voice_for_note(57) == RT8_DV_CRASH, "alias 57");
    CHECK(rt8_drums_voice_for_note(80) == RT8_DV_RIDE, "alias 80");
    CHECK(rt8_drums_voice_for_note(60) == RT8_DV_CONGA, "alias 60");
    CHECK(rt8_drums_voice_for_note(69) == RT8_DV_SHAKER, "alias 69");
    CHECK(rt8_drums_voice_for_note(76) == RT8_DV_CLAVE, "alias 76");
    CHECK(rt8_drums_voice_for_note(60 - 60) == -1, "note 0 none");
    CHECK(rt8_drums_voice_for_note(72) == -1, "note 72 none");
    for (v = 0; v < RT8_DRUM_VOICES; v++)
        CHECK(rt8_drums_voice_for_note(
                  (uint8_t)rt8_drums_voice_note(v)) == v,
              "primary note round-trips voice %d", v);

    /* Idle silence is exact zero, and stays zero. */
    fresh();
    rt8_drums_render_i32(&drums, buf, SR, 4096);
    CHECK(all_zero(buf, SR), "idle exact silence");
    CHECK(!rt8_drums_active(&drums), "idle not active");
    rt8_drums_render_i32(NULL, buf, 128, 4096);
    CHECK(all_zero(buf, 128), "NULL engine renders silence");
    rt8_drums_init(NULL, SR);           /* must not crash */
    CHECK(rt8_drums_trigger(NULL, 0, 100) == -1, "trigger NULL");
    CHECK(rt8_drums_trigger(&drums, 16, 100) == -1, "trigger bad");
    CHECK(rt8_drums_trigger(&drums, 0, 0) == -1, "trigger vel 0");
    CHECK(rt8_drums_trigger_note(&drums, 36, 0) == -1, "note vel0");
    CHECK(rt8_drums_trigger_note(&drums, 72, 100) == -1, "note none");
    fresh();
    CHECK(rt8_drums_trigger_note(&drums, 38, 100) == RT8_DV_SNARE,
          "trigger_note snare");
    rt8_drums_all_off(&drums);
    rt8_drums_render_i32(&drums, buf, 4096, 4096);
    CHECK(all_zero(buf, 4096), "all_off exact silence");

    /* Every voice: non-silent, bounded, decays to exact silence. */
    for (v = 0; v < RT8_DRUM_VOICES; v++) {
        int frames = SR * 3 / 2;
        p = render_voice(v, 127, frames);
        printf("voice %-7s peak %.3f last>0.002 at %.3fs\n",
               rt8_drums_voice_name(v), p,
               (double)last_above(buf, frames, 0.002) / SR);
        CHECK(p > 0.05 && p < 0.95, "voice %d peak %.3f", v, p);
        CHECK(rms_win(buf, 0, SR / 20) > 0.01,
              "voice %d speaks early", v);
        CHECK(rms_win(buf, frames - SR / 4, frames) == 0.0,
              "voice %d tail exact zero", v);
        CHECK(!rt8_drums_active(&drums), "voice %d retired", v);
        /* decay: late energy well below early energy */
        CHECK(rms_win(buf, SR / 2, SR / 2 + SR / 10)
              < rms_win(buf, 0, SR / 10),
              "voice %d decays", v);
    }

    /* Determinism: same hits, same samples. */
    {
        static int32_t buf2[SR * 2];
        fresh();
        rt8_drums_trigger(&drums, RT8_DV_KICK, 120);
        rt8_drums_trigger(&drums, RT8_DV_CRASH, 90);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        rt8_drums_init(&drums2, SR);
        rt8_drums_trigger(&drums2, RT8_DV_KICK, 120);
        rt8_drums_trigger(&drums2, RT8_DV_CRASH, 90);
        rt8_drums_render_i32(&drums2, buf2, SR / 2, 4096);
        CHECK(memcmp(buf, buf2, SR / 2 * 2 * sizeof(int32_t)) == 0,
              "deterministic render");
    }

    /* Velocity and level and pan and master. */
    {
        double loud = render_voice(RT8_DV_SNARE, 127, SR / 2);
        double soft = render_voice(RT8_DV_SNARE, 32, SR / 2);
        CHECK(soft > 0.005 && soft < loud * 0.55,
              "velocity curve soft %.3f loud %.3f", soft, loud);
    }
    {
        rt8_drum_param_t prm;
        fresh();
        CHECK(rt8_drums_get_param(&drums, RT8_DV_KICK, &prm) == 0
              && prm.level == 100 && prm.decay == 64
              && prm.tune == 0 && prm.pan == 0, "kick defaults");
        prm.level = 0;
        rt8_drums_set_param(&drums, RT8_DV_KICK, &prm);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 4, 4096);
        CHECK(all_zero(buf, SR / 4), "level 0 silent");
        /* clamping */
        prm.tune = 99; prm.pan = -99; prm.level = 100;
        rt8_drums_set_param(&drums, RT8_DV_KICK, &prm);
        rt8_drums_get_param(&drums, RT8_DV_KICK, &prm);
        CHECK(prm.tune == 12 && prm.pan == -64, "param clamps");
        /* pan hard left: left much louder than right */
        prm.tune = 0;
        rt8_drums_set_param(&drums, RT8_DV_KICK, &prm);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        CHECK(peak_ch(buf, SR / 2, 0) > peak_ch(buf, SR / 2, 1) * 1.8,
              "pan left L %.3f R %.3f", peak_ch(buf, SR / 2, 0),
              peak_ch(buf, SR / 2, 1));
        /* reset via NULL */
        rt8_drums_set_param(&drums, RT8_DV_KICK, NULL);
        rt8_drums_get_param(&drums, RT8_DV_KICK, &prm);
        CHECK(prm.pan == 0 && prm.level == 100, "param reset");
        CHECK(rt8_drums_set_param(&drums, 99, &prm) == -1,
              "set_param bad voice");
        /* master gain */
        fresh();
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 0);
        CHECK(all_zero(buf, SR / 2), "master 0 silent");
        double full = render_voice(RT8_DV_KICK, 127, SR / 2);
        fresh();
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 2048);
        p = peak_of(buf, SR / 2);
        CHECK(p > full * 0.45 && p < full * 0.55,
              "master half %.3f vs %.3f", p, full);
    }

    /* Tune changes pitch/duration: clave +12 ends ~2x sooner
     * than -12, and zero-crossing rate roughly doubles. */
    {
        rt8_drum_param_t prm;
        int last_hi, last_lo, zc_hi = 0, zc_lo = 0, i;
        fresh();
        rt8_drums_get_param(&drums, RT8_DV_CLAVE, &prm);
        prm.tune = 12;
        rt8_drums_set_param(&drums, RT8_DV_CLAVE, &prm);
        rt8_drums_trigger(&drums, RT8_DV_CLAVE, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        last_hi = last_above(buf, SR / 2, 0.01);
        for (i = 1; i < SR / 50; i++)
            if ((buf[2 * i] < 0) != (buf[2 * (i - 1)] < 0)) zc_hi++;
        fresh();
        rt8_drums_get_param(&drums, RT8_DV_CLAVE, &prm);
        prm.tune = -12;
        rt8_drums_set_param(&drums, RT8_DV_CLAVE, &prm);
        rt8_drums_trigger(&drums, RT8_DV_CLAVE, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        last_lo = last_above(buf, SR / 2, 0.01);
        for (i = 1; i < SR / 50; i++)
            if ((buf[2 * i] < 0) != (buf[2 * (i - 1)] < 0)) zc_lo++;
        printf("clave tune +12 last %.3fs zc %d; -12 last %.3fs zc %d\n",
               (double)last_hi / SR, zc_hi,
               (double)last_lo / SR, zc_lo);
        CHECK(last_hi > 0 && last_lo > last_hi * 2,
              "tune duration ratio");
        CHECK(zc_hi > zc_lo * 2, "tune pitch ratio");
        /* global tune adds on top */
        fresh();
        rt8_drums_set_global(&drums, 12, 64);
        rt8_drums_trigger(&drums, RT8_DV_CLAVE, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        CHECK(last_above(buf, SR / 2, 0.01) < SR / 20,
              "global tune shortens");
    }

    /* Decay knob gates the tail. */
    {
        rt8_drum_param_t prm;
        double short_rms, long_rms;
        fresh();
        rt8_drums_get_param(&drums, RT8_DV_OHAT, &prm);
        prm.decay = 0;
        rt8_drums_set_param(&drums, RT8_DV_OHAT, &prm);
        rt8_drums_trigger(&drums, RT8_DV_OHAT, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        short_rms = rms_win(buf, SR / 10, SR / 5);
        fresh();
        rt8_drums_get_param(&drums, RT8_DV_OHAT, &prm);
        prm.decay = 127;
        rt8_drums_set_param(&drums, RT8_DV_OHAT, &prm);
        rt8_drums_trigger(&drums, RT8_DV_OHAT, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        long_rms = rms_win(buf, SR / 10, SR / 5);
        CHECK(long_rms > short_rms * 3,
              "decay tail long %.4f short %.4f", long_rms, short_rms);
    }

    /* Dense: all 16 at full velocity, retriggered, peak bounded
     * by the limiter ceiling and still loud. No clicks: bounded
     * sample-to-sample steps outside trigger instants is hard to
     * pin with hats; instead check no full-scale pinning. */
    {
        int step, i, pinned = 0;
        fresh();
        p = 0;
        for (step = 0; step < 33; step++) {
            for (v = 0; v < RT8_DRUM_VOICES; v++)
                rt8_drums_trigger(&drums, v, 127);
            rt8_drums_render_i32(&drums, buf, SR / 33, 4096);
            if (peak_of(buf, SR / 33) > p) p = peak_of(buf, SR / 33);
            for (i = 0; i < SR / 33 * 2; i++)
                if (abs(buf[i]) >= RT8_DRUM_FULL_SCALE) pinned++;
        }
        printf("dense peak %.3f pinned %d\n", p, pinned);
        CHECK(p < 0.95 && p > 0.5, "dense peak %.3f", p);
        CHECK(pinned == 0, "dense never pins full scale");
    }

    /* Choke + retrigger, measured cleanly with override squares:
     * a near-silent closed hat must still choke a loud open hat;
     * a silent retrigger must fade the previous hit in ~1.5 ms. */
    {
        static int8_t square[22050], quiet[2205];
        int i;
        double before, after;
        for (i = 0; i < 22050; i++)
            square[i] = (int8_t)(((i / 25) % 2) ? 100 : -100);
        for (i = 0; i < 2205; i++)
            quiet[i] = (int8_t)(((i / 25) % 2) ? 2 : -2);

        fresh();
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_OHAT,
              square, 22050, 22050) == 0, "override ohat");
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_CHAT,
              quiet, 2205, 22050) == 0, "override chat");
        CHECK(rt8_drums_voice_source(&drums, RT8_DV_OHAT)
              == RT8_DRUM_SRC_OVERRIDE, "source override");
        rt8_drums_trigger(&drums, RT8_DV_OHAT, 127);
        rt8_drums_render_i32(&drums, buf, SR / 20, 4096);
        before = rms_win(buf, SR / 40, SR / 20);
        rt8_drums_trigger(&drums, RT8_DV_CHAT, 127);
        rt8_drums_render_i32(&drums, buf, SR / 10, 4096);
        after = rms_win(buf, SR / 100, SR / 20); /* 10..50 ms on */
        printf("choke rms before %.4f after %.4f\n", before, after);
        CHECK(before > 0.05, "ohat square sounding");
        CHECK(after < before * 0.05, "closed hat chokes open");

        /* control: without the closed hat it keeps ringing */
        fresh();
        rt8_drums_replace_drum(&drums, RT8_DV_OHAT,
                               square, 22050, 22050);
        rt8_drums_trigger(&drums, RT8_DV_OHAT, 127);
        rt8_drums_render_i32(&drums, buf, SR / 20 + SR / 10, 4096);
        CHECK(rms_win(buf, SR / 20 + SR / 100, SR / 20 + SR / 20)
              > 0.05, "ohat rings without choke");

        /* retrigger fade: loud hit, then level-0 retrigger */
        fresh();
        rt8_drums_replace_drum(&drums, RT8_DV_KICK,
                               square, 22050, 22050);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 20, 4096);
        before = rms_win(buf, SR / 40, SR / 20);
        {
            rt8_drum_param_t prm;
            rt8_drums_get_param(&drums, RT8_DV_KICK, &prm);
            prm.level = 0;
            rt8_drums_set_param(&drums, RT8_DV_KICK, &prm);
        }
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 10, 4096);
        after = rms_win(buf, SR / 200, SR / 20); /* 5..50 ms on */
        printf("retrigger rms before %.4f after %.4f\n",
               before, after);
        CHECK(after < before * 0.05,
              "retrigger fades previous hit");
        /* and a normal retrigger does not stack to double */
        fresh();
        rt8_drums_replace_drum(&drums, RT8_DV_KICK,
                               square, 22050, 22050);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        double single = peak_of(buf, SR / 2);
        fresh();
        rt8_drums_replace_drum(&drums, RT8_DV_KICK,
                               square, 22050, 22050);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 100, 4096);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        CHECK(peak_of(buf, SR / 2) < single * 1.25,
              "retrigger peak %.3f single %.3f",
              peak_of(buf, SR / 2), single);

        /* invalid replaces keep the previous override */
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_KICK,
              square, 3, 22050) == -1, "replace too short");
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_KICK,
              square, 22050, 1000) == -1, "replace bad rate");
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_KICK,
              square, RT8_DRUM_SAMPLE_MAX + 1, 22050) == -1,
              "replace too long");
        CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
              == RT8_DRUM_SRC_OVERRIDE, "override kept");
        /* clearing falls back to built-in */
        CHECK(rt8_drums_replace_drum(&drums, RT8_DV_KICK,
              NULL, 0, 0) == 0, "clear override");
        CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
              == RT8_DRUM_SRC_BUILTIN, "fallback built-in");
    }

    /* DC removal: a sample riding on +60 offset must not thump
     * or sit off-centre. */
    {
        static int8_t dc_smp[4410];
        int i;
        double mean = 0;
        for (i = 0; i < 4410; i++)
            dc_smp[i] = (int8_t)(60 + (((i / 25) % 2) ? 40 : -40));
        fresh();
        rt8_drums_replace_drum(&drums, RT8_DV_KICK,
                               dc_smp, 4410, 22050);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        for (i = SR / 20; i < SR / 10; i++)
            mean += (double)buf[2 * i] / RT8_DRUM_FULL_SCALE;
        mean /= (SR / 10 - SR / 20);
        CHECK(fabs(mean) < 0.01, "DC removed, mean %.4f", mean);
        CHECK(peak_of(buf, SR / 2) > 0.05, "DC sample still sounds");
    }

    /* User kit: load subset, fallback, corrupt rejects keep old. */
    {
        uint32_t len = build_kit(kit_blob,
                                 (1u << RT8_DV_KICK)
                                 | (1u << RT8_DV_SNARE), 100);
        int present = -1;
        fresh();
        CHECK(rt8_drums_validate_kit(kit_blob, len, &present) == 0
              && present == 2, "validate kit present %d", present);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == 2,
              "load kit");
        CHECK(rt8_drums_kit_present_count(&drums) == 2, "kit count");
        CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
              == RT8_DRUM_SRC_KIT, "kick from kit");
        CHECK(rt8_drums_voice_source(&drums, RT8_DV_CRASH)
              == RT8_DRUM_SRC_BUILTIN, "crash falls back");
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, SR / 2, 4096);
        CHECK(peak_of(buf, SR / 2) > 0.1, "kit kick sounds");
        CHECK(rms_win(buf, SR / 4, SR / 2) == 0.0,
              "kit kick ends in silence");

        /* corrupt data byte: CRC catches it, old kit kept */
        kit_blob[RT8_DRUM_KIT_HEADER + 10] ^= 0x40;
        CHECK(rt8_drums_validate_kit(kit_blob, len, NULL) == -1,
              "corrupt CRC rejected");
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "corrupt load rejected");
        CHECK(rt8_drums_kit_present_count(&drums) == 2,
              "old kit kept after corrupt");
        kit_blob[RT8_DRUM_KIT_HEADER + 10] ^= 0x40;

        /* bad magic / version / reserved / rate / overlap, CRC fixed
         * so only the structural check can catch them */
        kit_blob[0] = 'X'; kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "bad magic rejected");
        kit_blob[0] = 'R';
        kit_blob[4] = 99; kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "bad version rejected");
        kit_blob[4] = 1;
        wr16(kit_blob + 6, 1);   /* reserved */ kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "bad reserved rejected");
        wr16(kit_blob + 6, 0);
        wr32(kit_blob + 8 + 8, 1000); kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "bad rate rejected");
        wr32(kit_blob + 8 + 8, 22050);
        /* snare entry overlaps kick entry */
        wr32(kit_blob + 8 + 12, RT8_DRUM_KIT_HEADER + 100);
        kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "overlap rejected");
        wr32(kit_blob + 8 + 12, RT8_DRUM_KIT_HEADER + 2205);
        /* entry pointing into the header */
        wr32(kit_blob + 8, 100); kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "header offset rejected");
        wr32(kit_blob + 8, RT8_DRUM_KIT_HEADER);
        /* absent drum with nonzero rate */
        wr32(kit_blob + 8 + 12 * RT8_DV_CRASH + 8, 22050);
        kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == -1,
              "absent nonzero rejected");
        wr32(kit_blob + 8 + 12 * RT8_DV_CRASH + 8, 0);
        kit_fix_crc(kit_blob, len);
        CHECK(rt8_drums_kit_present_count(&drums) == 2,
              "kit survived all rejects");
        /* truncated / oversize / NULL */
        CHECK(rt8_drums_load_kit(&drums, kit_blob, len - 10) == -1,
              "truncated rejected");
        CHECK(rt8_drums_load_kit(&drums, kit_blob,
              RT8_DRUM_KIT_MAX_BYTES + 1) == -1, "oversize rejected");
        CHECK(rt8_drums_load_kit(&drums, NULL, len) == -1,
              "NULL kit rejected");
        CHECK(rt8_drums_validate_kit(kit_blob, 10, NULL) == -1,
              "tiny blob rejected");

        /* zero-drum kit (204 bytes): valid, load = clear */
        {
            uint32_t zlen = build_kit(kit_blob, 0, 100);
            CHECK(zlen == 204, "empty kit is 204 bytes");
            CHECK(rt8_drums_validate_kit(kit_blob, zlen, &present)
                  == 0 && present == 0, "zero kit validates");
            CHECK(rt8_drums_load_kit(&drums, kit_blob, zlen) == 0,
                  "zero kit load clears");
            CHECK(rt8_drums_kit_present_count(&drums) == 0,
                  "kit cleared by empty kit");
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
                  == RT8_DRUM_SRC_BUILTIN,
                  "kick back to built-in after empty kit");
            /* and a 4-sample drum (the minimum) loads */
            memset(kit_blob, 0, 208);
            memcpy(kit_blob, "RT8K", 4);
            kit_blob[4] = 1; kit_blob[5] = 16;
            wr32(kit_blob + 8, 200);
            wr32(kit_blob + 12, 4);
            wr32(kit_blob + 16, 16000);
            kit_blob[200] = 0; kit_blob[201] = 127;
            kit_blob[202] = 128; kit_blob[203] = 255;
            kit_fix_crc(kit_blob, 208);
            CHECK(rt8_drums_load_kit(&drums, kit_blob, 208) == 1,
                  "4-sample drum loads (loader golden blob)");
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
                  == RT8_DRUM_SRC_KIT, "tiny kick from kit");
            /* 3 samples is below the minimum */
            wr32(kit_blob + 12, 3);
            kit_fix_crc(kit_blob, 208);
            CHECK(rt8_drums_load_kit(&drums, kit_blob, 208) == -1,
                  "3-sample drum rejected");
            CHECK(rt8_drums_kit_present_count(&drums) == 1,
                  "tiny kit kept after reject");
        }

        /* whole-kit load clears per-drum overrides */
        {
            static int8_t sq[2205];
            int i;
            for (i = 0; i < 2205; i++)
                sq[i] = (int8_t)(((i / 25) % 2) ? 90 : -90);
            rt8_drums_replace_drum(&drums, RT8_DV_CRASH,
                                   sq, 2205, 22050);
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_CRASH)
                  == RT8_DRUM_SRC_OVERRIDE, "override before kit");
            len = build_kit(kit_blob, 0xFFFFu, 100);
            CHECK(rt8_drums_load_kit(&drums, kit_blob, len) == 16,
                  "full kit loads");
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_CRASH)
                  == RT8_DRUM_SRC_KIT, "kit cleared override");
            /* override after kit wins for that drum */
            rt8_drums_replace_drum(&drums, RT8_DV_CRASH,
                                   sq, 2205, 22050);
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_CRASH)
                  == RT8_DRUM_SRC_OVERRIDE, "override beats kit");
            /* clear kit keeps override, rest fall back */
            rt8_drums_clear_kit(&drums);
            CHECK(rt8_drums_kit_present_count(&drums) == 0,
                  "kit cleared");
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_KICK)
                  == RT8_DRUM_SRC_BUILTIN, "kick back to built-in");
            CHECK(rt8_drums_voice_source(&drums, RT8_DV_CRASH)
                  == RT8_DRUM_SRC_OVERRIDE, "override survives");
        }
    }

    /* Kit load while a kit drum rings: silenced, no dangling. */
    {
        uint32_t len = build_kit(kit_blob, 1u << RT8_DV_KICK, 100);
        fresh();
        rt8_drums_load_kit(&drums, kit_blob, len);
        rt8_drums_trigger(&drums, RT8_DV_KICK, 127);
        rt8_drums_render_i32(&drums, buf, 512, 4096);
        CHECK(rt8_drums_active(&drums), "kit kick ringing");
        rt8_drums_clear_kit(&drums);
        CHECK(!rt8_drums_active(&drums), "clear silences kit slot");
        rt8_drums_render_i32(&drums, buf, 4096, 4096);
        CHECK(all_zero(buf, 4096), "silence after clear");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
