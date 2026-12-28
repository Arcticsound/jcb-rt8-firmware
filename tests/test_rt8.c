/*
 * test_rt8.c - host tests for the RT8 portable core.
 * Plain C11, no framework. Prints check count, exits nonzero on
 * any failure. Patterns are static: ~32 KB each is fine on a host
 * stack but the habit matters for the firmware.
 */
#include "rt8.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        checks++;                                                       \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
        }                                                               \
    } while (0)

#define CHECK_EQ(actual, expected)                                      \
    do {                                                                \
        long long a_ = (long long)(actual);                             \
        long long e_ = (long long)(expected);                           \
        checks++;                                                       \
        if (a_ != e_) {                                                 \
            failures++;                                                 \
            printf("FAIL %s:%d: %s == %lld, expected %lld\n",           \
                   __FILE__, __LINE__, #actual, a_, e_);                \
        }                                                               \
    } while (0)

static rt8_pattern_t pat;
static rt8_pattern_t pat2;
static rt8_undo_t undo;
static uint8_t buf[RT8_SERIAL_MAX];
static uint8_t buf2[RT8_SERIAL_MAX];

static int sorted_ok(const rt8_track_t *t)
{
    uint16_t i;
    for (i = 1; i < t->count; i++) {
        if (t->notes[i].start < t->notes[i - 1].start) return 0;
        if (t->notes[i].start == t->notes[i - 1].start &&
            t->notes[i].note < t->notes[i - 1].note)
            return 0;
    }
    return 1;
}

static void test_init_and_ticks(void)
{
    int i;
    rt8_pattern_init(&pat);
    CHECK_EQ(pat.bars, 4);
    CHECK_EQ(pat.beats_per_bar, 4);
    CHECK_EQ(pat.bpm_x10, 1200);
    CHECK_EQ(rt8_pattern_ticks(&pat), 4 * 4 * 96);
    for (i = 0; i < RT8_TRACKS; i++) {
        /* track 8 defaults to the drum channel (10 = index 9) */
        CHECK_EQ(pat.tracks[i].channel, i == 7 ? 9 : i);
        CHECK_EQ(pat.tracks[i].count, 0);
        CHECK_EQ(pat.tracks[i].muted, 0);
        CHECK_EQ(pat.tracks[i].solo, 0);
        CHECK_EQ(pat.tracks[i].armed, i == 0 ? 1 : 0);
    }
    pat.bars = 1; pat.beats_per_bar = 3;
    CHECK_EQ(rt8_pattern_ticks(&pat), 288);
    pat.bars = 16; pat.beats_per_bar = 6;
    CHECK_EQ(rt8_pattern_ticks(&pat), 9216);
    pat.bars = 0;
    CHECK_EQ(rt8_pattern_ticks(&pat), 0);
    CHECK_EQ(rt8_pattern_ticks(NULL), 0);
    rt8_pattern_init(NULL); /* must not crash */
}

static void test_track_add(void)
{
    rt8_track_t t;
    memset(&t, 0, sizeof(t));

    CHECK_EQ(rt8_track_add(&t, 96, 24, 60, 100), 0);
    CHECK_EQ(rt8_track_add(&t, 0, 24, 64, 90), 0);
    CHECK_EQ(rt8_track_add(&t, 96, 24, 55, 80), 0); /* same start, lower note first */
    CHECK_EQ(rt8_track_add(&t, 48, 12, 62, 70), 0);
    CHECK_EQ(t.count, 4);
    CHECK(sorted_ok(&t));
    CHECK_EQ(t.notes[0].start, 0);
    CHECK_EQ(t.notes[2].note, 55);
    CHECK_EQ(t.notes[3].note, 60);

    /* invalid arguments */
    CHECK_EQ(rt8_track_add(NULL, 0, 24, 60, 100), -1);
    CHECK_EQ(rt8_track_add(&t, 0, 0, 60, 100), -1);   /* dur 0 */
    CHECK_EQ(rt8_track_add(&t, 0, 24, 128, 100), -1); /* note */
    CHECK_EQ(rt8_track_add(&t, 0, 24, 60, 0), -1);    /* vel 0 */
    CHECK_EQ(rt8_track_add(&t, 0, 24, 60, 128), -1);  /* vel */
    CHECK_EQ(t.count, 4);

    /* full track: 512 fit, the 513th is refused, nothing breaks */
    memset(&t, 0, sizeof(t));
    {
        int i, ok = 1;
        for (i = 0; i < RT8_MAX_NOTES_PER_TRACK; i++) {
            if (rt8_track_add(&t, (uint32_t)(i * 2), 1, 60, 100) != 0)
                ok = 0;
        }
        CHECK(ok);
        CHECK_EQ(t.count, RT8_MAX_NOTES_PER_TRACK);
        CHECK_EQ(rt8_track_add(&t, 0, 1, 61, 100), -1);
        CHECK_EQ(t.count, RT8_MAX_NOTES_PER_TRACK);
        CHECK(sorted_ok(&t));
    }
}

static void test_pattern_add_note(void)
{
    rt8_pattern_init(&pat); /* 1536 ticks */

    CHECK_EQ(rt8_pattern_add_note(&pat, 1, 100, 24, 60, 100), 0);
    /* start wraps into the pattern */
    CHECK_EQ(rt8_pattern_add_note(&pat, 1, 1536 + 48, 24, 62, 100), 0);
    CHECK_EQ(rt8_pattern_add_note(&pat, 1, 1536 * 3, 24, 64, 100), 0);
    CHECK_EQ(pat.tracks[1].count, 3);
    CHECK_EQ(pat.tracks[1].notes[0].start, 0);
    CHECK_EQ(pat.tracks[1].notes[1].start, 48);
    CHECK(sorted_ok(&pat.tracks[1]));

    /* dur clamped to loop end, minimum 1 */
    CHECK_EQ(rt8_pattern_add_note(&pat, 2, 1530, 96, 60, 100), 0);
    CHECK_EQ(pat.tracks[2].notes[0].dur, 6);
    CHECK_EQ(rt8_pattern_add_note(&pat, 2, 1535, 96, 61, 100), 0);
    CHECK_EQ(pat.tracks[2].notes[1].dur, 1);
    CHECK_EQ(rt8_pattern_add_note(&pat, 2, 200, 0, 62, 100), 0);
    CHECK_EQ(pat.tracks[2].notes[0].start, 200);
    CHECK_EQ(pat.tracks[2].notes[0].dur, 1); /* dur 0 treated as 1 */

    /* invalid */
    CHECK_EQ(rt8_pattern_add_note(&pat, -1, 0, 24, 60, 100), -1);
    CHECK_EQ(rt8_pattern_add_note(&pat, 8, 0, 24, 60, 100), -1);
    CHECK_EQ(rt8_pattern_add_note(NULL, 0, 0, 24, 60, 100), -1);
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 0, 24, 200, 100), -1);
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 0, 24, 60, 0), -1);
    CHECK_EQ(pat.tracks[0].count, 0);
}

