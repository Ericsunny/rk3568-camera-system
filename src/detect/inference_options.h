#pragma once
#include <stdint.h>

/* Value types only. A zero-initialized session is the deployed SDK path. */
enum output_backend { OUTPUT_SDK, OUTPUT_NC8 };
enum rgb_mode { RGB_FULL, RGB_SAMPLED };
struct inference_options {
    enum output_backend backend;
    enum rgb_mode mean;
};
static inline int inference_valid(struct inference_options opt)
{
    return (opt.backend==OUTPUT_SDK || opt.backend==OUTPUT_NC8) &&
           (opt.mean==RGB_FULL || opt.mean==RGB_SAMPLED);
}
static inline int inference_default(struct inference_options opt)
{
    return opt.backend==OUTPUT_SDK && opt.mean==RGB_FULL;
}

/* Diagnostic cadence is per worker job, never a source-frame filter. */
static inline int rgb_due(enum rgb_mode mode, uint64_t job)
{
    return job && (mode==RGB_FULL || (mode==RGB_SAMPLED && (job<=3 || job%15==0)));
}
