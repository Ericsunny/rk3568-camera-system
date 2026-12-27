#pragma once
#include <sys/types.h>
#include "acceptance.h"
#include "run_policy.h"

struct side_session {
    int fd;
    pid_t pid;
    unsigned generation;
    int pending, online, worker_fault;
    struct side_packet pending_packet;
    uint64_t retry_at, retired_at;
    struct result_window match;
    enum detect_health health;
    enum match_result last_result;
    struct result_key last_key;
    enum side_mode mode;
    struct side_cadence prior;
};

struct side_config {
    const char *device, *model;
    float score, object_threshold;
    int contiguous, joint;
    void (*accept)(const struct ep_detection *, const struct main_sample *, uint64_t);
    void (*reset)(void);
    struct side_plan plan;
    void (*trace)(void *, const struct side_observation *);
    void *trace_ctx;
};

/* One owner in the recorder thread. init with fd=-1. No blocking IPC in
 * tick. Stop waits at most 100 short polls and leaves an unreaped PID set. */
void selfpath_tick(struct side_session *s, const struct side_config *cfg);
int selfpath_stop(struct side_session *s, const struct side_config *cfg);
/* Recovery only. Success permits the main queue to reopen, but a PID
 * can remain while the old worker destroys its model. Always finish with
 * selfpath_stop before resuming ticks, including on a failed reopen. */
int selfpath_prepare_reopen(struct side_session *s, const struct side_config *cfg);
