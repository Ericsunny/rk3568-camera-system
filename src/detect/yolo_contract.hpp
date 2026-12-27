#pragma once
#include "yolo.h"
#include <cmath>

namespace camera {
// Model order: DFL, classes and score sum, repeated on three grids.
struct HeadShape {
    unsigned channels, grid;
    constexpr unsigned bytes() const { return channels*grid*grid; }
};
constexpr HeadShape yolo_shape(unsigned i)
{
    return {i%3==0 ? 64u : i%3==1 ? 80u : 1u,80u>>(i/3)};
}

inline bool affine_int8(int zp,float scale)
{
    return zp>=-128 && zp<=127 && std::isfinite(scale) && scale>0;
}
} // namespace camera
