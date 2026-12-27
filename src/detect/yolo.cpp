#include "yolo_decode.hpp"
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace {
struct NchwReader {
    using View=yolo_plane;
    bool contiguous;
    int8_t maxima[80*80];
    uint8_t winners[80*80];

    explicit NchwReader(bool fast) : contiguous(fast) {}
    static bool fits(const View& a,camera::HeadShape shape) { return a.bytes>=shape.bytes(); }
    static int bin(const View& a,unsigned channel,unsigned idx) {
        return a.data[channel*a.width*a.height+idx];
    }
    void scan(const View& cls) {
        if (!contiguous) return;
        const unsigned cells=cls.width*cls.height;
        std::memcpy(maxima,cls.data,cells);
        std::memset(winners,0,cells);
        for (unsigned c=1;c<cls.channels;++c) {
            const int8_t *plane=cls.data+c*cells;
            unsigned i=0;
#if defined(__aarch64__) && defined(__ARM_NEON)
            const auto label=vdupq_n_u8(static_cast<uint8_t>(c));
            for (;i+16<=cells;i+=16) {
                const auto value=vld1q_s8(plane+i);
                const auto prior=vld1q_s8(maxima+i);
                const auto winner=vld1q_u8(winners+i);
                const auto changed=vcgtq_s8(value,prior);
                vst1q_s8(maxima+i,vmaxq_s8(value,prior));
                vst1q_u8(winners+i,vbslq_u8(changed,label,winner));
            }
#endif
            for (;i<cells;++i) {
                if (plane[i]>maxima[i]) {
                    maxima[i]=plane[i];
                    winners[i]=static_cast<uint8_t>(c);
                }
            }
        }
    }
    camera::yolo::Best best(const View& cls,unsigned idx,float) const {
        if (contiguous) return {(maxima[idx]-cls.zp)*cls.scale,winners[idx]};
        camera::yolo::Best winner{0,-1};
        for (unsigned c=0;c<cls.channels;++c) {
            const float value=(bin(cls,c,idx)-cls.zp)*cls.scale;
            if (value>winner.score) winner={value,static_cast<int>(c)};
        }
        return winner;
    }
};
} // namespace

int yolo_decode(const yolo_plane *heads,unsigned count,int contiguous,float threshold,
                yolo_box *boxes,int capacity,float *peak)
{
    NchwReader reader(contiguous!=0);
    return camera::yolo::decode(reader,heads,count,threshold,boxes,capacity,peak);
}