static void fill_track0(void)
{
    int i;
    rt8_pattern_init(&pat);
    for (i = 0; i < 16; i++) {
        rt8_pattern_add_note(&pat, 0, (uint32_t)(i * 96), 24,
                             (uint8_t)(60 + i), 100);
    }
}

static void test_erase_and_clear(void)
{
    fill_track0();
    CHECK_EQ(pat.tracks[0].count, 16);
    /* plain range [192, 384): starts 192, 288 */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 192, 384), 2);
    CHECK_EQ(pat.tracks[0].count, 14);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* empty range removes nothing */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 500, 500), 0);
    CHECK_EQ(pat.tracks[0].count, 14);

    /* wrap range [1344, 96): starts 1344, 1440, 0 */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 1344, 96), 3);
    CHECK_EQ(pat.tracks[0].count, 11);
    CHECK_EQ(pat.tracks[0].notes[0].start, 96);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* whole pattern via to == pattern ticks */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 0, 1536), 11);
    CHECK_EQ(pat.tracks[0].count, 0);

    fill_track0();
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 100, 100 + 1536), 16);
    CHECK_EQ(pat.tracks[0].count, 0);

    /* invalid */
    CHECK_EQ(rt8_track_erase_range(&pat, 9, 0, 96), -1);
    CHECK_EQ(rt8_track_erase_range(NULL, 0, 0, 96), -1);

    /* clear preserves channel/flags */
    fill_track0();
    pat.tracks[0].channel = 9;
    pat.tracks[0].muted = 1;
    rt8_track_clear(&pat, 0);
    CHECK_EQ(pat.tracks[0].count, 0);
    CHECK_EQ(pat.tracks[0].channel, 9);
    CHECK_EQ(pat.tracks[0].muted, 1);
    rt8_track_clear(&pat, 99); /* no crash */
    rt8_track_clear(NULL, 0);
}

static void test_quantize_grids(void)
{
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_OFF), 0);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_4), 96);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_8), 48);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_16), 24);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_32), 12);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_8T), 32);
    CHECK_EQ(rt8_quantize_grid_ticks(RT8_Q_16T), 16);
    CHECK_EQ(rt8_quantize_grid_ticks(99), 0);
    CHECK_EQ(rt8_quantize_grid_ticks(-1), 0);
}

static void test_quantize(void)
{
    rt8_pattern_init(&pat);

    /* nearest grid, tie rounds to the later line (16th = 24) */
    rt8_pattern_add_note(&pat, 0, 10, 20, 60, 100); /* -> 0 */
    rt8_pattern_add_note(&pat, 0, 14, 20, 62, 100); /* -> 24 */
    rt8_pattern_add_note(&pat, 0, 36, 20, 64, 100); /* tie -> 48 */
    rt8_pattern_add_note(&pat, 0, 96, 20, 65, 100); /* on grid */
    rt8_quantize_track(&pat, 0, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[0].count, 4);
    CHECK_EQ(pat.tracks[0].notes[0].start, 0);
    CHECK_EQ(pat.tracks[0].notes[1].start, 24);
    CHECK_EQ(pat.tracks[0].notes[2].start, 48);
    CHECK_EQ(pat.tracks[0].notes[3].start, 96);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 20); /* dur kept */
    CHECK(sorted_ok(&pat.tracks[0]));

    /* wrap at loop end: 1530 is nearest 1536 == tick 0 */
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 1530, 6, 60, 100);
    rt8_pattern_add_note(&pat, 0, 100, 6, 62, 100);
    rt8_quantize_track(&pat, 0, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[0].count, 2);
    CHECK_EQ(pat.tracks[0].notes[0].start, 0);
    CHECK_EQ(pat.tracks[0].notes[0].note, 60);
    CHECK_EQ(pat.tracks[0].notes[1].start, 96);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* strength: 50% moves halfway, 0% and OFF do nothing */
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 14, 20, 60, 100); /* target 24, delta +10 */
    rt8_pattern_add_note(&pat, 0, 106, 20, 62, 100); /* target 96, delta -10 */
    rt8_quantize_track(&pat, 0, RT8_Q_16, 50);
    CHECK_EQ(pat.tracks[0].notes[0].start, 19);
    CHECK_EQ(pat.tracks[0].notes[1].start, 101);

    rt8_quantize_track(&pat, 0, RT8_Q_16, 0);
    CHECK_EQ(pat.tracks[0].notes[0].start, 19);
    rt8_quantize_track(&pat, 0, RT8_Q_OFF, 100);
    CHECK_EQ(pat.tracks[0].notes[0].start, 19);
    rt8_quantize_track(&pat, 0, 99, 100); /* unknown grid: no-op */
    CHECK_EQ(pat.tracks[0].notes[0].start, 19);

    /* strength clamped: 250 acts as 100, -5 acts as 0 */
    rt8_quantize_track(&pat, 0, RT8_Q_16, 250);
    CHECK_EQ(pat.tracks[0].notes[0].start, 24);
    CHECK_EQ(pat.tracks[0].notes[1].start, 96);
    rt8_pattern_add_note(&pat, 0, 130, 20, 64, 100);
    rt8_quantize_track(&pat, 0, RT8_Q_16, -5);
    CHECK_EQ(pat.tracks[0].notes[2].start, 130);

    /* triplet grids */
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 30, 10, 60, 100); /* 8T grid 32 */
    rt8_pattern_add_note(&pat, 0, 70, 10, 62, 100); /* -> 64 */
    rt8_quantize_track(&pat, 0, RT8_Q_8T, 100);
    CHECK_EQ(pat.tracks[0].notes[0].start, 32);
    CHECK_EQ(pat.tracks[0].notes[1].start, 64);

    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 15, 10, 60, 100); /* 16T grid 16 */
    rt8_pattern_add_note(&pat, 0, 40, 10, 62, 100); /* tie 32/48 -> 48 */
    rt8_quantize_track(&pat, 0, RT8_Q_16T, 100);
    CHECK_EQ(pat.tracks[0].notes[0].start, 16);
    CHECK_EQ(pat.tracks[0].notes[1].start, 48);

    /* duplicates merge: same note+start after quantize keeps
     * longest dur and highest vel; different notes do not merge */
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 20, 30, 60, 80);  /* -> 24 */
    rt8_pattern_add_note(&pat, 0, 28, 50, 60, 110); /* -> 24, dup */
    rt8_pattern_add_note(&pat, 0, 25, 10, 64, 90);  /* -> 24, other note */
    rt8_quantize_track(&pat, 0, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[0].count, 2);
    CHECK_EQ(pat.tracks[0].notes[0].note, 60);
    CHECK_EQ(pat.tracks[0].notes[0].start, 24);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 50);
    CHECK_EQ(pat.tracks[0].notes[0].vel, 110);
    CHECK_EQ(pat.tracks[0].notes[1].note, 64);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* quantize_all touches every track, invalid track is a no-op */
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 14, 10, 60, 100);
    rt8_pattern_add_note(&pat, 7, 14, 10, 60, 100);
    rt8_quantize_track(&pat, 8, RT8_Q_16, 100); /* no crash */
    rt8_quantize_all(&pat, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[0].notes[0].start, 24);
    CHECK_EQ(pat.tracks[7].notes[0].start, 24);
    rt8_quantize_all(NULL, RT8_Q_16, 100); /* no crash */
}

