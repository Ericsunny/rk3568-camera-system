// Distinguish free blocks from the ability to allocate a fresh run directory.
#include "../../src/service/recovery.h"
#include <cassert>
#include <cstdio>

namespace {
struct statvfs sample{};
}
extern "C" int volume_same(const char *,const char *) { return 1; }
extern "C" int __wrap_fstatvfs(int,struct statvfs *out) {
    *out=sample;
    return 0;
}
int main() {
    volume run{}, archive{};
    run.policy.minimum=1000;
    camera::UniqueFd dir(open(".",O_RDONLY|O_DIRECTORY|O_CLOEXEC));
    assert(dir.get()>=0);
    auto ready=[&](){ return service::recovery::released(dir.get(),run,archive); };
    sample.f_frsize=4096;
    sample.f_bavail=1024*1024;
    sample.f_files=1024;
    sample.f_favail=50;
    assert(ready());
    sample.f_favail=0;
    assert(!ready());
    sample.f_files=0;
    assert(ready()); // no inode accounting
    sample.f_flag=ST_RDONLY;
    assert(!ready());
    sample.f_flag=0;
    sample.f_bavail=10;
    assert(!ready());
    progress_sample progress{};
    auto paused=[&](){ return service::recovery::pause_sd_jobs(run,progress,30000000000ULL); };
    assert(!paused());
    run.block_inode=1;
    assert(paused());
    progress.serial=1;
    progress.volume_sample_ms=30000;
    progress.volume_state=VOL_FAILED;
    assert(paused());
    progress.volume_state=VOL_LOW;
    assert(!paused());
    progress.volume_state=VOL_READY;
    assert(!paused());
    progress.sent_ns=30000000000ULL;
    assert(!service::recovery::pause_sd_jobs(run,progress,progress.sent_ns+20000000000ULL));
    assert(service::recovery::pause_sd_jobs(run,progress,progress.sent_ns+20001000000ULL));
    progress.volume_sample_ms=9999;
    assert(paused());
    puts("PASS SD background work blocked on missing, failed or stale samples, low space permits cleanup");
    puts("PASS explicit inode exhaustion, read-only and insufficient blocks veto a retry");
}
