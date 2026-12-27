#pragma once
#include "detection.h"
#include "inference_options.h"
#ifdef __cplusplus
extern "C" {
#endif

struct detector;
struct detector_config {
    const char *model;
    float score, object_threshold;
    int shared, contiguous, selfcheck;
};
// Borrow a slot only while the caller holds its producer/consumer reservation.
// No SDK pointer or output buffer escapes into the event loop. A session
// has one inference consumer. On an SDK failure stop submission and close
// after all slot users have returned. Never retry an ambiguous output release.
int detector_open(struct detector **session, const struct detector_config *config);
// Non-default options require a pinned model and a prefilled single-slot worker.
int detector_open_options(struct detector **session, const struct detector_config *config,
                          struct inference_options options, const char *expected_sha256);
// Report teardown errors without retrying an ambiguous SDK ownership transfer.
int detector_finish(struct detector **session);
void detector_close(struct detector **session);
int detector_prefill(struct detector *session, unsigned slots);
int detector_scale(struct detector *session, const void *nv12, unsigned width, unsigned height,
                   unsigned stride, int fd, unsigned slot);
// A failed call clears *out. Only a successful return publishes a decision.
int detector_run(struct detector *session, unsigned slot, int bind, struct ep_detection *out);

#ifdef __cplusplus
}
#endif