static void test_undo(void)
{
    memset(&undo, 0, sizeof(undo));
    rt8_pattern_init(&pat);
    rt8_pattern_add_note(&pat, 0, 0, 24, 60, 100);

    /* restore with no snapshot fails, pattern untouched */
    CHECK_EQ(rt8_undo_restore(&undo, &pat), -1);
    CHECK_EQ(pat.tracks[0].count, 1);
    CHECK_EQ(rt8_undo_restore(NULL, &pat), -1);
    CHECK_EQ(rt8_undo_restore(&undo, NULL), -1);

    /* snapshot, edit, restore = undo */
    rt8_undo_snapshot(&undo, &pat);
    CHECK_EQ(undo.valid, 1);
    rt8_pattern_add_note(&pat, 0, 96, 24, 62, 100);
    pat.bpm_x10 = 900;
    CHECK_EQ(pat.tracks[0].count, 2);
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.tracks[0].count, 1);
    CHECK_EQ(pat.bpm_x10, 1200);

    /* restore again = redo (swap semantics), and again = undo */
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.tracks[0].count, 2);
    CHECK_EQ(pat.bpm_x10, 900);
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.tracks[0].count, 1);

    /* a fresh snapshot overwrites the redo state */
    rt8_pattern_add_note(&pat, 1, 0, 24, 40, 100);
    rt8_undo_snapshot(&undo, &pat);
    rt8_track_clear(&pat, 1);
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.tracks[1].count, 1);

    rt8_undo_snapshot(NULL, &pat); /* no crash */
    rt8_undo_snapshot(&undo, NULL);
}

static void test_recording(void)
{
    rt8_rec_t rec;
    rt8_pattern_init(&pat);
    rt8_rec_init(&rec);

    /* plain note */
    rt8_rec_note_on(&rec, 60, 100, 96);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 60, 192), 1);
    CHECK_EQ(pat.tracks[0].count, 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 96);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 96);
    CHECK_EQ(pat.tracks[0].notes[0].vel, 100);

    /* note-off for a pitch that is not held */
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 60, 200), 0);
    CHECK_EQ(pat.tracks[0].count, 1);

    /* very short tap gets the minimum duration */
    rt8_rec_note_on(&rec, 62, 90, 300);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 62, 302), 1);
    CHECK_EQ(pat.tracks[0].notes[1].dur, RT8_MIN_DUR_TICKS);

    /* held across the loop end, pattern-relative ticks:
     * on at 1500, off at 60 (wrapped) -> dur 96, clamped to 36 */
    rt8_rec_note_on(&rec, 64, 90, 1500);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 64, 60), 1);
    CHECK_EQ(pat.tracks[0].notes[2].start, 1500);
    CHECK_EQ(pat.tracks[0].notes[2].dur, 36);

    /* monotonic ticks crossing the loop: on 1500, off 1596 */
    rt8_pattern_init(&pat);
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 65, 90, 1500);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 65, 1596), 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 1500);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 36);

    /* monotonic ticks in a later loop wrap the start */
    rt8_rec_note_on(&rec, 67, 90, 1536 + 96);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 67, 1536 + 192), 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 96);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 96);

    /* velocity-0 / out-of-range note-ons are ignored */
    rt8_rec_note_on(&rec, 69, 0, 0);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 69, 96), 0);
    rt8_rec_note_on(&rec, 200, 100, 0); /* no crash, no overflow */

    /* a firmer landing reported while held updates the recorded
     * velocity without restarting the note (panel-key probe) */
    rt8_pattern_init(&pat);
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 60, 25, 96);
    CHECK_EQ(rt8_rec_set_vel(&rec, 60, 115), 1);
    CHECK_EQ(rt8_rec_set_vel(&rec, 61, 115), 0); /* not held */
    CHECK_EQ(rt8_rec_set_vel(&rec, 60, 0), 0);   /* invalid */
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 60, 192), 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 96);
    CHECK_EQ(pat.tracks[0].notes[0].vel, 115);

    /* retrigger restarts the held note */
    rt8_pattern_init(&pat);
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 60, 80, 0);
    rt8_rec_note_on(&rec, 60, 120, 96);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 60, 144), 1);
    CHECK_EQ(pat.tracks[0].count, 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 96);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 48);
    CHECK_EQ(pat.tracks[0].notes[0].vel, 120);

    /* flush closes everything held (stop pressed) */
    rt8_rec_note_on(&rec, 60, 100, 200);
    rt8_rec_note_on(&rec, 64, 100, 200);
    rt8_rec_note_on(&rec, 67, 100, 210);
    rt8_rec_flush(&rec, &pat, 0, 296);
    CHECK_EQ(pat.tracks[0].count, 4);
    CHECK(sorted_ok(&pat.tracks[0]));
    rt8_rec_flush(&rec, &pat, 0, 400); /* nothing held: no-op */
    CHECK_EQ(pat.tracks[0].count, 4);

    /* invalid track keeps held state; valid flush then works */
    rt8_rec_note_on(&rec, 72, 100, 0);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 9, 72, 96), 0);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 72, 96), 1);

    /* full track: note-off reports 0 and clears the held note */
    rt8_pattern_init(&pat);
    rt8_rec_init(&rec);
    {
        int i;
        for (i = 0; i < RT8_MAX_NOTES_PER_TRACK; i++) {
            rt8_track_add(&pat.tracks[0], (uint32_t)(i * 3), 1, 40, 90);
        }
    }
    rt8_rec_note_on(&rec, 60, 100, 0);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 0, 60, 96), 0);
    CHECK_EQ(rec.active[60], 0);
    CHECK_EQ(pat.tracks[0].count, RT8_MAX_NOTES_PER_TRACK);
}

