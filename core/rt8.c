/*
 * rt8.c - JCB RT8 MIDI Recorder, portable core. See rt8.h.
 *
 * No malloc, no floating point, no recursion, bounded loops only
 * (worst case is the 512-note insertion sort). Large pattern
 * copies use memcpy; the undo swap moves 64-byte chunks so no
 * 32 KB temporary ever lands on the stack.
 */
#include "rt8.h"

#include <string.h>

/* ---- small helpers -------------------------------------------------- */

static int track_index_valid(const rt8_pattern_t *p, int track)
{
    return p != NULL && track >= 0 && track < RT8_TRACKS;
}

static int note_args_valid(uint16_t dur, uint8_t note, uint8_t vel)
{
    return dur >= 1 && note <= 127 && vel >= 1 && vel <= 127;
}

/* Sort order: start ascending, then note ascending. */
static int note_before(const rt8_note_t *a, const rt8_note_t *b)
{
    if (a->start != b->start) return a->start < b->start;
    return a->note < b->note;
}

/* Stable insertion sort; count <= 512 so this is plenty fast and
 * needs no extra storage. */
static void sort_track(rt8_track_t *t)
{
    uint16_t i;
    for (i = 1; i < t->count; i++) {
        rt8_note_t tmp = t->notes[i];
        uint16_t j = i;
        while (j > 0 && note_before(&tmp, &t->notes[j - 1])) {
            t->notes[j] = t->notes[j - 1];
            j--;
        }
        t->notes[j] = tmp;
    }
}

/* ---- pattern basics ------------------------------------------------- */

uint32_t rt8_pattern_ticks(const rt8_pattern_t *p)
{
    if (p == NULL || p->bars == 0 || p->beats_per_bar == 0) return 0;
    return (uint32_t)p->bars * (uint32_t)p->beats_per_bar *
           (uint32_t)RT8_PPQN;
}

uint8_t rt8_track_bars(const rt8_pattern_t *p, int track)
{
    if (!track_index_valid(p, track)) return 0;
    return p->tracks[track].bars ? p->tracks[track].bars : p->bars;
}

uint32_t rt8_track_ticks(const rt8_pattern_t *p, int track)
{
    uint8_t bars = rt8_track_bars(p, track);
    if (bars == 0 || p->beats_per_bar == 0) return 0;
    return (uint32_t)bars * (uint32_t)p->beats_per_bar *
           (uint32_t)RT8_PPQN;
}

uint8_t rt8_scale_vel(uint8_t vel, uint8_t volume)
{
    uint32_t v;
    if (vel == 0 || volume == 0) return 0;
    if (volume > 100) {
        /* Boost with a soft knee, never a clamp: plain
         * vel*127/100 pinned every hard note at 127, so a
         * boosted track played flat. This keeps soft and hard
         * apart (20 -> 33, 120 -> 121 at volume 127). */
        v = vel + (127u - vel) * (volume - 100u) / 216u;
    } else {
        v = ((uint32_t)vel * volume + 50u) / 100u;
    }
    if (v < 1) v = 1;
    if (v > 127) v = 127;
    return (uint8_t)v;
}

int rt8_track_set_bars(rt8_pattern_t *p, int track, int bars)
{
    rt8_track_t *t;
    uint32_t old_ticks, new_ticks;
    int i;
    if (!track_index_valid(p, track)) return -1;
    if (bars < 1 || bars > RT8_MAX_BARS) return -1;
    if (p->beats_per_bar == 0) return -1;
    t = &p->tracks[track];
    old_ticks = rt8_track_ticks(p, track);
    new_ticks = (uint32_t)bars * p->beats_per_bar * RT8_PPQN;
    if (new_ticks < old_ticks) {
        /* Erase past-the-end material before shrinking. */
        uint16_t r, w = 0;
        (void)rt8_track_erase_range(p, track, new_ticks, old_ticks);
        for (r = 0; r < t->ctrl_count; r++) {
            if (t->ctrls[r].start < new_ticks) {
                if (w != r) t->ctrls[w] = t->ctrls[r];
                w++;
            }
        }
        t->ctrl_count = w;
    }
    t->bars = (uint8_t)bars;
    /* Song length is the longest track (never shrinks below a
     * track that still runs longer). */
    if (bars > p->bars) p->bars = (uint8_t)bars;
    else {
        int longest = 1;
        for (i = 0; i < RT8_TRACKS; i++) {
            int b = rt8_track_bars(p, i);
            if (b > longest) longest = b;
        }
        p->bars = (uint8_t)longest;
    }
    return 0;
}

/* ---- controller events ---------------------------------------------- */

