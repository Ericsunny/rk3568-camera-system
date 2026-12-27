// Same-uid, local status only. Never signal a service or open a camera device.
#include "../src/health/product.h"
#include <charconv>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {
const char *sample(pid_t owner, product::Observation& o) {
    sockaddr_un a{};
    auto len=status_v2::address(a,owner,4);
    camera::UniqueFd fd(status_v2::endpoint());
    pollfd p{fd.get(),POLLIN,0};
    if (fd.get()<0 || connect(fd.get(),reinterpret_cast<sockaddr*>(&a),len)) return "connect_failed";
    if (!status_v2::peer(fd.get(),owner)) return "peer_mismatch";
    if (poll(&p,1,600)<=0) return "poll_failed";
    if (recv(fd.get(),&o.data,sizeof o.data,MSG_TRUNC)!=sizeof o.data) return "invalid_packet";
    using namespace std::chrono;
    o.mono_ns=duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    o.wall_ns=duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    return product::invalid(o,owner);
}

int print(const product::Report& r) {
    int code=r.code();
    const char *state=code==0 ? "healthy" : code==1 ? "degraded" :
                      r.recovering ? "recovering" : "unavailable";
    std::cout<<std::boolalpha<<"{\"schema\":1,\"state\":\""<<state
             <<"\",\"reason\":\""<<r.reason()<<"\",\"comparable\":"<<r.comparable;
    if (r.comparable) {
        std::cout<<",\"capture\":"<<r.capture<<",\"detector\":"<<r.detector
                 <<",\"storage\":"<<r.storage<<",\"recording_path\":"<<r.recording
                 <<",\"auto_event_ready\":"<<(r.detector && r.recording && !r.cooldown)
                 <<",\"cooldown\":"<<r.cooldown
                 <<",\"archive_clean\":"<<r.archive<<",\"new_gap_or_refusal\":"<<r.gap
                 <<",\"wall_jump\":"<<r.clock_jump;
    }
    std::cout<<",\"wall_synchronized\":null}\n";
    return code;
}
}

int main(int argc,char **argv) {
    std::string s=argc==2 ? argv[1] : "";
    pid_t pid=0;
    auto end=s.data()+s.size();
    auto rc=std::from_chars(s.data(),end,pid);
    if (rc.ec!=std::errc() || rc.ptr!=end || pid<=0) {
        std::cerr<<"usage: camera_health SUPERVISOR_PID\n";
        return 2;
    }
    product::Observation a,b;
    product::Report failure;
    if (auto err=sample(pid,a)) { failure.unavailable_reason=err; return print(failure); }
    std::this_thread::sleep_for(std::chrono::milliseconds(750));
    if (auto err=sample(pid,b)) { failure.unavailable_reason=err; return print(failure); }
    return print(product::assess(a,b,pid));
}
