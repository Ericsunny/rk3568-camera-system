/* Feed ordered main DQ and result-application records to production code.
 * Each invocation represents one detector generation on one capture epoch. */
#include "../../src/detect/acceptance.h"
#include "../../src/event/policy.h"
#include "../../src/event/shadow.h"
#include "../../src/health/result_rate.h"
#include <inttypes.h>
#include <stdio.h>

int main(int argc,char **argv)
{
    const int observe=argc==3 && !strcmp(argv[2],"--observe");
    if (argc!=2 && !observe) return 2;
    struct shadow_events phase={0};
    struct result_clock clock={0};
    enum side_mode mode=side_parse(argv[1]);
    unsigned generation;
    if (mode==SIDE_INVALID || scanf("%u",&generation)!=1) return 2;
    struct result_window history;
    struct side_cadence prior={0};
    int streak=0;
    match_begin(&history,generation,0);
    char op;
    while (scanf(" %c",&op)==1) {
        if (op=='M') {
            struct main_sample f;
            if (scanf("%" SCNu32 "%" SCNu32 "%" SCNu32 "%" SCNu64,
                      &f.epoch,&f.seq,&f.driver_seq,&f.stamp_ns)!=4) return 2;
            match_main(&history,f);
        } else if (op=='R') {
            struct side_packet p={0};
            uint64_t now;
            if (scanf("%" SCNu32 "%" SCNu32 "%" SCNu64 "%" SCNu64 "%" SCNu64
                      "%" SCNu64 "%" SCNu64 "%" SCNu64 "%d",
                      &p.generation,&p.driver_seq,&p.driver_ns,&p.ready_ns,&now,
                      &p.serial,&p.skipped,&p.breaks,&p.detection.hit)!=9) return 2;
            match_rx(&history,now);
            struct match_decision d=side_evaluate(&history,&prior,mode,1,&p,now);
            if (d.result!=MATCH_ACCEPT) return 3;
            streak=event_streak(d.restart_streak ? 0 : streak,p.detection.hit);
            printf("%" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu64 " %d %d",
                   d.source.epoch,d.source.seq,d.source.driver_seq,
                   history.accepted_ready_ns,d.restart_streak,streak);
            if (observe) {
                struct result_rate rate={0};
                if (d.restart_streak) shadow_break(&phase);
                shadow_accept(&phase,d.source.epoch,generation,p.driver_seq,p.driver_ns,
                              p.detection.hit,3,SIDE_MAX_GAP_NS);
                rate_update(&clock,d.source.epoch,generation,history.totals[MATCH_ACCEPT],
                            now,UINT64_C(5000000000),&rate);
                printf(" %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64,
                       phase.selected,phase.confirmations,rate.count,rate.span_ns);
            }
            putchar('\n');
        } else return 2;
    }
    return !history.received_total || ferror(stdin) || fflush(stdout) ? 2 : 0;
}