static void test_clock(void)
{
    CHECK_EQ(rt8_us_per_tick(1200), 5208);  /* 500ms quarter / 96 */
    CHECK_EQ(rt8_us_per_tick(600), 10417);
    CHECK_EQ(rt8_us_per_tick(2400), 2604);
    CHECK_EQ(rt8_us_per_tick(0), 0);

    /* 120 BPM MIDI clock: one clock every 20833 us */
    CHECK_EQ(rt8_ext_bpm_x10(20833), 1200);
    CHECK_EQ(rt8_ext_bpm_x10(41667), 600);
    CHECK_EQ(rt8_ext_bpm_x10(10417), 2400);
    /* absurd input */
    CHECK_EQ(rt8_ext_bpm_x10(0), 0);
    CHECK_EQ(rt8_ext_bpm_x10(100), 0);       /* way over 300 BPM */
    CHECK_EQ(rt8_ext_bpm_x10(1000000), 0);   /* way under 20 BPM */
    /* range edges: 20.0 and 300.0 BPM are accepted */
    CHECK_EQ(rt8_ext_bpm_x10(125000), 200);
    CHECK_EQ(rt8_ext_bpm_x10(8333), 3000);

    /* round trip: bpm -> us/tick -> clock interval -> bpm.
     * 4 ticks = 1 MIDI clock (96/24), within rounding. */
    {
        uint32_t us_tick = rt8_us_per_tick(1234);
        CHECK_EQ(rt8_ext_bpm_x10(us_tick * 4), 1234);
    }
}

static void build_demo_pattern(void)
{
    int tr, i;
    rt8_pattern_init(&pat);
    pat.bars = 2;
    pat.beats_per_bar = 3;
    pat.bpm_x10 = 985;
    for (tr = 0; tr < RT8_TRACKS; tr++) {
        pat.tracks[tr].channel = (uint8_t)(15 - tr);
        pat.tracks[tr].muted = (uint8_t)(tr % 2);
        pat.tracks[tr].solo = (uint8_t)(tr == 3);
        pat.tracks[tr].armed = (uint8_t)(tr == 5);
        for (i = 0; i <= tr; i++) {
            rt8_pattern_add_note(&pat, tr, (uint32_t)(i * 48),
                                 (uint16_t)(24 + i),
                                 (uint8_t)(36 + tr * 3 + i),
                                 (uint8_t)(60 + i));
        }
    }
}

static int patterns_equal(const rt8_pattern_t *a, const rt8_pattern_t *b)
{
    int tr;
    if (a->bars != b->bars || a->beats_per_bar != b->beats_per_bar ||
        a->bpm_x10 != b->bpm_x10)
        return 0;
    for (tr = 0; tr < RT8_TRACKS; tr++) {
        const rt8_track_t *ta = &a->tracks[tr];
        const rt8_track_t *tb = &b->tracks[tr];
        uint16_t i;
        if (ta->count != tb->count || ta->channel != tb->channel ||
            ta->muted != tb->muted || ta->solo != tb->solo ||
            ta->armed != tb->armed ||
            rt8_track_bars(a, tr) != rt8_track_bars(b, tr) ||
            ta->volume != tb->volume ||
            ta->ctrl_count != tb->ctrl_count)
            return 0;
        for (i = 0; i < ta->ctrl_count; i++) {
            if (ta->ctrls[i].start != tb->ctrls[i].start ||
                ta->ctrls[i].value != tb->ctrls[i].value ||
                ta->ctrls[i].type != tb->ctrls[i].type ||
                ta->ctrls[i].num != tb->ctrls[i].num)
                return 0;
        }
        for (i = 0; i < ta->count; i++) {
            if (ta->notes[i].start != tb->notes[i].start ||
                ta->notes[i].dur != tb->notes[i].dur ||
                ta->notes[i].note != tb->notes[i].note ||
                ta->notes[i].vel != tb->notes[i].vel)
                return 0;
        }
    }
    return 1;
}

/* Rewrite the CRC after deliberately corrupting a field, so the
 * range checks (not the CRC) are what must reject the buffer. */
static void fix_crc(uint8_t *b, uint32_t len)
{
    uint32_t crc = rt8_crc32(b, len - 4);
    b[len - 4] = (uint8_t)(crc & 0xFFu);
    b[len - 3] = (uint8_t)((crc >> 8) & 0xFFu);
    b[len - 2] = (uint8_t)((crc >> 16) & 0xFFu);
    b[len - 1] = (uint8_t)((crc >> 24) & 0xFFu);
}

