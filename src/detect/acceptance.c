#include "acceptance.h"

struct match_decision side_evaluate(struct result_window *history,
        struct side_cadence *prior, enum side_mode mode, int allow_defer,
        const struct side_packet *packet, uint64_t now)
{
    const struct result_key key={packet->generation,packet->driver_seq,packet->driver_ns};
    const int fresh=match_fresh(history,now);
    struct match_decision d=match_result_for(history,key,packet->detection.hit,allow_defer,now);
    if (d.result==MATCH_DEFER) return d;
    if (d.result!=MATCH_ACCEPT) {
        *prior=(struct side_cadence){0};
        return d;
    }
    if (mode!=SIDE_FIFO) {
        d.restart_streak=!fresh || !side_continues(prior,mode,packet->driver_seq,
            d.source.epoch,packet->driver_ns,packet->serial,packet->skipped,packet->breaks);
        *prior=(struct side_cadence){packet->driver_ns,packet->serial,packet->breaks,
                                    packet->driver_seq,d.source.epoch};
    }
    /* A broken diagnostic clock never changes the event decision. */
    if (packet->driver_ns<=packet->ready_ns && packet->ready_ns<=now)
        history->accepted_ready_ns=packet->ready_ns;
    return d;
}