static int ctrl_before(const rt8_ctrl_t *a, const rt8_ctrl_t *b)
{
    if (a->start != b->start) return a->start < b->start;
    if (a->type != b->type) return a->type < b->type;
    return a->num < b->num;
}

static void sort_ctrls(rt8_track_t *t)
{
    uint16_t i;
    for (i = 1; i < t->ctrl_count; i++) {
        rt8_ctrl_t tmp = t->ctrls[i];
        uint16_t j = i;
        while (j > 0 && ctrl_before(&tmp, &t->ctrls[j - 1])) {
            t->ctrls[j] = t->ctrls[j - 1];
            j--;
        }
        t->ctrls[j] = tmp;
    }
}

int rt8_ctrl_state_at(const rt8_pattern_t *p, int track, uint32_t pos,
                      uint8_t type, uint8_t num, uint16_t *value)
{
    const rt8_track_t *t;
    uint32_t ticks;
    int i, found = -1;
    if (!track_index_valid(p, track) || value == NULL) return 0;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return 0;
    pos %= ticks;
    t = &p->tracks[track];
    for (i = 0; i < t->ctrl_count; i++) {
        if (t->ctrls[i].type != type || t->ctrls[i].num != num)
            continue;
        if (t->ctrls[i].start <= pos) found = i;
        else break;                     /* sorted by start */
    }
    if (found < 0) {
        /* Wrap: the state carried over the loop end. */
        for (i = t->ctrl_count - 1; i >= 0; i--) {
            if (t->ctrls[i].type == type && t->ctrls[i].num == num) {
                found = i;
                break;
            }
        }
    }
    if (found < 0) return 0;
    *value = t->ctrls[found].value;
    return 1;
}

int rt8_ctrl_add(rt8_pattern_t *p, int track, uint32_t tick,
                 uint8_t type, uint8_t num, uint16_t value)
{
    rt8_track_t *t;
    uint32_t ticks;
    int i, prev = -1;
    if (!track_index_valid(p, track)) return -1;
    if (type == RT8_CTRL_BEND) {
        num = 0;
        if (value > 16383) value = 16383;
    } else if (type == RT8_CTRL_CC) {
        if (num > 127) return -1;
        if (num == 7 || num == 120 || num == 123) return -1;
        if (value > 127) value = 127;
        if (num == RT8_CC_SUSTAIN)
            value = value >= 64 ? 127 : 0;
    } else return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;
    tick %= ticks;
    t = &p->tracks[track];
    /* Previous event of this controller at or before tick
     * (wrap-aware for the pedal state check). */
    for (i = 0; i < t->ctrl_count; i++) {
        if (t->ctrls[i].type != type || t->ctrls[i].num != num)
            continue;
        if (t->ctrls[i].start == tick) {
            t->ctrls[i].value = value;  /* same tick: latest wins */
            return 0;
        }
        if (t->ctrls[i].start < tick) prev = i;
    }
    if (type == RT8_CTRL_CC && num == RT8_CC_SUSTAIN) {
        uint16_t state = 0;
        int have = rt8_ctrl_state_at(p, track, tick, type, num,
                                     &state);
        /* Pedal is state: only changes are stored. The state just
         * before this tick (not counting an event at tick, handled
         * above) decides. */
        if (have && prev >= 0 && state == value) return 0;
        if (!have && value == 0) return 0;  /* up with no down */
    } else if (prev >= 0) {
        uint32_t gap = tick - t->ctrls[prev].start;
        int32_t diff = (int32_t)value - t->ctrls[prev].value;
        if (diff < 0) diff = -diff;
        int home = (type == RT8_CTRL_BEND
                    && value == RT8_BEND_CENTER) || value == 0;
        if (gap <= 6 && !home) {
            /* Thinning: fold into the previous event so a fast
             * wheel writes at most one event per 6 ticks
             * (a 64th note), keeping the latest value. */
            t->ctrls[prev].value = value;
            return 0;
        }
        if (!home && diff < (type == RT8_CTRL_BEND ? 32 : 2))
            return 0;                   /* too small to matter */
    }
    if (t->ctrl_count >= RT8_MAX_CTRL_PER_TRACK) return -1;
    {
        rt8_ctrl_t ev;
        uint16_t pos = 0;
        ev.start = tick;
        ev.value = value;
        ev.type = type;
        ev.num = num;
        while (pos < t->ctrl_count
               && !ctrl_before(&ev, &t->ctrls[pos])) pos++;
        if (pos < t->ctrl_count)
            memmove(&t->ctrls[pos + 1], &t->ctrls[pos],
                    (size_t)(t->ctrl_count - pos)
                        * sizeof(rt8_ctrl_t));
        t->ctrls[pos] = ev;
        t->ctrl_count++;
    }
    return 0;
}

