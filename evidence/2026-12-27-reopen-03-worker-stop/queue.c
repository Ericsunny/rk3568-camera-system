/* Test the original stop path with unread data and backpressure, without a camera. */
#define _GNU_SOURCE
#include "src/detect/selfpath.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int resets;
static void forget(void) { ++resets; }

static void trial(int full, int observe)
{
    int sock[2], pipefd[2], bytes=4096, flags=MSG_DONTWAIT|MSG_NOSIGNAL;
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sock) && !pipe(pipefd));
    assert(!setsockopt(sock[1], SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)));
    pid_t pid=fork();
    assert(pid>=0);
    if (!pid) {
        alarm(3);
        close(pipefd[0]);
        close(sock[0]);
        assert(signal(SIGTERM,SIG_IGN)!=SIG_ERR);
        struct side_packet m={.generation=2, .driver_seq=645};
        int queued=0;
        do {
            ssize_t n=send(sock[1], &m, sizeof(m), flags);
            if (n<0 && errno==EAGAIN && full) break;
            assert(n==(ssize_t)sizeof(m) && ++queued<128);
        } while (full);
        assert(queued>0 && write(pipefd[1], &queued, sizeof(queued))==sizeof(queued));
        char byte;
        assert(recv(sock[1], &byte, 1, 0)==0);
        ssize_t rc=send(sock[1], &m, sizeof(m), flags);
        int report[2]={(int)rc,rc<0 ? errno : 0};
        assert(write(pipefd[1],report,sizeof(report))==sizeof(report));
        _exit(rc==(ssize_t)sizeof(m) || (rc<0 && report[1]==EAGAIN) ? 0 : 1);
    }
    close(pipefd[1]);
    close(sock[1]);
    int queued=0, result[2], status;
    assert(read(pipefd[0],&queued,sizeof(queued))==sizeof(queued));
    struct side_session s={.pid=pid,.fd=sock[0],.generation=2,.online=1,.pending=1};
    struct side_config cfg={.reset=forget,.plan.observe=observe};
    resets=0;
    int rc=selfpath_stop(&s,&cfg);
    assert(read(pipefd[0],result,sizeof(result))==sizeof(result));
    close(pipefd[0]);
    assert(!rc && !s.worker_fault && !s.pid && s.fd==-1 && !s.online && !s.pending && resets==1);
    assert(fcntl(sock[0],F_GETFD)<0 && errno==EBADF);
    assert(waitpid(pid,&status,WNOHANG)<0 && errno==ECHILD);
    assert(full ? result[0]==-1 && result[1]==EAGAIN :
           result[0]==(int)sizeof(struct side_packet) && result[1]==0);
    printf("PASS full=%d observe=%d queued=%d final_send=%d errno=%d stop=%d fault=%d reaped=1 closed=1\n",
           full,observe,queued,result[0],result[1],rc,s.worker_fault);
}
int main(void)
{
    alarm(12);
    for (int mode=0;mode<2;mode++)
        for (int full=0;full<2;full++) trial(full,mode);
    return 0;
}
