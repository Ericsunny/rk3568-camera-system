#pragma once
#include "../health/product.h"
#include "backlog.h"
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

namespace service {
namespace recovery {
// Positive evidence only. The caller separately checks that all supervised
// groups exited, the final audit ran, and this was not an operator stop.
constexpr int retry_exit=75;

// The recorder owns live media sampling. Only start new SD work on
// fresh evidence. A low watermark still needs a chance to reclaim space.
inline bool pause_sd_jobs(const volume& run,const progress_sample& p,uint64_t now) {
    if (!run.block_inode) return false;
    return !p.serial || (p.volume_state!=VOL_READY && p.volume_state!=VOL_LOW) ||
           !readiness::recent(p.volume_sample_ms,now/1000000,2*VOL_INTERVAL_MS);
}

inline bool drained(const progress_sample& p,uint64_t stop,uint64_t now,
                    unsigned epoch,unsigned minimum) {
    return stop && epoch && p.epoch==epoch && p.phase==DRAINING &&
           p.sent_ns>=stop && p.sent_ns<=now && p.writer_ns>=stop &&
           p.writer_ns<=p.sent_ns && p.preview_stop_ns && !p.busy &&
           !p.admission && !p.throttled && !p.queue_bytes &&
           !p.failed && p.admitted==p.opened && p.opened==p.sealed &&
           !p.encoder_failures && !p.return_failures && !p.packet_alloc_failures &&
           p.volume_sample_ms<=p.sent_ns/1000000 &&
           product::volume_ok(p,now) && p.free_mb>=int64_t(minimum);
}

inline bool audited(const Batch& b,const status_v2::Archive& a,uint64_t stop) {
    return !b.incomplete && a.audited_ns>=stop && !a.failed_receipts && !a.invalid_receipts &&
           !a.invalid_media && !a.holds && !b.pending && !b.more && !b.count &&
           !b.conflicts && !b.orphan && !b.bytes;
}

// This private managed directory is already pinned and protected by the
// archive owner lease. A new process or a long delay cannot renew the budget.
// Torn writes consume the slot; no code here resets or overwrites a marker.
inline bool reserve(int directory) {
    constexpr const char *first=".camera-retry-1", *last=".camera-retry-2";
    struct stat s{};
    if (fstatat(directory,last,&s,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT) return false;
    const char *slot=first;
    if (fstatat(directory,first,&s,AT_SYMLINK_NOFOLLOW)==0) {
        if (!S_ISREG(s.st_mode) || s.st_uid!=geteuid() || s.st_nlink!=1 ||
            (s.st_mode&0077) || s.st_size!=3) return false;
        camera::UniqueFd prior(openat(directory,first,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
        char record[3];
        struct stat pinned{};
        if (prior.get()<0 || fstat(prior.get(),&pinned) || s.st_dev!=pinned.st_dev ||
            s.st_ino!=pinned.st_ino || read(prior.get(),record,3)!=3 ||
            record[0]!='7' || record[1]!='5' || record[2]!='\n') return false;
        slot=last;
    } else if (errno!=ENOENT) return false;
    int fd=openat(directory,slot,O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) return false;
    bool ok=write(fd,"75\n",3)==3 && fsync(fd)==0;
    if (close(fd)) ok=false;
    return ok && !fsync(directory);
}

inline bool released(int package,const volume& run,const volume& archive) {
    // A subreaper may also have inherited a child outside the four groups.
    int status=0;
    if (waitpid(-1,&status,WNOHANG)!=-1 || errno!=ECHILD) return false;
    struct stat marker{};
    if (fstatat(package,".needs-maintenance",&marker,AT_SYMLINK_NOFOLLOW)==0 ||
        errno!=ENOENT) return false;
    struct statvfs v{};
    return volume_same(run.directory,run.identity) &&
           volume_same(archive.directory,archive.identity) &&
           !fstatvfs(run.fd,&v) && !(v.f_flag&ST_RDONLY) && v.f_frsize && v.f_bavail &&
           (!v.f_files || v.f_favail) && v.f_bavail<=UINT64_MAX/v.f_frsize &&
           v.f_bavail*v.f_frsize/(1024*1024)>=run.policy.minimum;
}
} // namespace recovery
} // namespace service