int rt8_ctrl_clear(rt8_pattern_t *p, int track, int type, int num)
{
    rt8_track_t *t;
    uint16_t r, w = 0;
    int removed = 0;
    if (!track_index_valid(p, track)) return -1;
    t = &p->tracks[track];
    for (r = 0; r < t->ctrl_count; r++) {
        int match = num < 0
            || (t->ctrls[r].type == type && t->ctrls[r].num == num);
        if (match) removed++;
        else {
            if (w != r) t->ctrls[w] = t->ctrls[r];
            w++;
        }
    }
    t->ctrl_count = w;
    return removed;
}

void rt8_pattern_init(rt8_pattern_t *p)
{
    int i;
    if (p == NULL) return;
    memset(p, 0, sizeof(*p));
    p->bars = 4;
    p->beats_per_bar = 4;
    p->bpm_x10 = 1200;
    for (i = 0; i < RT8_TRACKS; i++) {
        p->tracks[i].channel = (uint8_t)i;
        p->tracks[i].bars = 0; /* follow song bars until set */
        p->tracks[i].volume = 100;
    }
    p->tracks[RT8_TRACKS - 1].channel = 9; /* track 8 = drums, ch 10 */
    p->tracks[0].armed = 1;
}

int rt8_track_add(rt8_track_t *t, uint32_t start, uint16_t dur,
                  uint8_t note, uint8_t vel)
{
    rt8_note_t n;
    uint16_t pos;

    if (t == NULL || !note_args_valid(dur, note, vel)) return -1;
    if (t->count >= RT8_MAX_NOTES_PER_TRACK) return -1;

    n.start = start;
    n.dur = dur;
    n.note = note;
    n.vel = vel;

    /* First slot that must come after the new note. */
    pos = 0;
    while (pos < t->count && !note_before(&n, &t->notes[pos])) pos++;

    if (pos < t->count) {
        memmove(&t->notes[pos + 1], &t->notes[pos],
                (size_t)(t->count - pos) * sizeof(rt8_note_t));
    }
    t->notes[pos] = n;
    t->count++;
    return 0;
}

int rt8_pattern_add_note(rt8_pattern_t *p, int track, uint32_t start,
                         uint16_t dur, uint8_t note, uint8_t vel)
{
    uint32_t ticks, remaining;

    if (!track_index_valid(p, track)) return -1;
    if (note > 127 || vel < 1 || vel > 127) return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;

    start %= ticks;
    if (dur == 0) dur = 1;
    remaining = ticks - start; /* >= 1 because start < ticks */
    if ((uint32_t)dur > remaining) dur = (uint16_t)remaining;

    return rt8_track_add(&p->tracks[track], start, dur, note, vel);
}

int rt8_track_erase_range(rt8_pattern_t *p, int track,
                          uint32_t from, uint32_t to)
{
    rt8_track_t *t;
    uint32_t ticks;
    uint16_t r, w;
    int removed = 0;
    int wrap;

    if (!track_index_valid(p, track)) return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;
    if (from == to) return 0;

    /* A forward range at least one whole pattern long erases all.
     * This also makes from=0, to=pattern_ticks mean "everything". */
    if (to > from && to - from >= ticks) {
        removed = p->tracks[track].count;
        p->tracks[track].count = 0;
        p->tracks[track].ctrl_count = 0;
        return removed;
    }

    from %= ticks;
    to %= ticks;
    if (from == to) return 0; /* differed only by whole loops */
    wrap = to < from;

    t = &p->tracks[track];
    w = 0;
    for (r = 0; r < t->count; r++) {
        uint32_t s = t->notes[r].start;
        int inside = wrap ? (s >= from || s < to)
                          : (s >= from && s < to);
        if (inside) {
            removed++;
        } else {
            if (w != r) t->notes[w] = t->notes[r];
            w++;
        }
    }
    t->count = w;
    /* Controllers in the erased range go too (replace mode). */
    {
        uint16_t cw = 0;
        for (r = 0; r < t->ctrl_count; r++) {
            uint32_t s = t->ctrls[r].start;
            int inside = wrap ? (s >= from || s < to)
                              : (s >= from && s < to);
            if (!inside) {
                if (cw != r) t->ctrls[cw] = t->ctrls[r];
                cw++;
            }
        }
        t->ctrl_count = cw;
    }
    return removed;
}

void rt8_track_clear(rt8_pattern_t *p, int track)
{
    if (!track_index_valid(p, track)) return;
    p->tracks[track].count = 0;
    p->tracks[track].ctrl_count = 0;
}

/* ---- note editing --------------------------------------------------- */

