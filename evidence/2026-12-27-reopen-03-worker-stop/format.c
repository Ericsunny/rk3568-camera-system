/* Acceptance fixture for two dedicated evrec runs only. Normal A/B never loads this.
 * AArch64 Linux ioctl has three argument registers. The wrapper forwards the
 * untouched third register to libc, including scalar or unused arguments. */
#define _GNU_SOURCE
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/videodev2.h>
#if !defined(__aarch64__) && !defined(__x86_64__)
#error unsupported Linux ABI
#endif

static int (*next_call)(int, unsigned long, ...);
static int failures;
static pid_t owner;
static int sequence;
static const char *node;

__attribute__((constructor)) static void setup(int argc, char **av, char **env) {
    (void)env;
    next_call = dlsym(RTLD_NEXT, "ioctl");
    const char *s = getenv("REOPEN_FORMAT_FAILS");
    int count = s && (!strcmp(s,"1") || !strcmp(s,"2")) ? *s-'0' : 0;
    unsetenv("LD_PRELOAD");
    unsetenv("REOPEN_FORMAT_FAILS");
    int own=0, obs=0, budget=0, fault=0;
    for (int n=1;n<argc;n++) {
        if (!strcmp(av[n],"--selfpath-worker")) return;
        if (!strcmp(av[n],"--selfpath-observe")) obs++;
        if (n+1>=argc) continue;
        if (!strcmp(av[n],"--recover") && !strcmp(av[n+1],"2")) budget++;
        if (!strcmp(av[n],"--fault-sim") && (!strcmp(av[n+1],"dqbuf:120") || !strcmp(av[n+1],"dqbuf:121"))) fault++;
        if (!strcmp(av[n],"-d") && (!strcmp(av[n+1],"/dev/video5") || !strcmp(av[n+1],"/dev/zero"))) {
            node=av[n+1]; own++;
        }
    }
    if (own==1 && obs==1 && budget==1 && fault==1 && count && next_call) {
        owner=getpid(); failures=count;
        fprintf(stderr,"[format-fixture] enabled pid=%ld failures=%d\n",(long)owner,count);
    }
}

int fixture_call(int, unsigned long, unsigned long) __asm__("ioctl");
int fixture_call(int fd, unsigned long request, unsigned long arg) {
    if (request == VIDIOC_S_FMT && owner && getpid()==owner) {
        int saved=errno;
        char path[80], target[96];
        snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
        ssize_t len=readlink(path,target,sizeof(target)-1);
        if (len>0) {
            target[len]='\0';
            if (!strcmp(target,node)) {
                int seq=++sequence;
                int inject=seq>=2 && seq<=1+failures;
                siginfo_t si={0};
                int echild=waitid(P_ALL,0,&si,WEXITED|WNOHANG|WNOWAIT)<0 && errno==ECHILD;
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC,&ts);
                fprintf(stderr,"[format-fixture] pid=%ld index=%d echild=%d inject=%d ns=%lld\n",
                        (long)owner,seq,echild,inject,(long long)ts.tv_sec*1000000000LL+ts.tv_nsec);
                if (inject) { errno=EIO; return -1; }
            }
        }
        errno=saved;
    }
    if (next_call) return next_call(fd,request,arg);
    return (int)syscall(SYS_ioctl,fd,request,arg);
}