static void test_serialize(void)
{
    uint32_t len, total_notes = 0;
    int tr;

    /* CRC32 known vector */
    CHECK_EQ(rt8_crc32((const uint8_t *)"123456789", 9), 0xCBF43926u);
    CHECK_EQ(rt8_crc32(NULL, 0), 0);
    CHECK_EQ(rt8_crc32((const uint8_t *)"", 0), 0);

    build_demo_pattern();
    for (tr = 0; tr < RT8_TRACKS; tr++) total_notes += pat.tracks[tr].count;
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK_EQ(len, 16 + RT8_TRACKS * 8 + total_notes * 8 + 4);
    CHECK(memcmp(buf, "RT8P", 4) == 0);
    CHECK_EQ(buf[4], RT8_SERIAL_VERSION);

    /* round trip reproduces the pattern exactly */
    memset(&pat2, 0xAA, sizeof(pat2));
    CHECK_EQ(rt8_deserialize(&pat2, buf, len), 0);
    CHECK(patterns_equal(&pat, &pat2));

    /* empty default pattern round trips too */
    rt8_pattern_init(&pat2);
    len = rt8_serialize(&pat2, buf2, sizeof(buf2));
    CHECK_EQ(len, 16 + RT8_TRACKS * 8 + 4);
    CHECK_EQ(rt8_deserialize(&pat, buf2, len), 0);
    CHECK(patterns_equal(&pat, &pat2));

    /* too-small capacity and NULLs write/return nothing */
    build_demo_pattern();
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK(len > 0);
    CHECK_EQ(rt8_serialize(&pat, buf2, len - 1), 0);
    CHECK_EQ(rt8_serialize(NULL, buf, sizeof(buf)), 0);
    CHECK_EQ(rt8_serialize(&pat, NULL, sizeof(buf)), 0);
    CHECK_EQ(rt8_deserialize(NULL, buf, len), -1);
    CHECK_EQ(rt8_deserialize(&pat2, NULL, len), -1);

    /* invalid pattern cannot be serialized */
    pat.bars = RT8_MAX_BARS + 1;
    CHECK_EQ(rt8_serialize(&pat, buf2, sizeof(buf2)), 0);
    pat.bars = 2;
    pat.tracks[0].channel = 16;
    CHECK_EQ(rt8_serialize(&pat, buf2, sizeof(buf2)), 0);
    pat.tracks[0].channel = 15;

    /* corruption: every flavour rejected, destination untouched */
    rt8_pattern_init(&pat2);
    rt8_pattern_add_note(&pat2, 0, 0, 24, 60, 100); /* sentinel */

#define EXPECT_REJECT(mutated_len)                                      \
    do {                                                                \
        CHECK_EQ(rt8_deserialize(&pat2, buf2, (mutated_len)), -1);      \
        CHECK_EQ(pat2.tracks[0].count, 1);                              \
        CHECK_EQ(pat2.tracks[0].notes[0].note, 60);                     \
    } while (0)

    memcpy(buf2, buf, len);
    buf2[20] ^= 0xFF; /* flip a payload byte: CRC catches it */
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[0] = 'X'; /* bad magic */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[4] = 99; /* unknown version */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    EXPECT_REJECT(len - 1); /* truncated */
    EXPECT_REJECT(len + 1); /* trailing junk / length mismatch */
    EXPECT_REJECT(10);      /* far too short */
    EXPECT_REJECT(0);

    memcpy(buf2, buf, len);
    buf2[5] = RT8_MAX_BARS + 1; /* bars out of range, CRC fixed */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[6] = 5; /* beats not 3/4/6 */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[8] = 0; buf2[9] = 0; /* bpm 0 */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[16] = 16; /* track 0 channel out of range */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[17] = 0x80; /* unknown flag bit */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    /* first note of track 0 sits at offset 24 (v2 track header):
     * start u32, dur u16, note, vel. Push start past the end. */
    memcpy(buf2, buf, len);
    buf2[24] = 0xFF; buf2[25] = 0xFF; buf2[26] = 0xFF; buf2[27] = 0x7F;
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[30] = 200; /* note number out of range */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    memcpy(buf2, buf, len);
    buf2[31] = 0; /* velocity 0 */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

    /* count claiming more notes than the buffer holds */
    memcpy(buf2, buf, len);
    buf2[18] = 0x00; buf2[19] = 0x02; /* count = 512 */
    fix_crc(buf2, len);
    EXPECT_REJECT(len);

#undef EXPECT_REJECT

    /* a full track serializes and round-trips */
    rt8_pattern_init(&pat);
    {
        int i;
        for (i = 0; i < RT8_MAX_NOTES_PER_TRACK; i++) {
            rt8_pattern_add_note(&pat, 0, (uint32_t)(i * 3), 2,
                                 (uint8_t)(i % 128), 100);
        }
    }
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK_EQ(len, 16 + RT8_TRACKS * 8 +
                      RT8_MAX_NOTES_PER_TRACK * 8 + 4);
    CHECK_EQ(rt8_deserialize(&pat2, buf, len), 0);
    CHECK(patterns_equal(&pat, &pat2));
}

