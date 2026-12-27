#include "rga_preprocess.hpp"
#include <cstddef>
#include <rga/im2d.h>
#include <rga/rga.h>
#include <climits>
#include <cstdio>
#include <cstring>

namespace camera {
bool fit_nv12(Nv12View src, Letterbox& box)
{
    if ((!src.pixels && src.fd<0) || !src.width || !src.height ||
        src.stride<src.width || src.stride>INT_MAX || src.height>INT_MAX ||
        (src.width&1) || (src.height&1)) return false;
    const auto longest=src.width>src.height ? src.width : src.height;
    box.width=static_cast<int>(static_cast<unsigned long long>(src.width)*side/longest)&~1;
    box.height=static_cast<int>(static_cast<unsigned long long>(src.height)*side/longest)&~1;
    return box.width>=2 && box.height>=2;
}

static void pad_rgb(unsigned char *rgb, int tw, int th, int rw, int rh)
{
	int x = (tw - rw) / 2, y = (th - rh) / 2, row;
	size_t stride = (size_t)tw * 3;

	for (row = rh - 1; row >= 0; row--) {
		unsigned char *dst = rgb + (size_t)(row + y) * stride;
		memmove(dst + x * 3, rgb + (size_t)row * stride, (size_t)rw * 3);
		memset(dst, 114, (size_t)x * 3);
		memset(dst + (x + rw) * 3, 114, (size_t)(tw - x - rw) * 3);
	}
	memset(rgb, 114, (size_t)y * stride);
	memset(rgb + (size_t)(y + rh) * stride, 114, (size_t)(th - y - rh) * stride);
}

int rga_scale(Nv12View input, Letterbox box, RgbView output)
{
    const int rw=box.width,rh=box.height;
    Letterbox expected{};
    if (!output.pixels || output.bytes<rgb_size || !fit_nv12(input,expected) ||
        rw!=expected.width || rh!=expected.height) return -1;
    auto src=input.fd>=0
        ? wrapbuffer_fd_t(input.fd,input.width,input.height,input.stride,input.height,RK_FORMAT_YCbCr_420_SP)
        : wrapbuffer_virtualaddr_t(const_cast<void*>(input.pixels),input.width,input.height,
                                   input.stride,input.height,RK_FORMAT_YCbCr_420_SP);
    IM_STATUS status;
    if (output.fd>=0) {
        auto dst=wrapbuffer_fd_t(output.fd,side,side,side,side,RK_FORMAT_RGB_888);
        im_rect rect{};
        rect.x=(side-rw)/2; rect.y=(side-rh)/2;
        rect.width=rw; rect.height=rh;
        status=improcess(src,dst,{}, {},rect,{},IM_SYNC);
    } else {
        auto dst=wrapbuffer_virtualaddr_t(output.pixels,rw,rh,side,side,RK_FORMAT_RGB_888);
        status=imresize_t(src,dst,0,0,0,1);
    }
    if (status!=IM_STATUS_SUCCESS) {
        std::fprintf(stderr,"RGA failed: %s\n",imStrError_t(status));
        return -1;
    }
    if (output.fd<0) pad_rgb(output.pixels,side,side,rw,rh);
    return 0;
}
} // namespace camera
