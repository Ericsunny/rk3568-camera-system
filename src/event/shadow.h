#pragma once
#include "policy.h"

/* A counterfactual confirmation count only. Never publishes a trigger or
 * writes to the live event policy. Feed matched results in source order. */
struct shadow_events {
    uint64_t selected, confirmations, last_ns;
    uint32_t epoch, generation, last_seq, parity;
    int fixed, streak;
};

static inline void shadow_break(struct shadow_events *s)
{
    s->last_ns=0;
    s->streak=0;
}

static inline void shadow_accept(struct shadow_events *s, uint32_t epoch,
        uint32_t generation, uint32_t seq, uint64_t stamp, int hit,
        int threshold, uint64_t max_gap)
{
    if (!s->fixed || s->epoch!=epoch || s->generation!=generation) {
        shadow_break(s);
        s->fixed=1;
        s->epoch=epoch;
        s->generation=generation;
        s->parity=seq&1u;
    }
    if ((seq&1u)!=s->parity) return;
    if (!s->last_ns || seq-s->last_seq!=2 || stamp<=s->last_ns ||
        stamp-s->last_ns>max_gap) shadow_break(s);
    s->last_ns=stamp;
    s->last_seq=seq;
    ++s->selected;
    const int before=s->streak;
    s->streak=event_streak(before,hit);
    if (before<threshold && s->streak>=threshold) ++s->confirmations;
}