static void test_note_editing(void)
{
    int idx;
    rt8_pattern_init(&pat);            /* 4 bars 4/4 = 1536 ticks */
    rt8_pattern_add_note(&pat, 0, 0, 96, 60, 100);
    rt8_pattern_add_note(&pat, 0, 96, 96, 64, 90);
    rt8_pattern_add_note(&pat, 0, 192, 48, 67, 80);
    CHECK_EQ(pat.tracks[0].count, 3);

    /* find */
    CHECK_EQ(rt8_note_find(&pat, 0, 96, 64), 1);
    CHECK_EQ(rt8_note_find(&pat, 0, 96, 60), -1);
    CHECK_EQ(rt8_note_find(&pat, 0, 9999, 60), -1);
    CHECK_EQ(rt8_note_find(&pat, 8, 0, 60), -1);
    CHECK_EQ(rt8_note_find(NULL, 0, 0, 60), -1);

    /* move in time and pitch; re-sorted, new index returned */
    idx = rt8_note_move(&pat, 0, 0, 288, 62);
    CHECK_EQ(idx, 2);
    CHECK_EQ(pat.tracks[0].notes[2].start, 288);
    CHECK_EQ(pat.tracks[0].notes[2].note, 62);
    CHECK_EQ(pat.tracks[0].notes[2].dur, 96);
    CHECK_EQ(pat.tracks[0].notes[2].vel, 100);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* move wraps start into the loop and clamps dur at the end */
    idx = rt8_note_move(&pat, 0, idx, 1536 + 1500, 62);
    CHECK_EQ(pat.tracks[0].notes[idx].start, 1500);
    CHECK_EQ(pat.tracks[0].notes[idx].dur, 36);
    CHECK(sorted_ok(&pat.tracks[0]));

    /* invalid moves change nothing */
    CHECK_EQ(rt8_note_move(&pat, 0, 99, 0, 60), -1);
    CHECK_EQ(rt8_note_move(&pat, 0, 0, 0, 200), -1);
    CHECK_EQ(rt8_note_move(&pat, -1, 0, 0, 60), -1);
    CHECK_EQ(pat.tracks[0].count, 3);

    /* set duration/velocity, clamped */
    CHECK_EQ(rt8_note_set(&pat, 0, 0, 24, 127), 0);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 24);
    CHECK_EQ(pat.tracks[0].notes[0].vel, 127);
    CHECK_EQ(rt8_note_set(&pat, 0, 0, 0, 1), 0);
    CHECK_EQ(pat.tracks[0].notes[0].dur, 1);
    CHECK_EQ(rt8_note_set(&pat, 0, 0, 60000, 100), 0);
    CHECK(pat.tracks[0].notes[0].dur <= 1536);
    CHECK_EQ(rt8_note_set(&pat, 0, 0, 24, 0), -1);
    CHECK_EQ(rt8_note_set(&pat, 0, 42, 24, 100), -1);

    /* delete shifts down */
    CHECK_EQ(rt8_note_delete(&pat, 0, 0), 0);
    CHECK_EQ(pat.tracks[0].count, 2);
    CHECK(sorted_ok(&pat.tracks[0]));
    CHECK_EQ(rt8_note_delete(&pat, 0, 2), -1);
    CHECK_EQ(rt8_note_delete(&pat, 0, -1), -1);

    /* toggle: add, delete, wrap, invalid */
    CHECK_EQ(rt8_note_toggle(&pat, 7, 0, 36, 24, 110), 1);
    CHECK_EQ(rt8_note_toggle(&pat, 7, 48, 38, 24, 110), 1);
    CHECK_EQ(pat.tracks[7].count, 2);
    CHECK_EQ(rt8_note_toggle(&pat, 7, 0, 36, 24, 110), 0);
    CHECK_EQ(pat.tracks[7].count, 1);
    CHECK_EQ(rt8_note_toggle(&pat, 7, 1536, 42, 24, 90), 1);
    CHECK_EQ(rt8_note_find(&pat, 7, 0, 42), 0);
    CHECK_EQ(rt8_note_toggle(&pat, 7, 0, 200, 24, 90), -1);
    CHECK_EQ(rt8_note_toggle(&pat, 7, 96, 36, 24, 0), -1);

    /* toggle on a full track fails cleanly */
    {
        int i;
        rt8_pattern_init(&pat);
        for (i = 0; i < RT8_MAX_NOTES_PER_TRACK; i++)
            rt8_pattern_add_note(&pat, 0, (uint32_t)(i * 3), 2,
                                 (uint8_t)(i % 128), 100);
        CHECK_EQ(rt8_note_toggle(&pat, 0, 1, 60, 24, 100), -1);
        CHECK_EQ(pat.tracks[0].count, RT8_MAX_NOTES_PER_TRACK);
    }
}

/* 0.3.0: 128 bars. Whole-song patterns: tick math, recording in
 * the last bar, wrap, quantize, undo, save/load, and migration
 * of 0.1.0/0.2.0 songs (format v1, bars <= 8) unchanged. */
static void test_long_patterns(void)
{
    uint32_t len, plen;
    rt8_rec_t rec;

    rt8_pattern_init(&pat);
    pat.bars = RT8_MAX_BARS;              /* 128 bars of 4/4 */
    plen = rt8_pattern_ticks(&pat);
    CHECK_EQ(plen, 49152);
    pat.beats_per_bar = 6;                /* 128 bars of 6/8 */
    CHECK_EQ(rt8_pattern_ticks(&pat), 73728);
    pat.beats_per_bar = 4;

    /* Notes in bar 1, bar 64 and the last bar, kept sorted. */
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 127u * 384 + 96, 96,
                                  67, 100), 0);
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 0, 96, 60, 100), 0);
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 63u * 384, 96, 64, 90), 0);
    CHECK_EQ(pat.tracks[0].count, 3);
    CHECK(sorted_ok(&pat.tracks[0]));
    CHECK_EQ(pat.tracks[0].notes[2].start, 127u * 384 + 96);

    /* Start wraps at the 128-bar loop end. */
    CHECK_EQ(rt8_pattern_add_note(&pat, 1, plen + 48, 24, 62, 80), 0);
    CHECK_EQ(pat.tracks[1].notes[0].start, 48);

    /* Record a held note starting in bar 127 (monotonic ticks,
     * second time around the loop), released after the wrap. */
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 72, 110, plen + 126u * 384);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 2, 72,
                              2u * plen + 96), 1);
    CHECK_EQ(pat.tracks[2].count, 1);
    CHECK_EQ(pat.tracks[2].notes[0].start, 126u * 384);
    CHECK(pat.tracks[2].notes[0].dur <= plen - 126u * 384);

    /* A note held over the whole 128-bar 6/8 loop saturates its
     * u16 duration instead of wrapping to a short note. */
    pat.beats_per_bar = 6;
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 65, 100, 0);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 3, 65, 73728), 1);
    CHECK_EQ(pat.tracks[3].notes[0].dur, 65535);
    pat.beats_per_bar = 4;

    /* Quantize a slightly-late note in the last bar to 1/16. */
    rt8_pattern_add_note(&pat, 4, 127u * 384 + 100, 24, 60, 100);
    rt8_quantize_track(&pat, 4, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[4].notes[0].start, 127u * 384 + 96);

    /* Erase across the wrap removes last-bar and bar-1 notes. */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 127u * 384, 96), 2);
    CHECK_EQ(pat.tracks[0].count, 1);
    CHECK_EQ(pat.tracks[0].notes[0].start, 63u * 384);

    /* Undo snapshot/restore at 128 bars. */
    rt8_undo_snapshot(&undo, &pat);
    rt8_track_clear(&pat, 0);
    CHECK_EQ(pat.tracks[0].count, 0);
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.bars, 128);
    CHECK_EQ(pat.tracks[0].count, 1);

    /* Serialize/deserialize round-trip at 128 bars. */
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK(len > 0);
    CHECK_EQ(buf[4], RT8_SERIAL_VERSION);
    CHECK_EQ(buf[5], 128);
    CHECK_EQ(rt8_deserialize(&pat2, buf, len), 0);
    CHECK(patterns_equal(&pat, &pat2));

    /* Migration: a 0.1.0/0.2.0 song (v1, 8 bars) loads as-is,
     * and re-saving it does not change its length. */
    rt8_pattern_init(&pat);
    pat.bars = 8;
    rt8_pattern_add_note(&pat, 0, 7u * 384, 96, 60, 100);
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK(len > 0);
    CHECK_EQ(rt8_deserialize(&pat2, buf, len), 0);
    CHECK_EQ(pat2.bars, 8);
    CHECK(patterns_equal(&pat, &pat2));
    CHECK_EQ(rt8_serialize(&pat2, buf2, sizeof(buf2)), len);
    CHECK(memcmp(buf, buf2, len) == 0);
}

