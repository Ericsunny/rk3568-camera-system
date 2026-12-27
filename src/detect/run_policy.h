#pragma once
#include "inference_options.h"
#include "sampling.h"
#include <string.h>

struct side_plan {
    struct inference_options inference;
    int observe;
};

static inline const char *backend_name(enum output_backend v)
{
    return v==OUTPUT_SDK ? "sdk" : v==OUTPUT_NC8 ? "nc8" : "invalid";
}
static inline const char *mean_name(enum rgb_mode v)
{
    return v==RGB_FULL ? "full" : v==RGB_SAMPLED ? "sampled" : "invalid";
}
static inline int parse_backend(const char *s, enum output_backend *v)
{
    if (!strcmp(s,"sdk")) *v=OUTPUT_SDK;
    else if (!strcmp(s,"nc8")) *v=OUTPUT_NC8;
    else return 0;
    return 1;
}
static inline int parse_mean(const char *s, enum rgb_mode *v)
{
    if (!strcmp(s,"full")) *v=RGB_FULL;
    else if (!strcmp(s,"sampled")) *v=RGB_SAMPLED;
    else return 0;
    return 1;
}

/* The launcher still locks entrance30 to latest15. Experimental variants
 * can only produce observations on the existing shared single-slot worker. */
static inline int side_plan_allowed(const struct side_plan *p, enum side_mode mode,
                                    int selfpath, int contiguous)
{
    if (!inference_valid(p->inference)) return 0;
    if (!p->observe) return inference_default(p->inference);
    return selfpath && contiguous && (mode==SIDE_HALF || mode==SIDE_LATEST);
}
