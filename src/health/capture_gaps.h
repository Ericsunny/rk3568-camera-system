#pragma once
#include "../capture/sequence.h"

/* Single writer. The kernel cursor owns at most one read-ahead hint,
 * never the kernel message itself. No frame or driver buffer is retained. */
struct capture_gaps {
    struct gap_tracker tracker;
    struct gap_event pending;
    uint64_t lookahead_us, last_report_ns;
    unsigned lookahead_mask;
    int fd, dirty;
};

void capture_gaps_init(struct capture_gaps *g, const char *source, int video_fd);
/* A successful reopen can bind a different node. Preserve counters. */
void capture_gaps_bind(struct capture_gaps *g, const char *source, int video_fd);
/* One call per valid mainpath DQBUF. No I/O. */
uint64_t capture_gaps_dq(struct capture_gaps *g, uint32_t epoch, uint32_t seq,
                         uint64_t driver_ns);
/* Drain once after returning the frame, or with now_ns=0 on failure. */
void capture_gaps_report(struct capture_gaps *g, uint64_t now_ns);
void capture_gaps_close(struct capture_gaps *g);
