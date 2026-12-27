#define _GNU_SOURCE
#include "src/detect/acceptance.h"
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <assert.h>
#include <poll.h>
int main(int argc,char **argv)
{
    assert(argc==12);
    int pair[2],logpipe[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,pair) && !pipe(logpipe));
    int hold=atoi(getenv("RO3_SEND_AT"));
    int closed=atoi(argv[5]);
    int armed=hold>0 && !strcmp(argv[2],"2") && !strcmp(argv[3],"/dev/video6");
    pid_t kid=fork();
    assert(kid>=0);
    if (!kid) {
        alarm(5);
        close(pair[0]); close(logpipe[0]);
        assert(dup2(pair[1],3)==3 && dup2(logpipe[1],2)==2);
        assert(signal(SIGTERM,SIG_IGN)!=SIG_ERR);
        struct side_packet p={.generation=2,.serial=105,.driver_seq=201};
        assert(send(3,&p,sizeof(p),MSG_NOSIGNAL|MSG_DONTWAIT)==sizeof(p));
        p.serial=hold ? hold : 320; p.driver_seq=645;
        ssize_t n=send(3,&p,sizeof(p),MSG_NOSIGNAL|MSG_DONTWAIT);
        int ok=(armed && closed) ? n<0 && errno==EPIPE : n==sizeof(p);
        _exit(ok ? 0 : 1);
    }
    alarm(6);
    close(pair[1]);close(logpipe[1]);
    struct pollfd q={.fd=pair[0],.events=POLLIN};
    struct side_packet val;
    assert(poll(&q,1,2500)==1 && recv(pair[0],&val,sizeof(val),0)==sizeof(val) && val.serial==105);
    FILE *f=fdopen(logpipe[0],"r"); assert(f);
    char line[320];
    if (armed) {
        assert(fgets(line,sizeof(line),f) && strstr(line,"ro3 hold "));
        if(closed) close(pair[0]);
        else assert(!shutdown(pair[0],SHUT_WR));
        assert(!kill(kid,SIGTERM));
        assert(fgets(line,sizeof(line),f) && strstr(line,"hold=1 ") && strstr(line,"eof=0 "));
        fputs(line,stdout);
    }
    int st;
    assert(waitpid(kid,&st,0)==kid && WIFEXITED(st) && !WEXITSTATUS(st));
    assert(!fgets(line,sizeof(line),f));
    assert(!fclose(f));
    if (!(closed && armed)) {
        assert(recv(pair[0],&val,sizeof(val),0)==sizeof(val) && val.driver_seq==645);
        close(pair[0]);
    }
    printf("PASS actual send, armed=%d hold=%d closed=%d gen=%s path=%s\n",armed,hold,closed,argv[2],argv[3]);
}
