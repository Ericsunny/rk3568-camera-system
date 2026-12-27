#pragma once
#include "detection.h"
#include "yolo.h"
#include <algorithm>
#include <cmath>

namespace camera {
// A frame-level decision only. Streaks, time and event admission are external.
struct PersonRule {
    float person, object;

    bool valid() const {
        return std::isfinite(person) && person>=0 && person<=1 &&
               std::isfinite(object) && object>=0 && object<=1;
    }
    float threshold() const { return std::min(person,object); }
    void select(const yolo_box* boxes,int count,float peak,ep_detection& out) const {
        out.nd=count;
        out.maxscore=peak;
        out.hit=0;
        out.score=0;
        for (int i=0;i<count;++i) {
            if (boxes[i].cls==0 && boxes[i].score>=person) {
                out.hit=1;
                out.score=boxes[i].score;
                break;
            }
        }
    }
};

inline bool detect_person(const yolo_plane* planes,bool contiguous,
                          const PersonRule& rule,ep_detection& out)
{
    yolo_box boxes[YOLO_LIMIT];
    float peak=0;
    const int count=yolo_decode(planes,YOLO_OUTPUTS,contiguous,rule.threshold(),boxes,YOLO_LIMIT,&peak);
    if (count<0) return false;
    rule.select(boxes,count,peak,out);
    return true;
}
} // namespace camera
