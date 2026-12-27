#pragma once
#include "yolo_contract.hpp"
#include <cstdlib>

namespace camera::yolo {
struct Best { float score; int label; };

inline int compare(const void *a,const void *b)
{
    const auto *x=static_cast<const yolo_box*>(a);
    const auto *y=static_cast<const yolo_box*>(b);
    return (x->score<y->score)-(x->score>y->score);
}

inline float iou(const yolo_box& a,const yolo_box& b)
{
    float xx1=a.x1>b.x1 ? a.x1 : b.x1, yy1=a.y1>b.y1 ? a.y1 : b.y1;
    float xx2=a.x2<b.x2 ? a.x2 : b.x2, yy2=a.y2<b.y2 ? a.y2 : b.y2;
    float w=xx2>xx1 ? xx2-xx1 : 0, h=yy2>yy1 ? yy2-yy1 : 0;
    float inter=w*h;
    float area=(a.x2-a.x1)*(a.y2-a.y1)+(b.x2-b.x1)*(b.y2-b.y1)-inter;
    return area>0 ? inter/area : 0;
}

inline int suppress(yolo_box* boxes,int count)
{
    if (count<2) return count;
    std::qsort(boxes,count,sizeof(*boxes),compare);
    int keep=0;
    for (int i=0;i<count;++i) {
        int j=0;
        for (;j<keep;++j)
            if (boxes[i].cls==boxes[j].cls && iou(boxes[i],boxes[j])>0.45f) break;
        if (j==keep) boxes[keep++]=boxes[i];
    }
    return keep;
}

template<class Reader>
float distance(const typename Reader::View& reg,unsigned pos,unsigned side)
{
    float p[16],mx=-1e9f,sum=0,acc=0;
    for (unsigned k=0;k<16;++k) {
        p[k]=(Reader::bin(reg,side*16+k,pos)-reg.zp)*reg.scale;
        if (p[k]>mx) mx=p[k];
    }
    for (float& v:p) {
        v=std::exp(v-mx);
        sum+=v;
    }
    for (unsigned k=0;k<16;++k) acc+=(p[k]/sum)*k;
    return acc;
}

// Readers describe memory access only. Keep the same model semantics for
// both layouts, including first-class ties, candidate order and the cap.
template<class Reader>
int decode(Reader& reader,const typename Reader::View* heads,unsigned count,
           float threshold,yolo_box* boxes,int capacity,float* peak)
{
    if (!heads || !boxes || !peak || count!=YOLO_OUTPUTS || capacity<1 ||
        !std::isfinite(threshold) || threshold<0 || threshold>1) return -1;
    for (unsigned i=0;i<count;++i) {
        const auto& a=heads[i];
        const auto shape=yolo_shape(i);
        if (!a.data || a.height!=shape.grid || a.width!=shape.grid ||
            a.channels!=shape.channels || !affine_int8(a.zp,a.scale) ||
            !Reader::fits(a,shape)) return -1;
    }

    int n=0;
    *peak=0;
    for (unsigned s=0;s<3;++s) {
        const auto& reg=heads[3*s];
        const auto& cls=heads[3*s+1]; // score_sum is not objectness
        const int stride=8<<s;
        reader.scan(cls);
        for (unsigned y=0;y<cls.height;++y) {
            for (unsigned x=0;x<cls.width;++x) {
                const unsigned idx=y*cls.width+x;
                const Best best=reader.best(cls,idx,threshold);
                if (best.score>*peak) *peak=best.score;
                if (best.score<=0 || best.score<threshold || best.label<0 || n==capacity)
                    continue;
                float cx=(x+0.5f)*stride,cy=(y+0.5f)*stride;
                boxes[n++]={cx-distance<Reader>(reg,idx,0)*stride,
                            cy-distance<Reader>(reg,idx,1)*stride,
                            cx+distance<Reader>(reg,idx,2)*stride,
                            cy+distance<Reader>(reg,idx,3)*stride,
                            best.score,best.label};
            }
        }
    }
    return suppress(boxes,n);
}
} // namespace camera::yolo
