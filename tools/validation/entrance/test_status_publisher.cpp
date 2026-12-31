// Real v4 publisher with known sentinel values, for Linux host interop tests.
#include "src/health/status.h"
#include <cstdio>

int main() {
    status_v2::Publisher server;
    if (!server.open_local() || server.extended.get() < 0) return 2;
    status_v2::Snapshot snapshot{};
    snapshot.owner = getpid();
    snapshot.recorder = getpid() + 1;
    snapshot.instance = snapshot.frame.instance = 12345678901234ULL;
    snapshot.frame.version = PROGRESS_VERSION;
    snapshot.frame.size = sizeof(progress_sample);
    snapshot.frame.serial = 19;
    snapshot.frame.free_mb = -23;
    snapshot.frame.reject[1] = 7;
    snapshot.frame.open_reject[BLOCK_COOLDOWN] = 11;
    snapshot.frame.writer_ns = 4000000001ULL;
    std::puts("ready");
    std::fflush(stdout);
    pollfd endpoint{server.extended.get(), POLLIN, 0};
    if (poll(&endpoint, 1, 5000) != 1) return 3;
    server.publish(snapshot, status_v2::Archive{31, 32, 33, 34, 35});
    return 0;
}
