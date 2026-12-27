#pragma once
#include "yolo_decode.hpp"
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace camera::yolo {
// Each validated C1 group stores a tight grid of eight-byte
// cells. Logical channels exclude the extra lanes and any padded groups.
struct Nc8View {
    const int8_t* data;
    unsigned bytes, channels, height, width;
    int zp;
    float scale;
    unsigned groups, lanes, row_stride, height_stride;
};

struct Nc8Reader {
    using View=Nc8View;
    int8_t maxima[80*80];

    static bool fits(const View& a,HeadShape shape) {
        return a.lanes==8 && a.groups>=(shape.channels+7)/8 && a.groups<=16 &&
               (!a.row_stride || a.row_stride==shape.grid) &&
               (!a.height_stride || a.height_stride==shape.grid) &&
               a.bytes>=a.groups*shape.grid*shape.grid*8;
    }
    static int bin(const View& a,unsigned channel,unsigned idx) {
        return a.data[((channel/8)*a.height*a.width+idx)*8+channel%8];
    }
    void scan(const View& cls) {
        const unsigned cells=cls.width*cls.height;
        unsigned i=0;
#if defined(__aarch64__) && defined(__ARM_NEON)
        // Reduce the ten logical channel groups, then the eight lanes
        // per cell. No intermediate NCHW tensor and no padded classes.
        for (;i+16<=cells;i+=16) {
            int8x16_t v[8];
            const int8_t* p=cls.data+8*i;
            for (int j=0;j<8;++j) v[j]=vld1q_s8(p+16*j);
            for (unsigned group=1;group<10;++group) {
                p+=cells*8;
                for (int j=0;j<8;++j) v[j]=vmaxq_s8(v[j],vld1q_s8(p+16*j));
            }
            for (int j=0;j<4;++j) v[j]=vpmaxq_s8(v[2*j],v[2*j+1]);
            auto lo=vpmaxq_s8(v[0],v[1]),hi=vpmaxq_s8(v[2],v[3]);
            vst1q_s8(maxima+i,vpmaxq_s8(lo,hi));
        }
#endif
        for (;i<cells;++i) {
            int8_t peak=INT8_MIN;
            for (unsigned c=0;c<cls.channels;++c) {
                const int value=bin(cls,c,i);
                if (value>peak) peak=static_cast<int8_t>(value);
            }
            maxima[i]=peak;
        }
    }
    Best best(const View& cls,unsigned idx,float threshold) const {
        const float score=(maxima[idx]-cls.zp)*cls.scale;
        if (score>0 && score>=threshold) {
            for (unsigned c=0;c<cls.channels;++c)
                if (bin(cls,c,idx)==maxima[idx]) return {score,static_cast<int>(c)};
        }
        return {score,-1};
    }
};
} // namespace camera::yolo
