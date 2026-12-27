#pragma once
#include <stdint.h>

/* Private messages on the current worker's SOCK_SEQPACKET channel.
 * Only recovery requests a reply. EOF alone never authorizes early reuse. */
enum { SIDE_RELEASE_REQUEST = 0x52455131, SIDE_CAPTURE_RELEASED = 0x41434b31 };
struct side_release {
    uint32_t kind, generation;
    uint64_t begin_ns, end_ns;
};
