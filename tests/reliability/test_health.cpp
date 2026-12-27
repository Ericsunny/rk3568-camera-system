#include "../../src/health/product.h"
#include <cassert>
#include <chrono>
#include <iostream>
#include <sys/wait.h>

using namespace product;
using namespace std::chrono;
namespace {
constexpr uint64_t sec=1000000000;

Observation good(uint64_t stamp, unsigned serial) {
    Observation o{};
    o.mono_ns=stamp;
    o.wall_ns=1600000000*sec+stamp;
    auto& v=o.data.base;
    v.schema_version=4;
    v.length=sizeof o.data;
    v.owner=getpid();
    v.recorder=42;
    v.instance=77;
    v.now_ns=stamp;
    auto& p=v.frame;
    p.version=PROGRESS_VERSION;
    p.size=sizeof p;
    p.instance=77;
    p.serial=serial;
    p.sent_ns=p.complete_ns=p.dq_ns=p.valid_ns=p.writer_ns=stamp-10000;
    p.completed=serial*3;
    p.phase=CAPTURING;
    p.epoch=p.generation=p.preroll_ready=1;
    p.accepted=p.received=serial;
    p.result_source_ns=p.valid_ns-45000000;
    p.result_ready_ns=p.valid_ns-2000000;
    p.health=DETECT_OK;
    p.volume_state=VOL_READY;
    p.volume_sample_ms=p.sent_ns/1000000;
    p.free_mb=1024;
    o.data.archive.audited_ns=stamp-100000;
    return o;
}

void evaluate() {
    auto a=good(100*sec,100), b=good(101*sec,101);
    auto inspect=[&](){return assess(a,b,getpid());};
    auto r=inspect();
    assert(r.code()==0 && r.capture && r.detector && r.recording && r.archive && !r.clock_jump);
    b.data.base.length--;
    assert(inspect().code()==3);
    b=good(101*sec,101);
    ++b.data.base.instance;
    ++b.data.base.frame.instance;
    assert(inspect().code()==3);
    b=good(101*sec,101);
    ++b.data.base.recorder;
    assert(inspect().code()==3);
    b=good(101*sec,101);
    b.data.base.frame.completed=a.data.base.frame.completed;
    assert(inspect().code()==3 && !inspect().capture);
    b=good(101*sec,101);
    b.data.base.frame.phase=REOPENING;
    assert(inspect().code()==3 && inspect().recovering);
    b=good(101*sec,101);
    b.mono_ns+=2*sec;
    assert(inspect().code()==3);
    b=good(101*sec,101);
    b.data.base.frame.valid_ns=99*sec;
    assert(inspect().code()==1 && !inspect().detector && inspect().recording);
    b=good(101*sec,101);
    b.data.base.frame.valid_ns=b.data.base.frame.sent_ns-300000000;
    b.data.base.frame.result_source_ns=b.data.base.frame.result_ready_ns=0;
    assert(inspect().code()==1 && !inspect().detector && inspect().recording);
    b=good(101*sec,101);
    b.data.base.frame.result_source_ns=b.data.base.frame.valid_ns-MATCH_AGE_NS-1;
    assert(inspect().code()==1 && !inspect().detector);
    b=good(101*sec,101);
    b.data.base.frame.result_ready_ns=b.data.base.frame.valid_ns+1;
    assert(inspect().code()==1 && !inspect().detector);
    b=good(101*sec,101);
    b.data.base.frame.health=DETECT_SILENT;
    assert(inspect().code()==1 && !inspect().detector);
    b=good(101*sec,101);
    ++b.data.base.frame.generation;
    assert(inspect().code()==1 && !inspect().detector);
    b=good(101*sec,101);
    b.data.base.frame.volume_state=VOL_FAILED;
    assert(inspect().code()==3 && !inspect().storage);
    b=good(101*sec,101);
    b.data.base.frame.volume_sample_ms-=20001;
    assert(inspect().code()==3 && !inspect().storage);
    b=good(101*sec,101);
    b.data.base.frame.admission=ADMISSION_WRITER;
    assert(inspect().code()==3 && !inspect().recording);
    b=good(101*sec,101);
    b.data.base.admission=ADMISSION_BACKLOG;
    assert(inspect().code()==3 && !inspect().recording);
    b=good(101*sec,101);
    b.data.base.frame.return_failures=1;
    assert(inspect().code()==3);
    b=good(101*sec,101);
    ++b.data.base.frame.gaps;
    assert(inspect().code()==1 && inspect().gap);
    for (int i=0;i<BLOCK_COUNT;++i) {
        b=good(101*sec,101);
        ++b.data.base.frame.open_reject[i];
        // Backpressure can end before the next poll. A deliberate cooldown
        // is tracked separately and does not by itself degrade recording.
        if (i==BLOCK_COOLDOWN) assert(inspect().code()==0);
        else assert(inspect().code()==1 && inspect().gap && inspect().recording);
    }
    b=good(101*sec,101);
    b.data.archive.invalid_receipts=1;
    assert(inspect().code()==1 && !inspect().archive);
    b=good(101*sec,101);
    b.data.archive.audited_ns=0;
    assert(inspect().code()==1 && !inspect().archive);
    b=good(101*sec,101);
    b.wall_ns-=5*sec;
    assert(inspect().code()==1 && inspect().clock_jump && inspect().recording);
    b=good(101*sec,101);
    b.wall_ns+=2*sec;
    assert(inspect().clock_jump);
    b=good(101*sec,101);
    b.data.base.closing=1;
    assert(inspect().code()==3);
    std::cout<<"PASS health: identity, progress, detector, volume, writer, audit, time\n";
}

// Exercise the actual v4 SO_PEERCRED exchange, not a fixture file.
void run_cli(const char *bin, const std::string& scenario,int expected,const char *reason) {
    bool available=scenario!="absent";
    status_v2::Publisher server;
    if (available) assert(server.open_local());
    int pipefd[2];
    assert(!pipe(pipefd));
    const auto pid=std::to_string(getpid());
    pid_t reader=fork();
    assert(reader>=0);
    if (!reader) {
        close(pipefd[0]);
        assert(dup2(pipefd[1],1)==1);
        close(pipefd[1]);
        execl(bin,bin,pid.c_str(),nullptr);
        _exit(127);
    }
    close(pipefd[1]);
    int result=0;
    unsigned serial=100;
    for (;;) {
        auto done=waitpid(reader,&result,WNOHANG);
        assert(done>=0);
        if (done) break;
        auto now=duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
        auto o=good(now,++serial);
        o.data.base.schema_version=3;
        o.data.base.length=sizeof(status_v2::Snapshot);
        if (scenario=="stale") {
            o.data.base.now_ns-=3*sec;
            o.data.base.frame.sent_ns-=3*sec;
        }
        if (scenario=="changed") o.data.base.instance=o.data.base.frame.instance=serial;
        if (scenario=="cooldown") o.data.base.frame.cooldown_until_ns=now+sec;
        if (scenario=="offline") o.data.base.frame.result_source_ns=0;
        if (available) server.publish(o.data.base,o.data.archive);
        usleep(10000);
    }
    assert(WIFEXITED(result) && WEXITSTATUS(result)==expected);
    char output[2048]{};
    assert(read(pipefd[0],output,sizeof output-1)>0);
    close(pipefd[0]);
    std::string line(output);
    std::cout<<line<<std::flush;
    assert(line.find(std::string("\"reason\":\"")+reason+"\"")!=line.npos);
    if (scenario=="cooldown" || scenario=="offline")
        assert(line.find("\"auto_event_ready\":false")!=line.npos);
}
}

int main(int argc,char **argv) {
    assert(argc==2);
    evaluate();
    run_cli(argv[1],"absent",3,"connect_failed");
    run_cli(argv[1],"normal",0,"ok");
    run_cli(argv[1],"stale",3,"stale_snapshot");
    run_cli(argv[1],"changed",3,"identity_changed");
    run_cli(argv[1],"cooldown",0,"cooldown");
    run_cli(argv[1],"offline",1,"detector_unavailable");
}
