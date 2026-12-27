// No threads, wall clock, socket or vendor library in the decision path.
#include "../../src/detect/acceptance.h"
#include "../../src/detect/selection.h"
#include "../../src/event/policy.h"
#include "../../src/event/shadow.h"
#include <assert.h>
#include <stdio.h>

#define MS UINT64_C(1000000)

static void selection(void)
{
    struct side_phase phase={0};
    assert(!side_drain(SIDE_FIFO) && !side_drain(SIDE_BUDGET));
    assert(side_drain(SIDE_LATEST) && side_drain(SIDE_HALF));
    assert(side_keep(&phase,SIDE_BUDGET,1,MS,MS+SIDE_BUDGET_NS));
    assert(!side_keep(&phase,SIDE_BUDGET,2,MS,MS+SIDE_BUDGET_NS+1));
    assert(side_keep(&phase,SIDE_LATEST,2,MS,300*MS));
    assert(!phase.fixed && !side_keep(&phase,SIDE_INVALID,1,0,0));
    assert(side_keep(&phase,SIDE_HALF,UINT32_MAX,0,0));
    assert(!side_keep(&phase,SIDE_HALF,0,0,0));
    assert(side_keep(&phase,SIDE_HALF,1,0,0));
}

static void arrival(void)
{
    struct result_window w;
    struct side_cadence prior={0};
    const uint64_t t=1000*MS;
    match_begin(&w,11,t);
    struct side_packet p={.generation=11,.driver_seq=101,.driver_ns=t,.serial=1,
                          .ready_ns=t+50*MS,.detection.hit=1};
    struct main_sample source={3,1,101,t};
    match_main(&w,source);
    struct match_decision d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,t+60*MS);
    assert(d.result==MATCH_ACCEPT && d.restart_streak && w.accepted_ready_ns==p.ready_ns);

    p.driver_seq+=2; p.driver_ns+=66*MS; ++p.serial; p.skipped=1;
    p.ready_ns=p.driver_ns-1; // Bad diagnostic timestamp, still a valid result.
    d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,t+110*MS);
    assert(d.result==MATCH_DEFER && prior.seq==101 && w.totals[MATCH_ACCEPT]==1);
    source=(struct main_sample){3,3,103,p.driver_ns};
    match_main(&w,source);
    d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,t+115*MS);
    assert(d.result==MATCH_ACCEPT && !d.restart_streak && !w.accepted_ready_ns);
    assert(w.totals[MATCH_ACCEPT]==2 && w.positive_total==2);

    ++p.generation;
    d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,t+120*MS);
    assert(d.result==MATCH_GENERATION && !prior.stamp && w.positive_total==2);
    --p.generation;
    p.driver_seq+=2; p.driver_ns+=66*MS; ++p.serial;
    match_main(&w,(struct main_sample){3,5,105,p.driver_ns});
    d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,t+165*MS);
    assert(d.result==MATCH_ACCEPT && d.restart_streak);
    p.driver_seq+=2; p.driver_ns+=66*MS; ++p.serial;
    match_main(&w,(struct main_sample){3,7,107,p.driver_ns});
    d=side_evaluate(&w,&prior,SIDE_HALF,1,&p,p.driver_ns+MATCH_AGE_NS+1);
    assert(d.result==MATCH_AGE && !prior.stamp && w.positive_total==3);
}

static void projection(void)
{
    struct shadow_events s={0};
    const uint32_t base=UINT32_MAX-1;
    for (uint32_t i=0;i<5;++i)
        shadow_accept(&s,7,1,base+i,(33*i+1)*MS,i%2==0,3,SIDE_MAX_GAP_NS);
    assert(s.selected==3 && s.streak==3 && s.confirmations==1);
    /* Source phase survives a rejection in this generation. */
    shadow_break(&s);
    shadow_accept(&s,7,1,3,166*MS,1,3,SIDE_MAX_GAP_NS);
    assert(!s.streak && s.selected==3);
    shadow_accept(&s,7,1,4,199*MS,1,3,SIDE_MAX_GAP_NS);
    shadow_accept(&s,7,1,8,298*MS,1,3,SIDE_MAX_GAP_NS);
    assert(s.streak==1 && s.confirmations==1); /* missing chosen phase */
    shadow_accept(&s,7,1,10,399*MS,1,3,SIDE_MAX_GAP_NS);
    assert(s.streak==1); /* valid seq, bad clock */
    shadow_accept(&s,7,2,11,432*MS,1,3,SIDE_MAX_GAP_NS);
    assert(s.streak==1 && s.parity==1);
    shadow_accept(&s,8,2,13,498*MS,1,3,SIDE_MAX_GAP_NS);
    assert(s.streak==1);
    shadow_accept(&s,8,2,15,564*MS,0,3,SIDE_MAX_GAP_NS);
    assert(!s.streak && s.selected==9 && s.confirmations==1);
    puts("PASS fixed-phase shadow: intervening negatives, wrap, missing phase, expiry, reset and identity");
}

int main(void)
{
    projection();
    selection();
    arrival();
    struct confirmation c={3,11,7,107,10*MS,50*MS,1},out={0};
    assert(consume_confirmation(&c,3,11,10*MS+MATCH_AGE_NS,MATCH_AGE_NS,&out));
    assert(!c.accepted && out.driver==107 && out.episode);
    assert(!consume_confirmation(&c,3,11,10*MS+MATCH_AGE_NS,MATCH_AGE_NS,&out));
    puts("PASS pure inference policy: budget, parity, defer, diagnostics, rejected chain and consume once");
    return 0;
}
