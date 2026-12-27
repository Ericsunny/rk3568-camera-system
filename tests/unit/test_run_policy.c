#include "../../src/detect/run_policy.h"
#include "../../src/health/detection_stats.h"
#include "../../src/health/result_rate.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

int main(void)
{
    /* Accepted results can arrive after the last main completion or in a
     * single drain. Account for both without inventing a wall clock. */
    struct result_clock w={0};
    struct result_rate hz={0};
    assert(!rate_update(&w,1,1,1,100,100,&hz));
    assert(!rate_update(&w,1,1,2,100,100,&hz));
    assert(!rate_update(&w,1,1,3,199,100,&hz));
    assert(rate_update(&w,1,1,4,200,100,&hz));
    assert(hz.count==3 && hz.span_ns==100);
    assert(!rate_update(&w,1,2,5,500,100,&hz));
    assert(!rate_update(&w,2,2,6,600,100,&hz));
    assert(!rate_update(&w,2,2,7,599,100,&hz));
    assert(!rate_update(&w,2,2,1,800,100,&hz));
    assert(!rate_update(&w,2,2,2,0,100,&hz));
    assert(!rate_update(&w,2,2,3,1000,100,&hz));
    assert(rate_update(&w,2,2,4,1100,100,&hz) && hz.count==1);
    assert(!rate_update(&w,2,2,4,1500,100,&hz));
    assert(rate_update(&w,2,2,5,1600,100,&hz) && hz.count==1 && hz.span_ns==500);
    puts("PASS acceptance clock: same-tick drain, epoch, generation, reset, invalid clocks and idle interval");
    struct side_plan p={0};
    assert(side_plan_allowed(&p,SIDE_FIFO,0,0));
    assert(side_plan_allowed(&p,SIDE_HALF,1,1));
    assert(p.inference.backend==OUTPUT_SDK && p.inference.mean==RGB_FULL && !p.observe);
    assert(!parse_backend("NC1HWC2",&p.inference.backend));
    assert(!parse_mean("0",&p.inference.mean));
    assert(parse_backend("nc8",&p.inference.backend));
    assert(!side_plan_allowed(&p,SIDE_LATEST,1,1));
    p.observe=1;
    assert(side_plan_allowed(&p,SIDE_LATEST,1,1));
    assert(!side_plan_allowed(&p,SIDE_LATEST,1,0));
    assert(!side_plan_allowed(&p,SIDE_LATEST,0,1));
    assert(!side_plan_allowed(&p,SIDE_FIFO,1,1));
    assert(!side_plan_allowed(&p,SIDE_BUDGET,1,1));
    assert(parse_mean("sampled",&p.inference.mean));
    for (int i=0;i<2;++i) {
        p.inference.backend=i ? OUTPUT_NC8 : OUTPUT_SDK;
        for (int j=0;j<2;++j) {
            p.inference.mean=j ? RGB_SAMPLED : RGB_FULL;
            assert(side_plan_allowed(&p,SIDE_HALF,1,1));
            assert(side_plan_allowed(&p,SIDE_LATEST,1,1));
            assert(parse_backend(backend_name(p.inference.backend),&p.inference.backend));
            assert(parse_mean(mean_name(p.inference.mean),&p.inference.mean));
            assert(p.inference.backend==(i ? OUTPUT_NC8 : OUTPUT_SDK));
            assert(p.inference.mean==(j ? RGB_SAMPLED : RGB_FULL));
            assert(!rgb_due(p.inference.mean,0));
            unsigned count=0;
            for (unsigned k=1;k<=2700;k++) {
                int due=rgb_due(p.inference.mean,k);
                assert(due==(!j || k<=3 || k%15==0));
                count+=due;
            }
            assert(count==(j ? 183u : 2700u));
        }
    }
    p.inference.mean=(enum rgb_mode)16;
    assert(!side_plan_allowed(&p,SIDE_HALF,1,1));
    p.inference=(struct inference_options){OUTPUT_SDK,RGB_SAMPLED};
    p.observe=0;
    assert(!side_plan_allowed(&p,SIDE_HALF,1,1));
    struct detection_stats s={0};
    double result=99;
    assert(!rgb_average(&s,&result));
    struct ep_detection d={.hit=1,.maxscore=.8f,.mean=RGB_ABSENT};
    detection_count(&s,&d);
    d.mean=NAN;
    detection_count(&s,&d);
    d.mean=256;
    detection_count(&s,&d);
    assert(s.frames==3 && s.hits==3 && !s.samples && !rgb_average(&s,&result));
    d.mean=0;
    detection_count(&s,&d);
    assert(rgb_average(&s,&result) && result==0);
    d.hit=0;
    d.mean=255;
    detection_count(&s,&d);
    assert(s.frames==5 && s.hits==4 && s.samples==2 && s.peak==.8f);
    assert(rgb_average(&s,&result) && result==127.5);
    puts("PASS default, 8 observation combinations, invalid plans, sampling schedule, absent vs black");
}
