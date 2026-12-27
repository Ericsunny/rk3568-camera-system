#pragma once

namespace camera {
constexpr int side = 640;
constexpr unsigned rgb_size = side * side * 3;

// Borrowed for one synchronous RGA operation. The caller owns the memory,
// padding for DMA-BUF destinations and any necessary cache transitions.
struct Nv12View {
    const void *pixels;
    unsigned width, height, stride;
    int fd;
};
struct RgbView {
    unsigned char *pixels;
    unsigned bytes;
    int fd;
};
struct Letterbox { int width, height; };

bool fit_nv12(Nv12View src, Letterbox& box);
int rga_scale(Nv12View src, Letterbox box, RgbView dst);
} // namespace camera
