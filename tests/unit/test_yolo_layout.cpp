// Host and AArch64. No SDK, camera or model file.
// Public detector and image-view interfaces must build without either SDK.
#include "../../src/detect/rknn_session.h"
#include "../../src/detect/rga_preprocess.hpp"
#include "../../src/detect/person.hpp"
#include "../../src/detect/yolo_nc8.hpp"
#include <cassert>
#include <cstdio>
#include <limits>
#include <vector>

namespace {
using namespace camera;
using namespace camera::yolo;

struct Fixture {
    yolo_plane logical[YOLO_OUTPUTS]{};
    Nc8View native[YOLO_OUTPUTS]{};
    std::vector<int8_t> a[YOLO_OUTPUTS],b[YOLO_OUTPUTS];
    unsigned cases=0,boxes=0,rejected=0;

    void reset(int zp,float scale) {
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            const auto s=yolo_shape(i);
            a[i].assign(s.bytes(),i%3==1 ? -128 : 0);
            // Poison every unused lane and an entire extra group.
            const unsigned groups=(s.channels+7)/8+1;
            const unsigned span=groups*s.grid*s.grid*8;
            b[i].assign(span,127);
            logical[i]={a[i].data(),s.bytes(),s.channels,s.grid,s.grid,zp,scale};
            native[i]={b[i].data(),span,s.channels,s.grid,s.grid,zp,scale,groups,8,0,s.grid};
        }
    }

    void interleave() {
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            const unsigned cells=logical[i].width*logical[i].height;
            for (unsigned j=0;j<logical[i].bytes;++j)
                b[i][(j/(8*cells))*8*cells+(j%cells)*8+(j/cells)%8]=a[i][j];
        }
    }

    ep_detection compare(PersonRule rule={.45f,.35f},int cap=YOLO_LIMIT) {
        interleave();
        yolo_box ref[YOLO_LIMIT],other[YOLO_LIMIT];
        float peak=0,value=0;
        const int n=yolo_decode(logical,9,0,rule.threshold(),ref,cap,&peak);
        assert(n>=0 && n<=cap);
        Nc8Reader scan;
        ep_detection want{};
        rule.select(ref,n,peak,want);
        for (int path=0;path<2;++path) {
            int actual=path ? decode(scan,native,9,rule.threshold(),other,cap,&value)
                            : yolo_decode(logical,9,1,rule.threshold(),other,cap,&value);
            assert(actual==n && value==peak);
            for (int i=0;i<n;++i) {
                auto& x=ref[i]; auto& y=other[i];
                assert(x.cls==y.cls && x.score==y.score && x.x1==y.x1 &&
                       x.x2==y.x2 && x.y1==y.y1 && x.y2==y.y2);
            }
            ep_detection got{};
            got.hit=1; got.score=1;
            rule.select(other,actual,value,got);
            assert(want.hit==got.hit && want.score==got.score && want.nd==got.nd &&
                   want.maxscore==got.maxscore);
        }
        ++cases;
        boxes+=n;
        return want;
    }

    void invalid() {
        Nc8Reader scan;
        yolo_box box{};
        float peak=0;
        for (unsigned i=0;i<9;++i) {
            auto& v=native[i];
            const auto good=v;
            auto reject=[&] {
                assert(decode(scan,native,9,.3f,&box,1,&peak)<0);
                ++rejected;
                v=good;
            };
            v.data=nullptr; reject();
            --v.bytes; reject();
            v.lanes=16; reject();
            v.groups=(v.channels-1)/8; reject();
            v.groups=17; reject();
            ++v.width; reject();
            v.row_stride=v.width+1; reject();
            ++v.height_stride; reject();
            v.channels=0; reject();
            v.zp=128; reject();
            v.scale=std::numeric_limits<float>::quiet_NaN(); reject();
            v.scale=0; reject();
        }
        assert(decode(scan,native,8,.3f,&box,1,&peak)<0);
        assert(decode(scan,native,9,.3f,&box,0,&peak)<0);
        assert(decode(scan,native,9,-1,&box,1,&peak)<0);
        rejected+=3;
    }
};
} // namespace

int main()
{
    Fixture f;
    f.reset(0,.01f);
    assert(!f.compare().nd);
    f.invalid();
    const float cut=45*.01f;
    const auto below=std::nextafter(cut,0.f),above=std::nextafter(cut,1.f);
    const camera::PersonRule good{cut,.9f},bad{NAN,0};
    assert(good.valid() && good.threshold()==cut && !bad.valid());
    for (unsigned h=1;h<9;h+=3) {
        const auto cells=yolo_shape(h).bytes()/80;
        f.reset(0,.01f);
        f.a[h][cells-1]=45;
        f.a[h][80*cells-1]=45; // last cell, tied with class 79
        assert(f.compare(good).hit==1 && f.compare({below,0}).hit==1);
        assert(!f.compare({above,.2f}).hit);
        f.a[h][80*cells-1]=46;
        assert(!f.compare().hit);
        // Later scores still affect the peak after the candidate cap.
        f.a[h][0]=59;
        f.a[h][cells-1]=99;
        auto d=f.compare({.45f,.35f},1);
        assert(d.hit && d.score==59*.01f && d.maxscore==99*.01f && d.nd==1);
        f.reset(-128,1.f/255);
        assert(!f.compare({0,0}).hit);
        f.a[h][0]=127;
        assert(f.compare({1,1}).hit);
    }

    uint32_t seed=0x15122026u;
    auto byte=[&]() { seed=seed*1664525u+1013904223u; return int(seed>>24)-128; };
    for (int test=0;test<48;++test) {
        f.reset(-4+test%9,.0078125f);
        for (unsigned i=0;i<9;++i) {
            if (i%3==0) {
                for (auto& elem:f.a[i]) elem=static_cast<int8_t>(byte());
            } else if (i%3==1) {
                for (auto& elem:f.a[i]) {
                    int v=byte();
                    if (test%5==0 || v>126) elem=static_cast<int8_t>(v);
                }
            }
        }
        f.compare({.45f,.35f},test%3 ? YOLO_LIMIT : 31);
    }
    std::printf("PASS layouts cases=%u ordered_boxes=%u rejected=%u, peak, tie, padding, person and cap\n",
                f.cases,f.boxes,f.rejected);
}
