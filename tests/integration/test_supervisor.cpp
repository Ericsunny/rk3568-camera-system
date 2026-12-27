// Real supervisor and process groups. Disposable camera and delivery doubles.
#include "../../src/health/channel.h"
#include "../../src/health/status.h"
#include "../../src/storage/volume.h"
#include "../../tools/camera_json.h"
#include "../../src/storage/journal.h"
#include "../../tools/camera_process.h"
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/file.h>
#include <sys/stat.h>
namespace fs=std::filesystem;
using namespace camera;
namespace {
volatile sig_atomic_t stopped;
void stop(int) { stopped=1; }
uint64_t stamp() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
std::string read(const fs::path& file) {
    std::ifstream f(file,std::ios::binary);
    assert(f);
    return {std::istreambuf_iterator<char>(f),{}};
}
int producer(const fs::path& dir) {
    std::string name=dir.filename();
    signal(SIGTERM,stop);
    progress_channel channel{};
    assert(!channel_open(&channel));
    if (name!="baseline") {
        assert(channel.active);
        assert(fcntl(4,F_GETFD)&FD_CLOEXEC);
    }
    auto& p=channel.latest;
    p.epoch=1;
    p.generation=1;
    const std::string guard=getenv("TEST_GUARD_CASE") ? getenv("TEST_GUARD_CASE") : "";
    uint64_t start=stamp();
    std::ofstream(dir/"started")<<getpid();
    if (name=="blocked") {
        signal(SIGTERM,SIG_IGN);
        usleep(8200000);
        return 0;
    }
    do {
        auto now=stamp();
        auto ms=(now-start)/1000000;
        if (!guard.empty()) {
            p.preroll_ready=1;
            p.writer_ns=now;
            p.volume_sample_ms=now/1000000;
            p.volume_state=guard=="disk" ? VOL_LOW : VOL_READY;
            p.free_mb=4096;
            if (guard=="epoch" && p.completed>=48 && p.completed<50) {
                p.epoch=2;
                ++p.completed;
                p.complete_ns=p.dq_ns=now;
            } else if (guard!="startup" && (p.completed<48 || guard=="observe")) {
                p.completed+=16;
                p.complete_ns=p.dq_ns=now;
            }
            if (guard=="stop" && ms>250) kill(getppid(),SIGTERM);
        } else if (name!="stall" || !p.completed) {
            ++p.completed;
            p.complete_ns=p.dq_ns=now;
        }
        p.received++;
        p.health=ms<250 ? 2 : 1;
        if (p.health==1) {
            ++p.accepted;
            p.valid_ns=now;
            p.result_source_ns=now-53480024;
            p.result_ready_ns=now-1050584;
            p.reject[1]=3;
        }
        if (name=="pressure" && ms<1050) p.busy=1;
        else p.busy=0;
        channel.next_ns=0;
        channel_control(&channel);
        if (p.admission) std::ofstream(dir/"paused")<<p.admission;
        if (!p.admission && ms>1100) std::ofstream(dir/"resumed")<<"yes";
        channel_publish(&channel,now,CAPTURING);
        if (name=="real" && fs::exists(dir/"event-033.delivery.json")) break;
        if ((name=="pressure" || name=="budget") && ms>1700) break;
        if (name=="quick" || (guard.empty() && name=="run-00000002") || name=="permanent" || name=="transient") break;
        if (name=="load" && ms>3000) break;
        if (name=="timeout" && ms>2800) break;
        if (ms>50000) return 3;
        usleep(40000);
    } while (!stopped);
    if (stopped) std::ofstream(dir/"term")<<p.completed;
    if (guard=="no-final") return 0;
    if (!guard.empty()) {
        p.preview_stop_ns=1000;
        p.writer_ns=stamp();
        if (guard=="ownership") p.return_failures=1;
        if (guard=="unsealed") ++p.admitted;
        if (guard=="writer") p.busy=1;
        if (guard=="marker") std::ofstream(dir.parent_path().parent_path()/".needs-maintenance")<<"";
        if (guard=="orphan") std::ofstream(dir/"event-001.part")<<"unfinished";
        if (guard=="damage") std::ofstream(dir/"event-001.delivery.json")<<"";
        if (guard=="enrollment") {
            std::ofstream(dir/".camera-retention-v1")<<"damaged";
            std::ofstream(dir/"event-001.part")<<"unfinished";
        }
        if (guard=="retiring") std::ofstream(dir/"event-001.retiring")<<"unfinished";
    }
    channel_publish(&channel,stamp(),DRAINING);
    return guard=="nonzero" ? 75 : 0;
}
int deliver(fs::path path) {
    auto dir=path.parent_path();
    auto stem=path.stem().string();
    bool first=!fs::exists(dir/"attempt");
    std::ofstream(dir/"attempt",std::ios::app)<<stem<<"\n";
    if (dir.filename()=="permanent") return 1;
    if (dir.filename()=="transient" && first) return 75;
    if (dir.filename()=="timeout" && first) {
        signal(SIGTERM,SIG_IGN);
        int child=fork();
        assert(child>=0);
        if (!child) { for (;;) pause(); }
        std::ofstream(dir/"child")<<child;
        for (;;) pause();
    }
    if (dir.filename()=="grace") usleep(340000);
    if (dir.filename()=="budget") usleep(300000);
    std::ofstream(dir/(stem+".delivery.json"))<<"{\"status\":\"complete\"}";
    fs::remove(dir/".jobs"/(stem+".raw"));
    return 0;
}
void prepare(const fs::path& dir,int count,const std::string& sample="") {
    fs::create_directories(dir/".jobs");
    for (int i=1;i<=count;i++) {
        char stem[32];
        snprintf(stem,sizeof stem,"event-%03d",i);
        auto base=dir/stem;
        auto name=base.string();
        auto meta="{\"schema\":2,\"write_error\":false,\"file\":\""+std::string(stem)+
            ".h264\",\"event_id\":"+std::to_string(i)+",\"segment_index\":0,\"timestamp_source\":\"v4l2-monotonic\","
            "\"first_ts_ms\":40,\"last_ts_ms\":80,\"close_reason\":\"target_left\",\"bytes\":"+
            std::to_string(sample.size()*2)+"}";
        if (sample.empty()) {
            std::ofstream(name+".json")<<meta;
            std::ofstream(dir/".jobs"/(std::string(stem)+".raw"))<<"test job";
        } else {
            std::ofstream(name+".pending.json")<<meta;
            std::ofstream(name+".part")<<sample<<sample;
            std::ofstream(name+".packets.part")<<"frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start\n"
                <<"0,0,40,40,"<<sample.size()<<",1\n1,0,80,80,"<<sample.size()<<",1\n";
            int fd=open(dir.c_str(),O_DIRECTORY|O_CLOEXEC|O_RDONLY),jobs=openat(fd,".jobs",O_DIRECTORY|O_CLOEXEC|O_RDONLY);
            assert(!journal_prepare(fd,jobs,stem,i,0));
            close(jobs); close(fd);
            if (i!=33) {
                fs::rename(name+".part",name+".h264");
                fs::rename(name+".packets.part",name+".packets.csv");
                fs::rename(name+".pending.json",name+".json");
            }
        }
    }
}
void wire() {
    progress_sample last{}, msg{};
    msg.size=sizeof msg; msg.version=PROGRESS_VERSION; msg.serial=1; msg.sent_ns=123;
    msg.instance=17; msg.phase=CAPTURING;
    assert(channel_valid(&last,&msg,17,123));
    assert(!channel_valid(&last,&msg,18,123) && !channel_valid(&msg,&msg,17,123));
    ++msg.size;
    assert(!channel_valid(&last,&msg,17,123));
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,pair));
    if (pair[0]==4) { pair[0]=dup(pair[0]); assert(pair[0]>4); }
    assert(dup2(pair[1],4)==4);
    if (pair[1]!=4) close(pair[1]);
    progress_channel c{};
    setenv("ENTRANCE_PROGRESS_ID","44",1);
    assert(!channel_open(&c));
    for (int i=0;i<10000;i++) { c.next_ns=0; channel_publish(&c,stamp(),CAPTURING); }
    assert(c.pending);
    while (recv(pair[0],&last,sizeof last,0)>0) {}
    c.latest.completed=999;
    channel_publish(&c,stamp(),CAPTURING);
    assert(!c.pending && recv(pair[0],&msg,sizeof msg,0)==sizeof msg && msg.completed==999);
    unsetenv("ENTRANCE_PROGRESS_ID");
    close(pair[0]); close(4);
    std::cout<<"PASS stale, instance, length, fd4 CLOEXEC, saturation latest\n";
}
void exercise(const fs::path& root,const fs::path& service,const std::string& mode) {
    fs::copy_file(service,root/"camera_service");
    for (auto n:{"camera_demo","resolve_camera","evrec","camera_retention","camera_delivery"})
        fs::copy_file("/proc/self/exe",root/n);
    fs::create_directory(root/"config");
    for (auto n:{"final-demo.env","imx415-isp.env","imx415-isp-30.env","ov8858-isp.env"}) std::ofstream(root/"config"/n)<<"# mock";
    auto cmd=[&](fs::path dir) {
        return std::vector<std::string>{root/"camera_service",dir,"--",root/"evrec",dir,"--disk-min-mb","0"};
    };
    auto check=[&](const fs::path& dir,int expected,const std::string& marker) {
        auto r=run(cmd(dir),65);
        std::cout<<r.err<<std::flush;
        assert(r.status==expected && r.err.find(marker)!=r.err.npos);
    };
    if (mode=="observe" || mode=="observe-lease" || mode=="observe-lock" || mode=="observe-conflict") {
        auto archive=root/"recordings", dir=archive/"run-00000003";
        setenv("CAMERA_STORAGE","local",1);
        setenv("CAMERA_RETENTION_ROOT",archive.c_str(),1);
        setenv("TEST_GUARD_CASE","observe",1);
        prepare(dir,0);
        int held=-1;
        if (mode!="observe") {
            auto old=archive/"run-00000001";
            prepare(old,0);
            std::ofstream(old/".camera-retention-v1")<<"";
            if (mode!="observe-lock") std::ofstream(old/"event-001.part")<<"unfinished";
            if (mode=="observe-conflict") fs::create_directory(old/".jobs/event-001.lock");
            else {
                held=open((old/".jobs/event-001.lock").c_str(),O_CREAT|O_RDONLY|O_CLOEXEC,0600);
                assert(held>=0 && !flock(held,LOCK_EX|LOCK_NB));
            }
        }
        int owner=spawn(cmd(dir));
        for (int i=0;i<200 && !fs::exists(dir/"started");++i) usleep(20000);
        assert(owner>0 && fs::exists(dir/"started"));
        // A normal one-second scan cannot certify a previously failed audit.
        if (mode=="observe-conflict") usleep(1500000);
        auto r=run({service.parent_path()/"camera_health",std::to_string(owner)},5);
        std::cout<<mode<<" rc="<<r.status<<" "<<r.out<<std::flush;
        assert(!kill(owner,SIGTERM));
        int status=0;
        assert(waitpid(owner,&status,0)==owner && status_code(status)==(mode=="observe-conflict" ? 1 : 0));
        if (held>=0) close(held);
        auto report=parse_json(r.out);
        assert(report.at("recording_path").boolean && report.at("detector").boolean);
        assert(report.at("archive_clean").boolean==(mode=="observe"));
        assert(r.status==(mode=="observe" ? 0 : 1));
        return;
    }
    if (mode=="guarded" || mode=="guarded-damage" || mode=="guarded-orphan" ||
        mode=="guarded-lease" || mode=="guarded-enrollment" || mode=="guarded-retiring" ||
        mode=="guarded-lock" || mode=="guarded-temp" || mode=="guarded-retiretmp" ||
        mode=="guarded-historical" || mode=="guarded-budget" || mode=="guarded-budgetbad" ||
        mode=="guarded-epoch") {
        auto archive=root/"recordings";
        setenv("CAMERA_STORAGE","local",1);
        setenv("CAMERA_RETENTION_ROOT",archive.c_str(),1);
        unsigned n=0;
        auto trial=[&](const char *name,int expected) {
            char run_name[32];
            snprintf(run_name,sizeof run_name,"run-%08u",++n);
            auto dir=archive/run_name;
            prepare(dir,0);
            int held=-1;
            if (!strcmp(name,"temp")) std::ofstream(dir/".jobs/event-001.raw.tmp")<<"torn";
            if (!strcmp(name,"retiretmp")) std::ofstream(dir/".jobs/event-001.retire.tmp")<<"torn";
            if (!strcmp(name,"historical")) {
                std::ofstream(dir/".jobs/event-001.lock")<<"";
                std::ofstream(dir/".jobs/event-001.failure-hold")<<"prior";
            }
            if (!strcmp(name,"lease") || !strcmp(name,"lock")) {
                if (!strcmp(name,"lease")) std::ofstream(dir/"event-001.part")<<"unfinished";
                held=open((dir/".jobs/event-001.lock").c_str(),O_CREAT|O_RDONLY|O_CLOEXEC,0600);
                assert(held>=0 && !flock(held,LOCK_EX|LOCK_NB));
            }
            setenv("TEST_GUARD_CASE",name,1);
            auto r=run(cmd(dir),10);
            if (held>=0) close(held);
            std::cout<<name<<" rc="<<r.status<<"\n"<<r.err<<std::flush;
            assert(r.status==expected);
            assert((r.err.find("guarded retry")!=r.err.npos)==(expected==75));
            assert(fs::exists(dir/"term"));
            if (expected==75) {
                int stopped_pid=std::stoi(read(dir/"started"));
                assert(kill(stopped_pid,0)<0 && errno==ESRCH);
            }
        };
        if (mode=="guarded-budget" || mode=="guarded-budgetbad") {
            setenv("CAMERA_RECOVERY","guarded",1);
            if (mode=="guarded-budgetbad") {
                fs::create_directories(archive/".camera-retry-1");
                trial("clean",1);
                assert(!fs::exists(archive/".camera-retry-2"));
            } else {
                trial("clean",75);
                trial("clean",75);
                trial("clean",1);
                assert(fs::is_regular_file(archive/".camera-retry-1"));
                assert(fs::is_regular_file(archive/".camera-retry-2"));
                trial("stop",0);
            }
            return;
        }
        if (mode!="guarded") {
            setenv("CAMERA_RECOVERY","guarded",1);
            trial(mode.substr(8).c_str(),mode=="guarded-historical" ? 75 : 1);
            return;
        }
        unsetenv("CAMERA_RECOVERY");
        trial("default",1);
        setenv("CAMERA_RECOVERY","guarded",1);
        trial("clean",75);
        trial("stop",0);
        for (auto name:{"startup","disk","ownership","nonzero","no-final","unsealed","writer"})
            trial(name,1);
        trial("clean",75);
        trial("marker",1);
        assert(fs::exists(root/".needs-maintenance"));
        std::cout<<"PASS guarded exit is opt-in, clean shutdown only, no implicit relaunch\n";
        return;
    }
    if (mode=="baseline") {
        prepare(root/"baseline",40);
        check(root/"baseline",1,"capacity exceeded");
        return;
    }
    if (mode=="real") {
        fs::copy_file(service.parent_path()/"camera_delivery",root/"camera_delivery",fs::copy_options::overwrite_existing);
        prepare(root/"real",33,read(service.parent_path()/"queue.h264"));
        check(root/"real",0,"delivered=33 ");
        assert(!fs::exists(root/"real/term"));
        int done=0;
        for (auto& f:fs::directory_iterator(root/"real"))
            if (f.path().filename().string().find(".delivery.json")!=std::string::npos) {
                assert(read(f.path()).find("\"complete\"")!=std::string::npos);
                ++done;
            }
        assert(done==33);
        std::cout<<"PASS real consumer 33 complete, last from prepared, no recorder TERM\n";
        return;
    }
    prepare(root/"load",40);
    check(root/"load",0,"peak=32 delivered=40");
    assert(!fs::exists(root/"load/term") && fs::exists(root/"load/event-033.delivery.json"));
    std::cout<<"PASS 40 jobs including disk overflow without recorder TERM\n";
    prepare(root/"transient",1);
    check(root/"transient",0,"delivered=1 retries=1");
    prepare(root/"permanent",1);
    check(root/"permanent",1,"retries=0 errors=1");
    assert(fs::exists(root/"permanent/.jobs/event-001.hold"));
    check(root/"permanent",1,"delivered=0 retries=0 errors=0");
    assert(read(root/"permanent/attempt")=="event-001\n");
    std::cout<<"PASS temporary retry, permanent hold survives restart\n";
    prepare(root/"timeout",1);
    check(root/"timeout",0,"delivered=1 retries=1");
    int pid=std::stoi(read(root/"timeout/child"));
    assert(kill(pid,0)<0 && errno==ESRCH && !fs::exists(root/"timeout/term"));
    std::cout<<"PASS timeout reaped delivery group before retry\n";
    prepare(root/"pressure",0);
    check(root/"pressure",0,"writer admission=2");
    assert(fs::exists(root/"pressure/paused") && fs::exists(root/"pressure/resumed"));
    prepare(root/"budget",1);
    auto sparse=root/"budget/event-001.h264";
    std::ofstream(sparse)<<"x";
    fs::resize_file(sparse,1025ull*1024*1024);
    check(root/"budget",0,"admission_block=1");
    assert(read(root/"budget/paused")=="1" && fs::exists(root/"budget/resumed"));
    std::cout<<"PASS backlog byte limit paused new segments then resumed\n";
    prepare(root/"stall",0);
    check(root/"stall",1,"progress timeout");
    assert(fs::exists(root/"stall/term"));
    std::cout<<"PASS repeated snapshots cannot refresh completion, writer resumes\n";
    auto archive=root/"recordings";
    auto old=archive/"run-00000001", current=archive/"run-00000002";
    prepare(old,2);
    std::ofstream(old/".camera-retention-v1")<<"";
    fs::create_directory(current);
    setenv("CAMERA_STORAGE","local",1);
    setenv("CAMERA_RETENTION_ROOT",archive.c_str(),1);
    check(current,0,"delivered=2 ");
    unsetenv("CAMERA_STORAGE");
    unsetenv("CAMERA_RETENTION_ROOT");
    assert(fs::exists(old/"event-002.delivery.json"));
    std::cout<<"PASS managed restart found previous enrolled run\n";
    fs::rename(archive,root/"prior-managed-test");
    auto audit_root=root/"recordings", damaged=audit_root/"run-00000001";
    fs::create_directories(damaged);
    std::ofstream(damaged/".camera-retention-v1")<<"";
    std::ofstream(damaged/"event-001.delivery.json")<<"";
    auto monitored=audit_root/"run-00000003";
    prepare(monitored,0);
    setenv("CAMERA_STORAGE","local",1);
    setenv("CAMERA_RETENTION_ROOT",audit_root.c_str(),1);
    int observed=spawn(cmd(monitored));
    unsetenv("CAMERA_STORAGE");
    unsetenv("CAMERA_RETENTION_ROOT");
    for (int i=0;i<200 && !fs::exists(monitored/"started");++i) usleep(20000);
    assert(fs::exists(monitored/"started"));
    status_v2::Snapshot view{};
    assert(status_v2::read_local(observed,view) && view.frame.serial && view.frame.completed);
    ++view.schema_version;
    assert(!status_v2::valid(view,observed));
    --view.schema_version;
    --view.length;
    assert(!status_v2::valid(view,observed));
    ++view.length;
    assert(!status_v2::valid(view,getpid()));
    sockaddr_un a{};
    auto old_len=status_v2::address(a,observed,1);
    int legacy=status_v2::endpoint();
    assert(!connect(legacy,reinterpret_cast<sockaddr*>(&a),old_len));
    pollfd old_poll{legacy,POLLIN,0};
    status_v2::Snapshot prefix{};
    assert(poll(&old_poll,1,1000)>0 && recv(legacy,&prefix,sizeof prefix,MSG_TRUNC)==464);
    assert(prefix.schema_version==1 && prefix.length==464 && prefix.owner==observed &&
           prefix.frame.version==1 && prefix.frame.size==368 && prefix.frame.completed);
    close(legacy);
    int v2=status_v2::endpoint();
    auto l2=status_v2::address(a,observed,2);
    assert(!connect(v2,reinterpret_cast<sockaddr*>(&a),l2));
    pollfd p2{v2,POLLIN,0};
    assert(poll(&p2,1,1000)>0 && recv(v2,&prefix,sizeof prefix,MSG_TRUNC)==480);
    assert(prefix.schema_version==2 && prefix.length==480 && prefix.frame.version==2 && prefix.frame.size==384);
    close(v2);
    int v4=status_v2::endpoint();
    auto l4=status_v2::address(a,observed,4);
    assert(!connect(v4,reinterpret_cast<sockaddr*>(&a),l4));
    pollfd p4{v4,POLLIN,0};
    status_v2::Extended ext{};
    assert(poll(&p4,1,1000)>0 && recv(v4,&ext,sizeof ext,MSG_TRUNC)==616);
    assert(ext.base.schema_version==4 && ext.base.length==616 &&
           ext.base.frame.version==3 && ext.base.frame.size==448 &&
           ext.base.owner==observed && ext.archive.audited_ns>0 &&
           ext.archive.audited_ns<=ext.base.now_ns && ext.archive.invalid_receipts==1 &&
           !ext.base.pending && !ext.base.conflicts);
    std::cout<<"PASS v4 managed audit and unchanged v1/v2/v3 readers\n";
    close(v4);
    auto len=status_v2::address(a,observed);
    int slow=status_v2::endpoint();
    assert(!connect(slow,reinterpret_cast<sockaddr*>(&a),len));
    assert(!status_v2::peer(slow,getpid()));
    auto query=std::vector<std::string>{service.parent_path()/"rkcammon","--supervisor",
                                       std::to_string(observed),"--count","2"};
    auto rows=run(query,4);
    assert(!rows.status);
    auto cut=rows.out.find('\n');
    assert(cut!=rows.out.npos);
    auto a1=parse_json(rows.out.substr(0,cut)), a2=parse_json(rows.out.substr(cut+1));
    assert(a1.at("schema_version").number()==3 && a1.at("owner").number()==observed &&
           a2.at("frame").at("completed").number()>a1.at("frame").at("completed").number());
    const auto& frame=a2.at("frame");
    const auto& age=frame.at("result_age");
    assert(frame.at("stale").number()==3 && age.at("src_to_ready_ns").number()==52429440 &&
           age.at("src_to_accept_ns").number()==53480024 && age.at("ready_to_accept_ns").number()==1050584);
    std::cout<<"PASS v1 prefix and v2 matched result ages via supervisor JSON\n";
    close(slow);
    assert(!kill(observed,SIGTERM));
    int result=0;
    assert(waitpid(observed,&result,0)==observed && status_code(result)==0);
    assert(run(query,2).status==1);
    std::cout<<"PASS status version, length, pid, unread client, JSON progress and exit\n";
    auto grace=root/"grace";
    prepare(grace,1);
    int svc=spawn(cmd(grace));
    for (int i=0;i<200 && !fs::exists(grace/"attempt");++i) usleep(20000);
    assert(svc>0 && fs::exists(grace/"attempt"));
    prepare(root/"quick",0);
    check(root/"quick",1,"already owns capture");
    assert(!kill(svc,SIGTERM));
    int st;
    assert(waitpid(svc,&st,0)==svc && status_code(st)==0);
    assert(fs::exists(grace/"term") && fs::exists(grace/"event-001.delivery.json"));
    std::cout<<"PASS duplicate rejected, SIGTERM drained in-flight delivery\n";
    prepare(root/"blocked",0);
    assert(!prctl(PR_SET_CHILD_SUBREAPER,1));
    check(root/"blocked",1,"needs maintenance");
    int blocked=std::stoi(read(root/"blocked/started"));
    assert(waitpid(blocked,&st,0)==blocked && status_code(st)==0);
    check(root/"quick",1,"launch blocked");
    std::cout<<"PASS unreleased recorder prevents new instance\n";
}
}
int main(int argc,char **argv) {
    auto program=fs::path(argv[0]).filename();
    if (program=="evrec") return producer(argv[1]);
    if (program=="camera_delivery") return deliver(argv[1]);
    if (program=="camera_retention") return 0;
    assert(argc==3);
    umask(0077);
    unsetenv("CAMERA_RETENTION_ROOT");
    unsetenv("CAMERA_RECOVERY");
    unsetenv("TEST_GUARD_CASE");
    wire();
    char folder[]="/tmp/supervisor-XXXXXX";
    assert(mkdtemp(folder));
    std::cout<<"fixture="<<folder<<std::endl;
    exercise(folder,fs::absolute(argv[1]),argv[2]);
    fs::remove_all(folder);
}