int rt8_note_find(const rt8_pattern_t *p, int track, uint32_t start,
                  uint8_t note)
{
    const rt8_track_t *t;
    uint16_t i;
    if (!track_index_valid(p, track) || note > 127) return -1;
    t = &p->tracks[track];
    for (i = 0; i < t->count; i++) {
        if (t->notes[i].start > start) break;   /* sorted */
        if (t->notes[i].start == start && t->notes[i].note == note)
            return (int)i;
    }
    return -1;
}

int rt8_note_delete(rt8_pattern_t *p, int track, int index)
{
    rt8_track_t *t;
    if (!track_index_valid(p, track)) return -1;
    t = &p->tracks[track];
    if (index < 0 || index >= t->count) return -1;
    if (index + 1 < t->count) {
        memmove(&t->notes[index], &t->notes[index + 1],
                (size_t)(t->count - index - 1) * sizeof(rt8_note_t));
    }
    t->count--;
    return 0;
}

int rt8_note_move(rt8_pattern_t *p, int track, int index,
                  uint32_t new_start, uint8_t new_note)
{
    rt8_track_t *t;
    rt8_note_t n;
    uint32_t ticks, remaining;
    if (!track_index_valid(p, track) || new_note > 127) return -1;
    t = &p->tracks[track];
    if (index < 0 || index >= t->count) return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;
    n = t->notes[index];
    new_start %= ticks;
    remaining = ticks - new_start;
    if ((uint32_t)n.dur > remaining) n.dur = (uint16_t)remaining;
    if (n.dur == 0) n.dur = 1;
    /* Remove, then sorted-insert; the insert cannot fail (the
     * track just got one slot emptier and args are validated). */
    (void)rt8_note_delete(p, track, index);
    if (rt8_track_add(t, new_start, n.dur, new_note, n.vel) != 0)
        return -1;              /* cannot happen; note is lost */
    return rt8_note_find(p, track, new_start, new_note);
}

int rt8_note_set(rt8_pattern_t *p, int track, int index,
                 uint16_t dur, uint8_t vel)
{
    rt8_track_t *t;
    uint32_t ticks, remaining;
    if (!track_index_valid(p, track) || vel < 1 || vel > 127)
        return -1;
    t = &p->tracks[track];
    if (index < 0 || index >= t->count) return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;
    if (dur == 0) dur = 1;
    remaining = ticks - (t->notes[index].start % ticks);
    if ((uint32_t)dur > remaining) dur = (uint16_t)remaining;
    t->notes[index].dur = dur;
    t->notes[index].vel = vel;
    return 0;
}

int rt8_note_toggle(rt8_pattern_t *p, int track, uint32_t start,
                    uint8_t note, uint16_t dur, uint8_t vel)
{
    uint32_t ticks;
    int idx;
    if (!track_index_valid(p, track) || note > 127) return -1;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return -1;
    start %= ticks;
    idx = rt8_note_find(p, track, start, note);
    if (idx >= 0) {
        (void)rt8_note_delete(p, track, idx);
        return 0;
    }
    return rt8_pattern_add_note(p, track, start, dur, note, vel) == 0
               ? 1 : -1;
}

/* ---- quantize ------------------------------------------------------- */

int rt8_quantize_grid_ticks(int grid)
{
    switch (grid) {
    case RT8_Q_4:   return RT8_PPQN;      /* 96 */
    case RT8_Q_8:   return RT8_PPQN / 2;  /* 48 */
    case RT8_Q_16:  return RT8_PPQN / 4;  /* 24 */
    case RT8_Q_32:  return RT8_PPQN / 8;  /* 12 */
    case RT8_Q_8T:  return 32;            /* 3 per quarter */
    case RT8_Q_16T: return 16;            /* 6 per quarter */
    case RT8_Q_OFF:
    default:        return 0;
    }
}