static void test_controllers(void)
{
    uint16_t v = 0;
    uint32_t len;
    rt8_pattern_init(&pat);            /* 4 bars = 1536 ticks */

    /* Sustain pedal: state changes only, normalized. */
    CHECK_EQ(rt8_ctrl_add(&pat, 0, 0, RT8_CTRL_CC, 64, 0), 0);
    CHECK_EQ(pat.tracks[0].ctrl_count, 0);   /* up with no down */
    CHECK_EQ(rt8_ctrl_add(&pat, 0, 10, RT8_CTRL_CC, 64, 100), 0);
    CHECK_EQ(rt8_ctrl_add(&pat, 0, 50, RT8_CTRL_CC, 64, 127), 0);
    CHECK_EQ(pat.tracks[0].ctrl_count, 1);   /* repeat dropped */
    CHECK_EQ(pat.tracks[0].ctrls[0].value, 127);
    CHECK_EQ(rt8_ctrl_add(&pat, 0, 400, RT8_CTRL_CC, 64, 20), 0);
    CHECK_EQ(pat.tracks[0].ctrl_count, 2);
    CHECK_EQ(pat.tracks[0].ctrls[1].value, 0);
    /* State chasing, including wrap carry-over. */
    CHECK_EQ(rt8_ctrl_state_at(&pat, 0, 0, RT8_CTRL_CC, 64, &v), 1);
    CHECK_EQ(v, 0);                    /* up event wraps to start */
    CHECK_EQ(rt8_ctrl_state_at(&pat, 0, 100, RT8_CTRL_CC, 64, &v), 1);
    CHECK_EQ(v, 127);
    CHECK_EQ(rt8_ctrl_state_at(&pat, 0, 1000, RT8_CTRL_CC, 64, &v), 1);
    CHECK_EQ(v, 0);
    CHECK_EQ(rt8_ctrl_state_at(&pat, 0, 100, RT8_CTRL_CC, 1, &v), 0);

    /* Pedal quantizes with the notes and still alternates. */
    rt8_quantize_track(&pat, 0, RT8_Q_16, 100);
    CHECK_EQ(pat.tracks[0].ctrls[0].start, 0);
    CHECK_EQ(pat.tracks[0].ctrls[1].start, 408);
    CHECK_EQ(pat.tracks[0].ctrl_count, 2);

    /* Pitch bend: thinned to one event per 6 ticks, tiny moves
     * dropped, return to center always kept. */
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 0, RT8_CTRL_BEND, 0, 8192), 0);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 2, RT8_CTRL_BEND, 0, 9000), 0);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 4, RT8_CTRL_BEND, 0, 10000), 0);
    CHECK_EQ(pat.tracks[1].ctrl_count, 1);   /* folded together */
    CHECK_EQ(pat.tracks[1].ctrls[0].value, 10000);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 48, RT8_CTRL_BEND, 0, 10010), 0);
    CHECK_EQ(pat.tracks[1].ctrl_count, 1);   /* too small */
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 96, RT8_CTRL_BEND, 0, 8192), 0);
    CHECK_EQ(pat.tracks[1].ctrl_count, 2);   /* center kept */
    CHECK_EQ(rt8_ctrl_state_at(&pat, 1, 60, RT8_CTRL_BEND, 0, &v), 1);
    CHECK_EQ(v, 10000);

    /* Mod wheel + a general CC record; volume/panic never do. */
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 0, RT8_CTRL_CC, 1, 40), 0);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 24, RT8_CTRL_CC, 74, 90), 0);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 24, RT8_CTRL_CC, 7, 90), -1);
    CHECK_EQ(rt8_ctrl_add(&pat, 1, 24, RT8_CTRL_CC, 123, 0), -1);
    CHECK_EQ(pat.tracks[1].ctrl_count, 4);

    /* Clear controllers: one kind, then all. Undo covers them. */
    rt8_undo_snapshot(&undo, &pat);
    CHECK_EQ(rt8_ctrl_clear(&pat, 1, RT8_CTRL_BEND, 0), 2);
    CHECK_EQ(pat.tracks[1].ctrl_count, 2);
    CHECK_EQ(rt8_ctrl_clear(&pat, 1, RT8_CTRL_CC, -1), 2);
    CHECK_EQ(pat.tracks[1].ctrl_count, 0);
    CHECK_EQ(rt8_undo_restore(&undo, &pat), 0);
    CHECK_EQ(pat.tracks[1].ctrl_count, 4);

    /* Replace-erase range takes controllers with the notes. */
    CHECK_EQ(rt8_track_erase_range(&pat, 0, 0, 100), 0);
    CHECK_EQ(pat.tracks[0].ctrl_count, 1);   /* pedal-up remains */

    /* Round-trip with controllers, volume, track bars. */
    pat.tracks[0].volume = 64;
    CHECK_EQ(rt8_track_set_bars(&pat, 7, 2), 0);
    len = rt8_serialize(&pat, buf, sizeof(buf));
    CHECK(len > 0);
    CHECK_EQ(buf[4], 2);
    CHECK_EQ(rt8_deserialize(&pat2, buf, len), 0);
    CHECK(patterns_equal(&pat, &pat2));
    CHECK_EQ(pat2.tracks[0].volume, 64);
    CHECK_EQ(rt8_track_bars(&pat2, 7), 2);
}

