#pragma once
#include <stdint.h>

/* A rate window starts and ends on an acceptance, not on a main frame.
 * Count every accepted packet even if an entire batch shares a timestamp.
 * Silence remains visible via the existing freshness/worker health checks. */
struct result_clock {
    uint32_t epoch, generation;
    uint64_t start_count, start_ns, last_count, last_ns;
};
struct result_rate { uint64_t count, span_ns; };

static inline int rate_update(struct result_clock *w, uint32_t epoch, uint32_t generation,
        uint64_t count, uint64_t valid_ns, uint64_t interval_ns, struct result_rate *out)
{
    if (!epoch || !generation || !count || !valid_ns) {
        w->last_ns=0;
        return 0;
    }
    if (!w->last_ns || w->epoch!=epoch || w->generation!=generation ||
        count<w->last_count || valid_ns<w->last_ns) {
        w->epoch=epoch;
        w->generation=generation;
        w->start_count=w->last_count=count;
        w->start_ns=w->last_ns=valid_ns;
        return 0;
    }
    if (count==w->last_count) return 0;
    w->last_count=count;
    w->last_ns=valid_ns;
    if (valid_ns==w->start_ns || valid_ns-w->start_ns<interval_ns) return 0;
    out->count=count-w->start_count;
    out->span_ns=valid_ns-w->start_ns;
    w->start_count=count;
    w->start_ns=valid_ns;
    return 1;
}
