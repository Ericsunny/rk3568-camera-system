#pragma once
#include "../detect/detection.h"

/* Statistics never own a frame or a confirmation. Input means outside
 * the physical byte range (including the absent sentinel) have no weight. */
struct detection_stats {
    unsigned frames, hits, samples;
    double peak, sum;
};
static inline int rgb_present(const struct ep_detection *d)
{
    return d->mean>=0 && d->mean<=255;
}
static inline void detection_count(struct detection_stats *s, const struct ep_detection *d)
{
    ++s->frames;
    if (d->hit) ++s->hits;
    if (d->maxscore>s->peak) s->peak=d->maxscore;
    if (rgb_present(d)) {
        ++s->samples;
        s->sum+=d->mean;
    }
}
static inline int rgb_average(const struct detection_stats *s, double *out)
{
    if (!s->samples) return 0;
    *out=s->sum/s->samples;
    return 1;
}