static void test_per_track_bars_and_mixer(void)
{
    rt8_rec_t rec;
    uint32_t len;
    rt8_pattern_init(&pat);            /* song 4 bars */
    CHECK_EQ(rt8_track_bars(&pat, 0), 4);
    CHECK_EQ(rt8_track_ticks(&pat, 0), 1536);

    /* 2-bar drums under a longer song; song grows to longest. */
    CHECK_EQ(rt8_track_set_bars(&pat, 7, 2), 0);
    CHECK_EQ(rt8_track_set_bars(&pat, 0, 8), 0);
    CHECK_EQ(pat.bars, 8);
    CHECK_EQ(rt8_track_ticks(&pat, 7), 768);
    CHECK_EQ(rt8_track_ticks(&pat, 0), 3072);
    /* Notes wrap inside their own track loop. */
    CHECK_EQ(rt8_pattern_add_note(&pat, 7, 768 + 96, 24, 36, 100), 0);
    CHECK_EQ(pat.tracks[7].notes[0].start, 96);
    CHECK_EQ(rt8_pattern_add_note(&pat, 0, 7u * 384, 96, 60, 100), 0);
    CHECK_EQ(pat.tracks[0].notes[0].start, 7u * 384);
    /* Recording wraps at the track loop, not the song loop. */
    rt8_rec_init(&rec);
    rt8_rec_note_on(&rec, 38, 90, 700);
    CHECK_EQ(rt8_rec_note_off(&rec, &pat, 7, 38, 800), 1);
    CHECK_EQ(pat.tracks[7].notes[1].start, 700);
    CHECK(pat.tracks[7].notes[1].dur <= 68);
    /* Shrinking a track erases past its new end only. */
    CHECK_EQ(rt8_track_set_bars(&pat, 0, 4), 0);
    CHECK_EQ(pat.tracks[0].count, 0);
    CHECK_EQ(pat.bars, 8);             /* follow tracks stay 8 */
    CHECK_EQ(rt8_track_bars(&pat, 7), 2);
    CHECK_EQ(rt8_track_set_bars(&pat, 0, 0), -1);
    CHECK_EQ(rt8_track_set_bars(&pat, 0, 129), -1);

    /* Mixer velocity scaling. */
    CHECK_EQ(rt8_scale_vel(100, 100), 100);
    CHECK_EQ(rt8_scale_vel(100, 50), 50);
    CHECK_EQ(rt8_scale_vel(100, 0), 0);
    CHECK_EQ(rt8_scale_vel(0, 127), 0);
    CHECK_EQ(rt8_scale_vel(127, 127), 127);
    CHECK_EQ(rt8_scale_vel(1, 1), 1);
    /* Boost must not flatten touch: soft and hard stay apart,
     * and no two different hard notes clamp to the same value. */
    CHECK_EQ(rt8_scale_vel(20, 127), 33);
    CHECK_EQ(rt8_scale_vel(100, 127), 103);
    CHECK_EQ(rt8_scale_vel(120, 127), 120);
    CHECK(rt8_scale_vel(110, 127) < rt8_scale_vel(120, 127));
    CHECK(rt8_scale_vel(120, 127) < rt8_scale_vel(127, 127));

    /* v1 migration: hand-build a 0.4.0-style file (version 1,
     * 4-byte track headers, notes only) and load it. */
    {
        uint8_t *b = buf;
        uint32_t pos = 16, crc;
        int i;
        memset(b, 0, 200);
        memcpy(b, "RT8P", 4);
        b[4] = 1; b[5] = 8; b[6] = 4;
        b[8] = 0xB0; b[9] = 0x04;      /* 1200 */
        b[10] = RT8_TRACKS;
        for (i = 0; i < RT8_TRACKS; i++) {
            b[pos] = (uint8_t)(i == 7 ? 9 : i);
            b[pos + 1] = i == 0 ? 4 : 0;
            b[pos + 2] = i == 0 ? 1 : 0;
            b[pos + 3] = 0;
            pos += 4;
            if (i == 0) {
                b[pos + 1] = 0x0B;     /* start 0xB00 = 2816 */
                b[pos + 4] = 96;       /* dur */
                b[pos + 6] = 60;
                b[pos + 7] = 100;
                pos += 8;
            }
        }
        len = pos + 4;
        b[12] = (uint8_t)len;
        crc = rt8_crc32(b, pos);
        memcpy(b + pos, &crc, 4);      /* host is little-endian */
        CHECK_EQ(rt8_deserialize(&pat2, b, len), 0);
        CHECK_EQ(pat2.bars, 8);
        CHECK_EQ(pat2.tracks[0].count, 1);
        CHECK_EQ(pat2.tracks[0].notes[0].start, 2816);
        CHECK_EQ(rt8_track_bars(&pat2, 0), 8);
        CHECK_EQ(rt8_track_bars(&pat2, 7), 8);
        CHECK_EQ(pat2.tracks[0].volume, 100);
        CHECK_EQ(pat2.tracks[0].ctrl_count, 0);
        /* Re-saving writes v2 and loads back equal. */
        len = rt8_serialize(&pat2, buf2, sizeof(buf2));
        CHECK_EQ(buf2[4], 2);
        CHECK_EQ(rt8_deserialize(&pat, buf2, len), 0);
        CHECK(patterns_equal(&pat, &pat2));
    }
}


int main(void)
{
    test_init_and_ticks();
    test_track_add();
    test_pattern_add_note();
    test_erase_and_clear();
    test_note_editing();
    test_quantize_grids();
    test_quantize();
    test_undo();
    test_recording();
    test_clock();
    test_serialize();
    test_long_patterns();
    test_controllers();
    test_per_track_bars_and_mixer();

    printf("sizeof(rt8_note_t)    = %zu\n", sizeof(rt8_note_t));
    printf("sizeof(rt8_track_t)   = %zu\n", sizeof(rt8_track_t));
    printf("sizeof(rt8_pattern_t) = %zu\n", sizeof(rt8_pattern_t));
    printf("sizeof(rt8_undo_t)    = %zu\n", sizeof(rt8_undo_t));
    printf("sizeof(rt8_rec_t)     = %zu\n", sizeof(rt8_rec_t));
    printf("RT8_SERIAL_MAX        = %u\n", (unsigned)RT8_SERIAL_MAX);
    printf("%d checks, %d failures\n", checks, failures);
    if (failures == 0) printf("ALL TESTS PASSED\n");
    return failures == 0 ? 0 : 1;
}
