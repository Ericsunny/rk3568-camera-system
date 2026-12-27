#pragma once
#include "../detect/acceptance.h"
#include <stdio.h>

#define SIDE_ROWS 4096u
#define SIDE_FILES 3u
struct side_trace {
    FILE *log;
    const char *metrics_path;
    unsigned log_rows, log_files, errors;
    uint64_t skipped;
};

int side_trace_open(struct side_trace *s, const char *metrics_path);
void side_trace_note(void *ctx, const struct side_observation *item);
int side_trace_close(struct side_trace *s);
