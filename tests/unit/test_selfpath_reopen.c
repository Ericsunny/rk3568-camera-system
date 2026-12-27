#define _GNU_SOURCE
#include "../../src/detect/selfpath.h"
#include "../../src/detect/release.h"
#include "../../src/resource/monotonic.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum scenario { RELEASE, EXIT_ERROR, STALE, TRUNCATED, OVERSIZED, BAD_TIME, NO_ACK, HANGUP, STUCK };
static unsigned resets;
static void reset(void) { ++resets; }

/* Real seqpacket and process. The pipe keeps cleanup in flight until
 * the recorder has demonstrated that it is free to reopen capture. */
static void peer(int fd, int gate, enum scenario mode)
{
    alarm(4);
    assert(signal(SIGTERM,SIG_IGN)!=SIG_ERR);
    assert(send(fd,"R",1,MSG_NOSIGNAL)==1);
    struct side_release req;
    ssize_t size=recv(fd,&req,sizeof(req),MSG_TRUNC);
    if (!size) _exit(0); /* Ordinary synchronous shutdown. */
    assert(size==sizeof(req) && req.kind==SIDE_RELEASE_REQUEST && req.generation==8);
    if (mode==HANGUP) _exit(0);
    if (mode==STUCK) for (;;) pause();
    struct side_packet late={.generation=8,.driver_seq=72};
    assert(send(fd,&late,sizeof(late),MSG_NOSIGNAL)==sizeof(late));
    struct side_release ack={SIDE_CAPTURE_RELEASED,mode==STALE ? 7 : 8,ep_now(),0};
    ack.end_ns=mode==BAD_TIME ? 1 : ep_now();
    if (mode==OVERSIZED) {
        struct { struct side_release release; uint64_t extra; } packet={ack,0};
        assert(send(fd,&packet,sizeof(packet),MSG_NOSIGNAL)==sizeof(packet));
    } else if (mode!=NO_ACK) {
        size_t n=sizeof(ack)-(mode==TRUNCATED);
        assert(send(fd,&ack,n,MSG_NOSIGNAL)==(ssize_t)n);
    }
    char byte;
    if (mode==RELEASE || mode==EXIT_ERROR)
        assert(read(gate,&byte,1)==1 && byte=='M');
    else
        assert(recv(fd,&byte,1,0)==0);
    _exit(mode==EXIT_ERROR ? 19 : 0);
}

static void exercise(enum scenario mode, int observe)
{
    int pair[2],gate[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair) && !pipe(gate));
    pid_t child=fork();
    assert(child>=0);
    if (!child) {
        close(pair[0]); close(gate[1]);
        peer(pair[1],gate[0],mode);
    }
    close(pair[1]); close(gate[0]);
    char ready;
    assert(recv(pair[0],&ready,1,0)==1 && ready=='R');
    struct side_session s={.pid=child,.fd=pair[0],.generation=8,.online=1,.pending=1};
    struct side_config cfg={.reset=reset,.plan.observe=observe};
    resets=0;
    int rc=selfpath_prepare_reopen(&s,&cfg);
    assert(s.fd<0 && !s.pending && !s.online && resets && s.generation==8);
    if (mode==RELEASE || mode==EXIT_ERROR) {
        assert(!rc && s.pid==child && waitpid(child,NULL,WNOHANG)==0);
        assert(write(gate[1],"M",1)==1);
        rc=selfpath_stop(&s,&cfg);
    }
    assert(!s.pid);
    int failed=observe && (mode==EXIT_ERROR || mode==STUCK);
    assert((rc!=0)==failed && s.worker_fault==failed);
    assert(waitpid(child,NULL,WNOHANG)<0 && errno==ECHILD);
    close(gate[1]);
}

/* Put the stop strictly between the worker's last stopping check and
 * its nonblocking send. The worker has already returned its camera slot.
 * A final result may be discarded, but teardown must not break its send. */
static void final_send(int cleanup_error)
{
    int pair[2], result[2], status;
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair) && !pipe(result));
    pid_t child=fork();
    assert(child>=0);
    if (!child) {
        close(pair[0]);
        close(result[0]);
        alarm(3);
        assert(signal(SIGTERM,SIG_IGN)!=SIG_ERR);
        struct side_packet late={.generation=2,.driver_seq=645};
        assert(send(pair[1],"R",1,MSG_NOSIGNAL)==1);
        char byte;
        assert(recv(pair[1],&byte,1,0)==0);
        ssize_t n=send(pair[1],&late,sizeof(late),MSG_DONTWAIT|MSG_NOSIGNAL);
        int err=n<0 ? errno : n==sizeof(late) ? 0 : EIO;
        assert(write(result[1],&err,sizeof(err))==sizeof(err));
        _exit(err || cleanup_error);
    }
    close(pair[1]);
    close(result[1]);
    char ready;
    assert(recv(pair[0],&ready,1,0)==1 && ready=='R');
    struct side_session s={.pid=child,.fd=pair[0],.generation=2,.online=1,.pending=1};
    struct side_config cfg={.reset=reset,.plan.observe=1};
    resets=0;
    int rc=selfpath_stop(&s,&cfg), err=-1;
    assert(read(result[0],&err,sizeof(err))==sizeof(err));
    close(result[0]);
    fprintf(stderr,"final send errno=%d cleanup_error=%d stop_rc=%d worker_fault=%d\n",
            err,cleanup_error,rc,s.worker_fault);
    assert(!err && (rc!=0)==cleanup_error && s.worker_fault==cleanup_error);
    assert(s.fd==-1 && !s.pid && !s.online && !s.pending && resets==1);
    assert(fcntl(pair[0],F_GETFD)<0 && errno==EBADF);
    assert(waitpid(child,&status,WNOHANG)<0 && errno==ECHILD);
}

int main(void)
{
    alarm(12);
    final_send(0);
    final_send(1);
    puts("PASS final send survives stop, real cleanup failure propagates, channel and PID released");
    for (int mode=RELEASE;mode<=STUCK;++mode) exercise(mode,1);
    exercise(EXIT_ERROR,0);
    exercise(STUCK,0);
    struct side_session s={.fd=-1};
    struct side_config cfg={.reset=reset};
    assert(!selfpath_prepare_reopen(&s,&cfg) && !s.pid);
    puts("PASS early release with cleanup held, late packet ignored, old PID reaped before reuse");
    puts("PASS sync fallback on stale/short/long/bad-time/no ACK/EOF, hung and failed children detected");
}
