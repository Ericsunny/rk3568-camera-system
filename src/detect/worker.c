#define _GNU_SOURCE
#include "worker.h"
#include "release.h"
#include "selection.h"
#include "../resource/monotonic.h"
#include "../config/recorder_options.h"
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* This is the private child process, before any SDK starts threads.
 * Never call capture/SDK cleanup from an asynchronous signal handler. */
static volatile sig_atomic_t stopping;
static void request_stop(int sig)
{
    (void)sig;
    stopping=1;
}

struct sample {
    struct v4l2_buffer b;
    struct v4l2_plane plane;
    uint64_t driver_ns, dq_ns;
};
struct sampler {
    enum side_mode mode;
    uint32_t last, generation;
    struct side_phase phase;
    uint64_t dq, q, breaks, skipped;
};

/* Report at the failing call, before release or SDK cleanup can change
 * errno. Only syscall failures have an errno. Never log in the handler. */
static int failed(const struct sampler *s, const char *stage, int rc, int error)
{
    fprintf(stderr,"selfpath failure gen=%u pid=%ld stage=%s rc=%d errno=%d stopping=%d dq=%llu q=%llu\n",
            s->generation,(long)getpid(),stage,rc,error,(int)stopping,
            (unsigned long long)s->dq,(unsigned long long)s->q);
    return -1;
}

/* Always use two separate plane descriptors. A new DQ must not overwrite
 * the descriptor needed to return the previous slot. */
static int take(struct capture_session *c,struct sampler *s,struct sample *a)
{
    *a=(struct sample){0};
    a->b=(struct v4l2_buffer){.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .memory=V4L2_MEMORY_DMABUF,.length=1,.m.planes=&a->plane};
    int rc=c->io(c->fd,VIDIOC_DQBUF,&a->b);
    if (rc) return errno==EAGAIN ? 0 : failed(s,"dqbuf",rc,errno);
    a->dq_ns=ep_now();
    if (capture_take(c,&a->b,1)) return failed(s,"take",-1,0);
    a->driver_ns=(uint64_t)a->b.timestamp.tv_sec*1000000000 + a->b.timestamp.tv_usec*1000ULL;
    if (s->dq && a->b.sequence!=s->last+1u) ++s->breaks;
    s->last=a->b.sequence;
    ++s->dq;
    return 1;
}

static int skip(struct capture_session *c,struct sampler *s,struct sample *a)
{
    if (capture_requeue(c,&a->b)) return failed(s,"skip_qbuf",-1,errno);
    ++s->q;
    ++s->skipped;
    return 0;
}

/* Return 1 with exactly one owned input, 0 with none, or -1 for session
 * teardown. Bound a drain even if the ISP refills each released slot. */
static int select_frame(struct capture_session *c,struct sampler *s,struct sample pair[2],
                        struct sample **selected)
{
    struct sample *a=pair;
    int rc=take(c,s,a);
    if (rc<=0) return rc;
    if (side_drain(s->mode)) {
        for (int i=1;i<c->nbufs;++i) {
            struct sample *next=&pair[i&1];
            rc=take(c,s,next);
            if (rc<0) return -1;
            if (!rc) break;
            if (skip(c,s,a)) return -1;
            a=next;
        }
    }
    int fixed=s->phase.fixed;
    if (!side_keep(&s->phase,s->mode,a->b.sequence,a->driver_ns,a->dq_ns))
        return skip(c,s,a);
    if (!fixed && s->phase.fixed)
        fprintf(stderr,"latest15 gen=%u phase=%u\n",s->generation,s->phase.parity);
    *selected=a;
    return 1;
}