void rt8_quantize_track(rt8_pattern_t *p, int track, int grid,
                        int strength_pct)
{
    rt8_track_t *t;
    uint32_t ticks;
    int g;
    uint16_t i, w;

    if (!track_index_valid(p, track)) return;
    g = rt8_quantize_grid_ticks(grid);
    if (g == 0) return;
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return;
    if (strength_pct < 0) strength_pct = 0;
    if (strength_pct > 100) strength_pct = 100;
    if (strength_pct == 0) return;

    t = &p->tracks[track];
    for (i = 0; i < t->count; i++) {
        uint32_t start = t->notes[i].start % ticks;
        uint32_t rem = start % (uint32_t)g;
        int32_t delta, moved_delta;
        int32_t moved;

        if (rem == 0) {
            t->notes[i].start = start;
            continue;
        }
        /* Nearest grid line; exactly halfway rounds to the later
         * line. delta may take start up to exactly ticks, which
         * wraps to 0 below. All grids divide the pattern length
         * (beats are 3/4/6, each *96 divisible by every grid). */
        delta = (rem * 2u < (uint32_t)g) ? -(int32_t)rem
                                         : (int32_t)((uint32_t)g - rem);
        /* strength fraction of delta, rounded to nearest tick */
        moved_delta = delta * strength_pct;
        moved_delta = (moved_delta >= 0) ? (moved_delta + 50) / 100
                                         : (moved_delta - 50) / 100;
        moved = (int32_t)start + moved_delta;
        if (moved >= (int32_t)ticks) moved -= (int32_t)ticks;
        if (moved < 0) moved += (int32_t)ticks;
        t->notes[i].start = (uint32_t)moved;
    }

    sort_track(t);

    /* The sustain pedal quantizes with the notes (a pedal change
     * played a hair early for the downbeat should land with the
     * chord); bend/mod streams are continuous and stay put.
     * Afterwards collapse pedal repeats the move created, so the
     * stored sequence still alternates down/up. */
    {
        uint16_t cw = 0;
        int last_pedal = -1;
        for (i = 0; i < t->ctrl_count; i++) {
            rt8_ctrl_t *e = &t->ctrls[i];
            if (e->type == RT8_CTRL_CC && e->num == RT8_CC_SUSTAIN) {
                uint32_t start = e->start % ticks;
                uint32_t rem = start % (uint32_t)g;
                if (rem) {
                    int32_t delta = (rem * 2u < (uint32_t)g)
                        ? -(int32_t)rem
                        : (int32_t)((uint32_t)g - rem);
                    int32_t moved_delta = delta * strength_pct;
                    int32_t moved;
                    moved_delta = moved_delta >= 0
                        ? (moved_delta + 50) / 100
                        : (moved_delta - 50) / 100;
                    moved = (int32_t)start + moved_delta;
                    if (moved >= (int32_t)ticks)
                        moved -= (int32_t)ticks;
                    if (moved < 0) moved += (int32_t)ticks;
                    e->start = (uint32_t)moved;
                } else e->start = start;
            }
        }
        sort_ctrls(t);
        for (i = 0; i < t->ctrl_count; i++) {
            rt8_ctrl_t e = t->ctrls[i];
            if (e.type == RT8_CTRL_CC && e.num == RT8_CC_SUSTAIN) {
                if ((int)e.value == last_pedal) continue;
                last_pedal = e.value;
            }
            if (cw != i) t->ctrls[cw] = e;
            cw++;
        }
        t->ctrl_count = cw;
    }

    /* Merge exact duplicates (same start and note), keeping the
     * longest duration and highest velocity. */
    w = 0;
    for (i = 0; i < t->count; i++) {
        if (w > 0 && t->notes[i].start == t->notes[w - 1].start &&
            t->notes[i].note == t->notes[w - 1].note) {
            if (t->notes[i].dur > t->notes[w - 1].dur)
                t->notes[w - 1].dur = t->notes[i].dur;
            if (t->notes[i].vel > t->notes[w - 1].vel)
                t->notes[w - 1].vel = t->notes[i].vel;
        } else {
            if (w != i) t->notes[w] = t->notes[i];
            w++;
        }
    }
    t->count = w;
}

void rt8_quantize_all(rt8_pattern_t *p, int grid, int strength_pct)
{
    int i;
    if (p == NULL) return;
    for (i = 0; i < RT8_TRACKS; i++) {
        rt8_quantize_track(p, i, grid, strength_pct);
    }
}

/* ---- undo ----------------------------------------------------------- */

void rt8_undo_snapshot(rt8_undo_t *u, const rt8_pattern_t *p)
{
    if (u == NULL || p == NULL) return;
    memcpy(&u->pattern, p, sizeof(u->pattern));
    u->valid = 1;
}

int rt8_undo_restore(rt8_undo_t *u, rt8_pattern_t *p)
{
    uint8_t *a, *b;
    size_t off;

    if (u == NULL || p == NULL || !u->valid) return -1;

    /* Swap in small chunks: a whole-pattern temporary would be
     * ~32 KB of stack, which a small MCU does not have. Swapping
     * (instead of copying) is what makes a second restore a redo. */
    a = (uint8_t *)&u->pattern;
    b = (uint8_t *)p;
    for (off = 0; off < sizeof(rt8_pattern_t); off += 64) {
        uint8_t tmp[64];
        size_t n = sizeof(rt8_pattern_t) - off;
        if (n > sizeof(tmp)) n = sizeof(tmp);
        memcpy(tmp, a + off, n);
        memcpy(a + off, b + off, n);
        memcpy(b + off, tmp, n);
    }
    return 0;
}

