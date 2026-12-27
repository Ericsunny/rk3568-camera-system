#pragma once
#include <stdint.h>

/* The recorder owns this history, even when no supervisor is connected.
 * A stream boundary is observable, its missing-frame count is not. */
struct gap_frame {
    uint32_t epoch, seq;
    uint64_t stamp_ns; /* zero if the driver supplied no monotonic stamp */
};
struct gap_totals {
    uint64_t events, missing, duplicate, backward, reopen;
    uint64_t isp, link, conflict, unknown, incomplete;
};
struct gap_tracker {
    struct gap_frame last;
    struct gap_totals count;
    int started;
};
enum gap_change { GAP_NONE, GAP_FORWARD, GAP_DUPLICATE, GAP_BACKWARD, GAP_REOPEN };
struct gap_event {
    enum gap_change change;
    struct gap_frame before, after;
    uint32_t missing;
};

/* Unsigned serial arithmetic. Exactly half the space has no forward order.
 * Every forward jump starts as unknown until separate evidence is available. */
static inline struct gap_event gap_track(struct gap_tracker *s, struct gap_frame f)
{
    struct gap_event e={GAP_NONE,s->last,f,0};
    s->last=f;
    if (!s->started) {
        s->started=1;
    } else if (e.before.epoch!=f.epoch) {
        e.change=GAP_REOPEN;
        ++s->count.reopen;
    } else {
        uint32_t delta=f.seq-e.before.seq;
        if (delta==1) return e;
        ++s->count.events;
        if (!delta) {
            e.change=GAP_DUPLICATE;
            ++s->count.duplicate;
        } else if (delta>UINT32_MAX/2) {
            e.change=GAP_BACKWARD;
            ++s->count.backward;
        } else {
            e.change=GAP_FORWARD;
            e.missing=delta-1;
            s->count.missing+=e.missing;
            ++s->count.unknown;
        }
    }
    return e;
}
