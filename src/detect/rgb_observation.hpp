#pragma once
#include "detection.h"
#include "inference_options.h"
#include "rga_preprocess.hpp"
#include <cstdio>

namespace camera {
// Called only between session-owned cache syncs. A skipped diagnostic
// cannot skip binding, cache maintenance, model execution or self-check.
inline void observe_rgb(const unsigned char *rgb,rgb_mode mode,uint64_t job,
                        bool selfcheck,ep_detection& value)
{
    value.mean=RGB_ABSENT;
    if (rgb_due(mode,job)) {
        unsigned long sum=0;
        for (size_t i=0;i<rgb_size;i+=64) sum+=rgb[i];
        value.mean=static_cast<double>(sum)/(rgb_size/64);
    }
    if (selfcheck) value.input_hash=ep_hash(UINT64_C(1469598103934665603),rgb,rgb_size);
    if (job<=3)
        std::fprintf(stderr,"[npu] in: sz=%u mean=%.1f rgb0=%u/%u/%u type=UINT8 pass_through=0\n",
                     rgb_size,value.mean,rgb[0],rgb[1],rgb[2]);
}
} // namespace camera
