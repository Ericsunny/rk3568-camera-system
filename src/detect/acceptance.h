#pragma once
#include "detection.h"
#include "result_match.h"
#include "sampling.h"

/* Same-executable private protocol. Never pass addresses or device handles. */
struct side_packet {
    uint32_t generation, driver_seq;
    uint64_t driver_ns;
    struct ep_detection detection;
    uint64_t ready_ns;
    uint64_t dq_ns, scale_ns, qbuf_ns, cpu_ns;
    uint64_t serial, skipped, dq_total, q_total, breaks, send_lost;
};

/* Immutable borrows for the duration of one terminal observation only. */
struct side_observation {
    const struct side_packet *packet;
    const struct match_decision *decision;
    uint64_t now_ns;
    uint32_t generation;
    enum side_mode mode;
};

/* Same monotonic clock as the main sample history. Only the transport
 * owns the deferred packet and invokes the reset/accept callbacks. */
struct match_decision side_evaluate(struct result_window *history,
        struct side_cadence *prior, enum side_mode mode, int allow_defer,
        const struct side_packet *packet, uint64_t now);