int selfpath_worker(int argc, char **av, const struct worker_ops *ops)
{
    if (argc!=9 && argc!=10 && argc!=12) return 1;
    struct sampler sampler={.mode=side_parse(argc==9 ? NULL : av[9])};
    struct side_plan plan={.observe=argc==12};
    if (plan.observe && (!parse_backend(av[10],&plan.inference.backend) ||
                         !parse_mean(av[11],&plan.inference.mean))) return 1;
    if (sampler.mode==SIDE_INVALID ||
        !side_plan_allowed(&plan,sampler.mode,1,!strcmp(av[8],"contiguous"))) return 1;
    if (!recorder_uint(av[2],1,INT_MAX) || !recorder_uint(av[7],1,INT_MAX) ||
        !recorder_number("--det-score",av[5]) || !recorder_number("--obj-thresh",av[6]) ||
        (strcmp(av[8],"contiguous") && strcmp(av[8],"reference"))) return 1;
    unsigned generation = (unsigned)strtoul(av[2],NULL,10);
    sampler.generation=generation;
    pid_t parent = (pid_t)strtol(av[7],NULL,10);
    struct sigaction on_stop={.sa_handler=request_stop,.sa_flags=SA_RESTART};
    sigemptyset(&on_stop.sa_mask);
    if (sigaction(SIGTERM,&on_stop,NULL) || prctl(PR_SET_PDEATHSIG,SIGTERM) ||
        getppid()!=parent) return 1;
    DIR *dir=opendir("/proc/self/fd");
    if (!dir) return 1;
    struct dirent *entry;
    while ((entry=readdir(dir))) {
        int fd=atoi(entry->d_name);
        if (fd>3 && fd!=dirfd(dir)) close(fd);
    }
    closedir(dir);
    struct side_config cfg={.device=av[3],.model=av[4],.score=strtof(av[5],NULL),
        .object_threshold=strtof(av[6],NULL),.contiguous=!strcmp(av[8],"contiguous"),.plan=plan};
    struct capture_session c={.fd=-1};
    const char *scan=av[8];
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (cfg.contiguous) scan="neon";
#endif
    fprintf(stderr,"selfpath worker scan=%s policy=%s\n",scan,side_name(sampler.mode));
    uint64_t serial=0,lost=0;
    if (stopping) return 0;
    int init_rc=ops->init(&cfg);
    if (init_rc) { failed(&sampler,"init",init_rc,0); return 1; }
    if (stopping) return 0;
    if (capture_open(&c,cfg.device,640,360,4,1,0,ops->io)) {
        failed(&sampler,"capture_open",-1,0);
        return 1;
    }
    int status=1;
    while (c.w==640 && c.h==360) {
        /* A final stop sends EOF. Recovery sends a release request.
         * Both must wake a poll racing with SIGTERM. */
        struct pollfd p[2]={{.fd=c.fd,.events=POLLIN},{.fd=3,.events=POLLIN}};
        struct sample pair[2], *a=NULL;
        if (stopping) { status=0; break; }
        int n=poll(p,2,1000);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) { failed(&sampler,"poll",n,n<0 ? errno : 0); break; }
        if (p[1].revents&POLLNVAL) { failed(&sampler,"channel",p[1].revents,0); break; }
        if (stopping || (p[1].revents&(POLLHUP|POLLIN))) { status=0; break; }
        if (p[1].revents) { failed(&sampler,"channel",p[1].revents,0); break; }
        if (!(p[0].revents&POLLIN) || (p[0].revents&(POLLERR|POLLHUP|POLLNVAL))) {
            failed(&sampler,"device",p[0].revents,0);
            break;
        }
        int rc=select_frame(&c,&sampler,pair,&a);
        if (rc<0) break;
        if (!rc) continue;
        if (stopping) {
            if (capture_requeue(&c,&a->b)) failed(&sampler,"stop_qbuf",-1,errno);
            else status=0;
            break;
        }
        struct side_packet msg={.generation=generation,.driver_seq=a->b.sequence,
            .driver_ns=a->driver_ns,.dq_ns=a->dq_ns,.skipped=sampler.skipped,.breaks=sampler.breaks,
            .dq_total=sampler.dq,.serial=++serial,.send_lost=lost};
        sampler.skipped=0;
        unsigned index=a->b.index;
        int fd=mpp_buffer_get_fd(c.input[index]);
        if (fd<0) { failed(&sampler,"input_fd",fd,0); break; }
        rc=ops->scale(c.map[index],c.w,c.h,c.stride,fd);
        if (rc) { failed(&sampler,"scale",rc,0); break; }
        msg.scale_ns=ep_now();
        if (capture_requeue(&c,&a->b)) { failed(&sampler,"qbuf",-1,errno); break; }
        msg.q_total=++sampler.q;
        msg.qbuf_ns=ep_now();
        if (stopping) { status=0; break; }
        rc=ops->infer(&msg.detection);
        if (rc) { failed(&sampler,"infer",rc,0); break; }
        if (stopping) { status=0; break; }
        msg.ready_ns=ep_now();
        struct timespec cpu;
        if (!clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&cpu))
            msg.cpu_ns=(uint64_t)cpu.tv_sec*1000000000+cpu.tv_nsec;
        ssize_t sent=send(3,&msg,sizeof(msg),MSG_NOSIGNAL|MSG_DONTWAIT);
        if (sent<0 && errno==EAGAIN) ++lost;
        else if (sent!=sizeof(msg)) {
            failed(&sampler,"send",(int)sent,sent<0 ? errno : 0);
            break;
        }
    }
    if (c.w!=640 || c.h!=360) failed(&sampler,"size",-1,0);
    /* Only a successful stop can hand off capture before SDK destruction.
     * A regular stop, a stale command or a failed send needs no retry:
     * the parent will wait for process exit instead. */
    struct side_release request;
    int requested=!status &&
        recv(3,&request,sizeof(request),MSG_TRUNC|MSG_DONTWAIT)==sizeof(request) &&
        request.kind==SIDE_RELEASE_REQUEST && request.generation==generation;
    for (int i=0;i<c.nbufs;++i) {
        if (c.slots[i].owner!=DRIVER && !status) {
            fprintf(stderr,"selfpath failure gen=%u pid=%ld stage=owner rc=-1 errno=0 slot=%d owner=%d\n",
                    generation,(long)getpid(),i,(int)c.slots[i].owner);
            status=1;
        }
    }
    uint64_t begin=ep_now();
    if (capture_close(&c)) status=1;
    if (requested && !status) {
        const struct side_release ack={SIDE_CAPTURE_RELEASED,generation,begin,ep_now()};
        (void)send(3,&ack,sizeof(ack),MSG_DONTWAIT|MSG_NOSIGNAL);
    }
    return status;
}
