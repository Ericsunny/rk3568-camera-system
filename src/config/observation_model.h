#pragma once
#include "../resource/file_digest.h"
#include <stdint.h>
#include <sys/stat.h>

/* The observation profile is qualified only for the model pinned by
 * config/final-demo.env. Reject mismatches before opening the camera.
 * The worker checks its own opened file again on every generation. */
#define OBSERVATION_SHA256 "722d3aca582872b1b9a22ccc7cb3fee48e4c97fe725fcd138655db5ff7d1210d"
static inline int observation_model_ok(const char *path)
{
    int fd=open(path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    struct stat st;
    if (fd<0) return 0;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<=0 || st.st_size>UINT32_MAX) {
        close(fd);
        return 0;
    }
    const int ok=file_sha256_matches(fd,OBSERVATION_SHA256);
    close(fd);
    return ok;
}