/* ---- recording ------------------------------------------------------ */

void rt8_rec_init(rt8_rec_t *r)
{
    if (r == NULL) return;
    memset(r, 0, sizeof(*r));
}

void rt8_rec_note_on(rt8_rec_t *r, uint8_t note, uint8_t vel,
                     uint32_t tick)
{
    if (r == NULL || note > 127 || vel < 1 || vel > 127) return;
    r->on_tick[note] = tick; /* retrigger restarts the held note */
    r->on_vel[note] = vel;
    r->active[note] = 1;
}

int rt8_rec_set_vel(rt8_rec_t *r, uint8_t note, uint8_t vel)
{
    if (r == NULL || note > 127 || vel < 1 || vel > 127
        || !r->active[note])
        return 0;
    r->on_vel[note] = vel;
    return 1;
}

int rt8_rec_note_off(rt8_rec_t *r, rt8_pattern_t *p, int track,
                     uint8_t note, uint32_t tick)
{
    uint32_t ticks, start, dur;
    uint8_t vel;

    if (r == NULL || note > 127 || !r->active[note]) return 0;
    if (!track_index_valid(p, track)) return 0; /* keep held state */
    ticks = rt8_track_ticks(p, track);
    if (ticks == 0) return 0;                   /* keep held state */

    vel = r->on_vel[note];
    start = r->on_tick[note] % ticks;
    if (tick >= r->on_tick[note]) {
        dur = tick - r->on_tick[note];
    } else {
        /* Pattern-relative ticks that wrapped past the loop end. */
        dur = tick + ticks - (r->on_tick[note] % ticks);
    }
    r->active[note] = 0;

    if (dur < RT8_MIN_DUR_TICKS) dur = RT8_MIN_DUR_TICKS;
    if (dur > ticks) dur = ticks; /* held over a loop or more */
    /* dur is stored u16: a note held over a whole 128-bar 6/8
     * loop (73,728 ticks) must saturate, never wrap. */
    if (dur > 65535u) dur = 65535u;
    /* rt8_pattern_add_note clamps dur at the loop end. */
    return rt8_pattern_add_note(p, track, start, (uint16_t)dur,
                                note, vel) == 0
               ? 1
               : 0;
}

void rt8_rec_flush(rt8_rec_t *r, rt8_pattern_t *p, int track,
                   uint32_t tick)
{
    int note;
    if (r == NULL || !track_index_valid(p, track)) return;
    for (note = 0; note < 128; note++) {
        if (r->active[note]) {
            (void)rt8_rec_note_off(r, p, track, (uint8_t)note, tick);
        }
    }
}

/* ---- clock math ----------------------------------------------------- */

uint32_t rt8_us_per_tick(uint16_t bpm_x10)
{
    uint64_t denom;
    if (bpm_x10 == 0) return 0;
    /* 60e6 us/min / ((bpm_x10/10) * 96) = 600e6 / (bpm_x10 * 96) */
    denom = (uint64_t)bpm_x10 * (uint64_t)RT8_PPQN;
    return (uint32_t)((600000000ull + denom / 2) / denom);
}

uint32_t rt8_ext_bpm_x10(uint32_t us_per_clock24)
{
    uint32_t bpm_x10;
    if (us_per_clock24 == 0) return 0;
    /* bpm_x10 = 600e6 / (us * 24) = 25e6 / us */
    bpm_x10 = (25000000u + us_per_clock24 / 2) / us_per_clock24;
    if (bpm_x10 < 200 || bpm_x10 > 3000) return 0; /* 20..300 BPM */
    return bpm_x10;
}

/* ---- CRC32 + serialization ------------------------------------------ */

