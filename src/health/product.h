#pragma once
#include "readiness.h"
#include "result_age.h"

namespace product {
constexpr uint64_t second=1000000000;
constexpr uint64_t fresh=1500000000;

struct Observation {
    status_v2::Extended data{};
    uint64_t mono_ns=0, wall_ns=0;
};

struct Report {
    bool comparable=false, capture=false, detector=false, storage=false;
    bool recording=false, archive=false, gap=false, recovering=false, clock_jump=false;
    bool cooldown=false;
    const char *unavailable_reason="no_progress";
    const char *reason() const {
        if (!comparable) return unavailable_reason;
        if (recovering) return "recovering";
        if (!capture) return "capture_unavailable";
        if (!storage) return "storage_unavailable";
        if (!recording) return "recording_unavailable";
        if (!detector) return "detector_unavailable";
        if (!archive) return "archive_unverified";
        if (gap) return "gap_or_refusal";
        if (clock_jump) return "wall_jump";
        return cooldown ? "cooldown" : "ok";
    }
    int code() const {
        if (!recording) return 3;
        return detector && archive && !gap && !clock_jump ? 0 : 1;
    }
};

inline const char *invalid(const Observation& o,pid_t pid) {
    auto b=o.data.base;
    if (b.schema_version!=4 || b.length!=sizeof o.data) return "invalid_packet";
    if (!readiness::recent(b.now_ns,o.mono_ns,fresh) ||
        !readiness::recent(b.frame.sent_ns,o.mono_ns,fresh)) return "stale_snapshot";
    // v4 is an exact v3 base followed by the archive audit.
    b.schema_version=status_v2::schema;
    b.length=sizeof b;
    const auto& f=b.frame;
    bool ok=status_v2::valid(b,pid) && f.serial &&
           f.complete_ns<=f.sent_ns && f.valid_ns<=f.sent_ns &&
           f.writer_ns<=f.sent_ns && f.volume_sample_ms<=f.sent_ns/1000000 &&
           f.health<=DETECT_SILENT && f.volume_state<=VOL_FAILED;
    return ok ? nullptr : "invalid_packet";
}

inline bool volume_ok(const progress_sample& f,uint64_t now) {
    return f.volume_state==VOL_READY && f.free_mb>=VOL_LIMIT_MB &&
           readiness::recent(f.volume_sample_ms,now/1000000,2*VOL_INTERVAL_MS);
}

inline bool archive_ok(const status_v2::Extended& e) {
    const auto& v=e.base;
    const auto& a=e.archive;
    // The production audit runs every 60 seconds. No evidence is not a clean audit.
    return readiness::recent(a.audited_ns,v.now_ns,90*second) &&
           !a.invalid_receipts && !a.invalid_media && !a.failed_receipts &&
           !a.holds && !v.conflicts && !v.orphans && !v.errors;
}

inline bool jumped(const Observation& a,const Observation& b) {
    if (!a.wall_ns || b.wall_ns<a.wall_ns || b.mono_ns<=a.mono_ns) return true;
    auto mono=b.mono_ns-a.mono_ns, real=b.wall_ns-a.wall_ns;
    return (mono>real ? mono-real : real-mono)>second;
}

inline Report assess(const Observation& a,const Observation& b,pid_t owner) {
    Report r;
    const auto& x=a.data.base;
    const auto& y=b.data.base;
    const auto& p=x.frame;
    const auto& q=y.frame;
    if (auto err=invalid(a,owner)) { r.unavailable_reason=err; return r; }
    if (auto err=invalid(b,owner)) { r.unavailable_reason=err; return r; }
    if (x.instance!=y.instance || x.recorder!=y.recorder) {
        r.unavailable_reason="identity_changed";
        return r;
    }
    if (b.mono_ns<=a.mono_ns || y.now_ns<=x.now_ns ||
        y.now_ns-x.now_ns>3*second || q.serial<=p.serial || q.sent_ns<=p.sent_ns)
        return r;
    r.comparable=true;
    r.clock_jump=jumped(a,b);
    r.recovering=q.phase==REOPENING || p.epoch!=q.epoch;
    r.capture=!x.closing && !y.closing && p.phase==CAPTURING && q.phase==CAPTURING &&
        q.epoch && q.epoch==p.epoch && q.completed>p.completed &&
        q.complete_ns>p.complete_ns && readiness::recent(q.complete_ns,b.mono_ns,fresh);
    result_age::Sample age{};
    r.detector=r.capture && q.generation==p.generation && q.accepted>p.accepted &&
        q.valid_ns>p.valid_ns && result_age::read(y,b.mono_ns,age) &&
        readiness::recent(q.valid_ns,q.sent_ns,MATCH_AGE_NS) &&
        readiness::recent(q.valid_ns,b.mono_ns,fresh);
    r.storage=volume_ok(q,b.mono_ns);
    r.recording=r.capture && r.storage && !y.admission && !q.admission && !q.throttled &&
        q.preroll_ready==1 && !q.encoder_failures && !q.return_failures &&
        !q.packet_alloc_failures && !q.failed && readiness::recent(q.writer_ns,b.mono_ns,fresh);
    r.archive=archive_ok(b.data);
    r.cooldown=q.cooldown_until_ns>b.mono_ns;
    r.gap=q.gaps!=p.gaps || q.refused!=p.refused;
    // Record short admission failures even if both snapshots look ready.
    // A deliberate cooldown is an event policy, not lost capture progress.
    for (int i=0;i<BLOCK_COUNT;++i)
        if (i!=BLOCK_COOLDOWN && q.open_reject[i]!=p.open_reject[i]) r.gap=true;
    return r;
}
} // namespace product
