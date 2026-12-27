/* Standalone lab library. Only a validated, generation-2 private worker
 * may block one selected result. No substitution of send or its errno. */
#define _GNU_SOURCE
#include "src/detect/acceptance.h"
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <dlfcn.h>

static ssize_t (*real_send)(int,const void *,size_t,int);
static int target=-1;
static unsigned long long mono(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) _exit(120);
    return (unsigned long long)t.tv_sec*1000000000+t.tv_nsec;
}
__attribute__((constructor))
static void scope(int argc, char **v, char **env)
{
    (void)env;
    real_send=dlsym(RTLD_NEXT,"send");
    if (!real_send) _exit(121);
    const char *t=getenv("RO3_SEND_AT");
    if (!t || argc!=12 || strcmp(v[1],"--selfpath-worker") || strcmp(v[2],"2") ||
        strcmp(v[3],"/dev/video6") || strcmp(v[8],"contiguous") ||
        strcmp(v[9],"latest15") || strcmp(v[10],"sdk") || strcmp(v[11],"full")) return;
    if (strcmp(t,"0") && strcmp(t,"110") && strcmp(t,"320")) return;
    target=atoi(t);
    dprintf(2,"ro3 worker pid=%ld gen=2 at=%d bytes=%zu\n",(long)getpid(),target,sizeof(struct side_packet));
}
ssize_t send(int fd,const void *data,size_t len,int flags)
{
    if (!real_send) return sendto(fd,data,len,flags,NULL,0);
    if (target<0 || fd!=3 || flags!=(MSG_NOSIGNAL|MSG_DONTWAIT) || len!=sizeof(struct side_packet))
        return real_send(fd,data,len,flags);
    int saved=errno;
    struct side_packet item;
    memcpy(&item,data,sizeof(item));
    if (item.generation!=2) return real_send(fd,data,len,flags);
    int controlled=target && item.serial==(uint64_t)target;
    int eof=-9,seen=0;
    unsigned long long begin=0;
    if (controlled) {
        begin=mono();
        dprintf(2,"ro3 hold pid=%ld seq=%u serial=%llu ns=%llu\n",(long)getpid(),
            item.driver_seq,(unsigned long long)item.serial,begin);
        struct pollfd p={.fd=fd,.events=POLLIN};
        while (mono()-begin<1800000000ULL) {
            int n=poll(&p,1,100);
            if (!n || (n<0 && errno==EINTR)) continue;
            if (n>0) {
                char b;
                seen=p.revents;
                eof=(int)recv(fd,&b,1,MSG_PEEK|MSG_DONTWAIT);
                if (eof<0) eof=-errno;
            }
            break;
        }
    }
    errno=saved;
    ssize_t rc=real_send(fd,data,len,flags);
    int err=errno;
    if (controlled || rc!=(ssize_t)len)
        dprintf(2,"ro3 send pid=%ld seq=%u serial=%llu ns=%llu hold=%d poll=%d eof=%d rc=%zd errno=%d\n",
            (long)getpid(),item.driver_seq,(unsigned long long)item.serial,mono(),controlled,seen,eof,
            rc,rc<0 ? err : 0);
    errno=err;
    return rc;
}
