#pragma once
#include "../../tools/camera_retention.h"
#include "../storage/journal.h"
#include "../storage/volume.h"
#include <cerrno>
#include "../resource/unique.h"
#include <memory>
#include <system_error>

namespace store {
namespace fs=std::filesystem;

inline bool exists_at(const fs::path& path) {
    struct stat st{};
    if (!lstat(path.c_str(),&st)) return true;
    if (errno!=ENOENT) throw std::system_error(errno,std::generic_category(),"stat "+path.string());
    return false;
}

// The active run must match the directory pinned by the supervisor.
// Older enrolled runs use their own leases on the same archive.
inline const char *expected_run(const fs::path& dir) {
    const char *id=getenv("ENTRANCE_RUN_IDENTITY");
    if (!getenv("ENTRANCE_ARCHIVE_IDENTITY")) return id;
    const char *active=getenv("ENTRANCE_RUN_NAME");
    if (!id || !active || !retention::run_name(active))
        throw std::runtime_error("missing managed run identity");
    if (dir.filename()<active) return nullptr;
    if (dir.filename()!=active) throw std::runtime_error("run newer than active recording");
    return id;
}

inline void validate_run(const fs::path& run) {
    retention::private_dir(run);
    if (const char *archive=getenv("ENTRANCE_ARCHIVE_IDENTITY")) {
        if (!volume_same(run.parent_path().c_str(),archive))
            throw std::runtime_error("archive volume changed");
    }
    if (const char *expected=expected_run(run)) {
        if (!volume_same(run.c_str(),expected))
            throw std::runtime_error("recording volume changed");
    }
    auto path=run.string()+"/";
    if (path.rfind("/var/lib/entrance-events/",0)==0)
        throw std::runtime_error("production directory reserved");
    if (retention::run_name(run) || exists_at(run/retention::marker)) {
        retention::private_dir(run.parent_path());
        if (!retention::enrolled(run) || run.parent_path().filename()!="recordings")
            throw std::runtime_error("unregistered managed run");
    }
    if (exists_at(run/".jobs")) retention::private_dir(run/".jobs");
}

struct Busy : std::runtime_error { using std::runtime_error::runtime_error; };

// Short-lived directory descriptor and one cross-process stem lock.
// The in-flight worker holds the lock through probing, publication and cleanup.
struct Lease {
    int fd=-1;
    segment_lease state{};
    fs::path path;
    Lease(const fs::path& dir,const std::string& stem,int archive=-1):path(dir) {
        const char *expected=getenv("ENTRANCE_ARCHIVE_IDENTITY");
        const int flags=O_CLOEXEC|O_NOFOLLOW|O_DIRECTORY|O_RDONLY;
        camera::UniqueFd parent;
        if (archive<0 && expected) {
            parent.reset(open(dir.parent_path().c_str(),flags));
            archive=parent.get();
        }
        if (expected && !volume_matches_fd(archive,expected))
            throw std::runtime_error("archive volume changed");
        camera::UniqueFd pinned(archive<0 ? open(dir.c_str(),flags) :
                               openat(archive,dir.filename().c_str(),flags));
        if (pinned.get()<0) throw std::runtime_error("cannot pin run");
        validate_run(dir);
        const char *run=expected_run(dir);
        // Managed backlog entries can belong to a previous run, but never
        // to a nested mount or to a replacement of the selected archive.
        struct stat held{},live{};
        if ((archive>=0 && (!retention::run_name(dir) || !retention::enrolled(dir) ||
                            !volume_same_mount(archive,pinned.get()))) ||
            (run && !volume_matches_fd(pinned.get(),run)) ||
            fstat(pinned.get(),&held) || lstat(dir.c_str(),&live) ||
            held.st_dev!=live.st_dev || held.st_ino!=live.st_ino)
            throw std::runtime_error("run changed before lease");
        int rc=journal_acquire(&state,pinned.get(),stem.c_str());
        if (rc) {
            if (rc==EBUSY) throw Busy("segment in use");
            throw std::system_error(rc,std::generic_category(),"cannot lease segment");
        }
        fd=pinned.release();
    }
    Lease(const Lease&)=delete;
    Lease& operator=(const Lease&)=delete;
    ~Lease() { journal_release(&state); close(fd); }
    void check(const fs::path& dir) const {
        struct stat a{},b{};
        validate_run(dir);
        if (fstat(fd,&a) || lstat(dir.c_str(),&b) || a.st_dev!=b.st_dev || a.st_ino!=b.st_ino ||
            fstat(state.jobs,&a) || lstat((dir/".jobs").c_str(),&b) ||
            a.st_dev!=b.st_dev || a.st_ino!=b.st_ino)
            throw std::runtime_error("run or journal replaced");
    }
    void sync() const {
        check(path);
        if (fsync(fd)) throw std::system_error(errno,std::generic_category(),"sync run");
    }
    void publish(const std::string& from, const std::string& to) const {
        check(path);
        if (!journal_regular(fd,from.c_str()) || volume_publish(fd,from.c_str(),to.c_str()) || fsync(fd))
            throw std::runtime_error("cannot publish "+to);
    }
    void record(const std::string& name, const std::string& text) const {
        check(path);
        int rc=journal_put(state.jobs,name.c_str(),text.c_str());
        if (rc) throw std::system_error(rc,std::generic_category(),"journal "+name);
    }
    void clear(const std::string& name) const {
        check(path);
        if ((!journal_regular(state.jobs,name.c_str()) || unlinkat(state.jobs,name.c_str(),0)) ||
            fsync(state.jobs)) throw std::runtime_error("cannot retire "+name);
    }
};

inline bool has_work(const fs::path& base) {
    auto prefix=base.filename().string()+".";
    auto dir=base.parent_path()/".jobs";
    for (const auto& e : fs::directory_iterator(dir)) {
        auto name=e.path().filename().string();
        if (name.rfind(prefix,0)==0 && name!=prefix+"lock" && name!=prefix+"retire")
            return true;
    }
    return false;
}
}