uint32_t rt8_crc32(const uint8_t *buf, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    int bit;

    if (buf == NULL) return 0;
    /* Bitwise, no 1 KB table: serialization is infrequent and
     * even a full 32 KB pattern is only ~260k iterations. */
    for (i = 0; i < len; i++) {
        crc ^= buf[i];
        for (bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static void put_u16le(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t get_u16le(const uint8_t *src)
{
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

static uint32_t get_u32le(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static int pattern_serializable(const rt8_pattern_t *p, uint32_t ticks)
{
    int i;
    (void)ticks;
    if (p->bars < 1 || p->bars > RT8_MAX_BARS) return 0;
    if (p->beats_per_bar != 3 && p->beats_per_bar != 4 &&
        p->beats_per_bar != 6)
        return 0;
    if (p->bpm_x10 < 100 || p->bpm_x10 > 4000) return 0;
    for (i = 0; i < RT8_TRACKS; i++) {
        const rt8_track_t *t = &p->tracks[i];
        uint32_t tticks = rt8_track_ticks(p, i);
        uint16_t j;
        if (t->channel > 15) return 0;
        if (t->bars > RT8_MAX_BARS) return 0;
        if (t->volume > 127) return 0;
        if (t->count > RT8_MAX_NOTES_PER_TRACK) return 0;
        if (t->ctrl_count > RT8_MAX_CTRL_PER_TRACK) return 0;
        for (j = 0; j < t->count; j++) {
            const rt8_note_t *n = &t->notes[j];
            if (n->start >= tticks) return 0;
            if (!note_args_valid(n->dur, n->note, n->vel)) return 0;
            if (j > 0 && n->start < t->notes[j - 1].start) return 0;
        }
        for (j = 0; j < t->ctrl_count; j++) {
            const rt8_ctrl_t *e = &t->ctrls[j];
            if (e->start >= tticks) return 0;
            if (e->type == RT8_CTRL_BEND) {
                if (e->value > 16383) return 0;
            } else if (e->type == RT8_CTRL_CC) {
                if (e->num > 127 || e->value > 127) return 0;
            } else return 0;
            if (j > 0 && e->start < t->ctrls[j - 1].start) return 0;
        }
    }
    return 1;
}

uint32_t rt8_serialize(const rt8_pattern_t *p, uint8_t *buf,
                       uint32_t cap)
{
    uint32_t ticks, needed, pos;
    int i;

    if (p == NULL || buf == NULL) return 0;
    ticks = rt8_pattern_ticks(p);
    if (ticks == 0 || !pattern_serializable(p, ticks)) return 0;

    needed = 16u + 4u; /* header + CRC trailer */
    for (i = 0; i < RT8_TRACKS; i++) {
        needed += 8u + (uint32_t)p->tracks[i].count * 8u
            + (uint32_t)p->tracks[i].ctrl_count * 8u;
    }
    if (cap < needed) return 0;

    buf[0] = 'R'; buf[1] = 'T'; buf[2] = '8'; buf[3] = 'P';
    buf[4] = RT8_SERIAL_VERSION;
    buf[5] = p->bars;
    buf[6] = p->beats_per_bar;
    buf[7] = 0;
    put_u16le(buf + 8, p->bpm_x10);
    buf[10] = RT8_TRACKS;
    buf[11] = 0;
    put_u32le(buf + 12, needed);

    pos = 16;
    for (i = 0; i < RT8_TRACKS; i++) {
        const rt8_track_t *t = &p->tracks[i];
        uint16_t j;
        buf[pos++] = t->channel;
        buf[pos++] = (uint8_t)((t->muted ? 1u : 0u) |
                               (t->solo ? 2u : 0u) |
                               (t->armed ? 4u : 0u));
        put_u16le(buf + pos, t->count);
        pos += 2;
        buf[pos++] = t->bars;   /* 0 = follow song bars */
        buf[pos++] = t->volume;
        put_u16le(buf + pos, t->ctrl_count);
        pos += 2;
        for (j = 0; j < t->count; j++) {
            put_u32le(buf + pos, t->notes[j].start);
            put_u16le(buf + pos + 4, t->notes[j].dur);
            buf[pos + 6] = t->notes[j].note;
            buf[pos + 7] = t->notes[j].vel;
            pos += 8;
        }
        for (j = 0; j < t->ctrl_count; j++) {
            put_u32le(buf + pos, t->ctrls[j].start);
            put_u16le(buf + pos + 4, t->ctrls[j].value);
            buf[pos + 6] = t->ctrls[j].type;
            buf[pos + 7] = t->ctrls[j].num;
            pos += 8;
        }
    }
    put_u32le(buf + pos, rt8_crc32(buf, pos));
    pos += 4;
    return pos; /* == needed */
}

int rt8_deserialize(rt8_pattern_t *p, const uint8_t *buf, uint32_t len)
{
    uint32_t ticks, pos, end;
    int i;

    if (p == NULL || buf == NULL) return -1;
    /* Smallest valid file: header + 8 empty tracks + CRC. */
    if (len < 16u + (uint32_t)RT8_TRACKS * 4u + 4u) return -1;
    {
        int v2 = buf[4] == 2;
        (void)v2;
    }
    if (buf[0] != 'R' || buf[1] != 'T' || buf[2] != '8' ||
        buf[3] != 'P')
        return -1;
    if (buf[4] != 1 && buf[4] != RT8_SERIAL_VERSION) return -1;
    if (buf[5] < 1 || buf[5] > RT8_MAX_BARS) return -1;      /* bars */
    if (buf[6] != 3 && buf[6] != 4 && buf[6] != 6) return -1;
    if (buf[7] != 0 || buf[11] != 0) return -1;             /* reserved */
    if (get_u16le(buf + 8) < 100 || get_u16le(buf + 8) > 4000)
        return -1;                                          /* bpm_x10 */
    if (buf[10] != RT8_TRACKS) return -1;
    if (get_u32le(buf + 12) != len) return -1;              /* total len */
    if (get_u32le(buf + len - 4) != rt8_crc32(buf, len - 4))
        return -1;

    ticks = (uint32_t)buf[5] * (uint32_t)buf[6] * (uint32_t)RT8_PPQN;
    end = len - 4; /* payload ends where the CRC begins */

    /* Pass 1: validate everything without touching *p, so a bad
     * buffer can never destroy the pattern currently loaded. */
    pos = 16;
    for (i = 0; i < RT8_TRACKS; i++) {
        uint16_t count, ccount = 0, j;
        uint32_t prev_start = 0, tticks = ticks;
        if (pos + 4u > end) return -1;
        if (buf[pos] > 15) return -1;              /* channel */
        if (buf[pos + 1] & ~7u) return -1;         /* flag bits */
        count = get_u16le(buf + pos + 2);
        if (count > RT8_MAX_NOTES_PER_TRACK) return -1;
        pos += 4;
        if (buf[4] == 2) {
            if (pos + 4u > end) return -1;
            if (buf[pos] > RT8_MAX_BARS) return -1; /* 0=follow */
            if (buf[pos + 1] > 127) return -1;     /* volume */
            ccount = get_u16le(buf + pos + 2);
            if (ccount > RT8_MAX_CTRL_PER_TRACK) return -1;
            tticks = (uint32_t)(buf[pos] ? buf[pos] : buf[5])
                * buf[6] * RT8_PPQN;
            pos += 4;
        }
        if (pos + ((uint32_t)count + ccount) * 8u > end) return -1;
        for (j = 0; j < count; j++) {
            uint32_t start = get_u32le(buf + pos);
            uint16_t dur = get_u16le(buf + pos + 4);
            if (start >= tticks) return -1;
            if (!note_args_valid(dur, buf[pos + 6], buf[pos + 7]))
                return -1;
            if (j > 0 && start < prev_start) return -1;
            prev_start = start;
            pos += 8;
        }
        prev_start = 0;
        for (j = 0; j < ccount; j++) {
            uint32_t start = get_u32le(buf + pos);
            uint16_t value = get_u16le(buf + pos + 4);
            if (start >= tticks) return -1;
            if (buf[pos + 6] == RT8_CTRL_BEND) {
                if (value > 16383) return -1;
            } else if (buf[pos + 6] == RT8_CTRL_CC) {
                if (buf[pos + 7] > 127 || value > 127) return -1;
            } else return -1;
            if (j > 0 && start < prev_start) return -1;
            prev_start = start;
            pos += 8;
        }
    }
    if (pos != end) return -1; /* trailing junk */

    /* Pass 2: it is valid; now write it out. */
    memset(p, 0, sizeof(*p));
    p->bars = buf[5];
    p->beats_per_bar = buf[6];
    p->bpm_x10 = get_u16le(buf + 8);
    pos = 16;
    for (i = 0; i < RT8_TRACKS; i++) {
        rt8_track_t *t = &p->tracks[i];
        uint16_t j;
        t->channel = buf[pos];
        t->muted = (uint8_t)(buf[pos + 1] & 1u);
        t->solo = (uint8_t)((buf[pos + 1] >> 1) & 1u);
        t->armed = (uint8_t)((buf[pos + 1] >> 2) & 1u);
        t->count = get_u16le(buf + pos + 2);
        pos += 4;
        t->bars = buf[5];       /* v1: every track = song bars */
        t->volume = 100;
        t->ctrl_count = 0;
        if (buf[4] == 2) {
            t->bars = buf[pos];
            t->volume = buf[pos + 1];
            t->ctrl_count = get_u16le(buf + pos + 2);
            pos += 4;
        }
        for (j = 0; j < t->count; j++) {
            t->notes[j].start = get_u32le(buf + pos);
            t->notes[j].dur = get_u16le(buf + pos + 4);
            t->notes[j].note = buf[pos + 6];
            t->notes[j].vel = buf[pos + 7];
            pos += 8;
        }
        for (j = 0; j < t->ctrl_count; j++) {
            t->ctrls[j].start = get_u32le(buf + pos);
            t->ctrls[j].value = get_u16le(buf + pos + 4);
            t->ctrls[j].type = buf[pos + 6];
            t->ctrls[j].num = buf[pos + 7];
            pos += 8;
        }
        sort_track(t); /* normalize same-start note order */
        sort_ctrls(t);
    }
    return 0;
}
