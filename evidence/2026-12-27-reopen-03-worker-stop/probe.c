#define _GNU_SOURCE
#include <stdlib.h>
#include "../../src/detect/worker.h"
#include <errno.h>
#include <stdio.h>
static int mode,fixed;
#include "../../src/resource/monotonic.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum scenario { NORMAL, OFFSET, SCALE_FAIL, REQUEUE_FAIL, INFER_FAIL,
                STOP_SCALE, STOP_INFER, STOP_CHANNEL, RECOVER, WRONG_GEN, STOP_FAIL, FREE_FAIL, POOL_FAIL,
                DRAIN, HALF, BUDGET, DROP_FAIL, BAD_NEXT, BOUND };
static enum scenario fault;
static unsigned taken, qmask, empty;
static int count, queued, scaled, inferred, released, done;
static unsigned char memory[4][640*360*3/2];

MPP_RET mpp_buffer_group_get(MppBufferGroup *g, MppBufferType t, MppBufferMode m,
                             const char *tag, const char *caller)
{ *g=(MppBufferGroup)&count; return MPP_OK; }
MPP_RET mpp_buffer_group_put(MppBufferGroup g)
{ assert(released==4); done=1; return mode==4 ? MPP_NOK : MPP_OK; }
MPP_RET mpp_buffer_get_with_tag(MppBufferGroup g, MppBuffer *b, size_t n,
                                const char *tag, const char *caller)
{ assert(n==sizeof(memory[0]) && count<4); *b=(MppBuffer)memory[count++]; return MPP_OK; }
MPP_RET mpp_buffer_put_with_caller(MppBuffer b, const char *caller)
{ assert(b==(MppBuffer)memory[released]); ++released; return MPP_OK; }
void *mpp_buffer_get_ptr_with_caller(MppBuffer b, const char *caller) { return b; }
int mpp_buffer_get_fd_with_caller(MppBuffer b, const char *caller) { return 55; }
size_t mpp_buffer_get_size_with_caller(MppBuffer b, const char *caller) { return sizeof(memory[0]); }

static int io(int fd,unsigned long cmd,void *arg)
{
    struct v4l2_buffer *b=arg;
    switch (cmd) {
    case VIDIOC_S_FMT: {
        struct v4l2_pix_format_mplane *p=&((struct v4l2_format *)arg)->fmt.pix_mp;
        assert(p->width==640 && p->height==360);
        p->num_planes=1;
        p->plane_fmt[0].bytesperline=640;
        p->plane_fmt[0].sizeimage=sizeof(memory[0]);
        return 0;
    }
    case VIDIOC_REQBUFS:
        return mode==3 && !((struct v4l2_requestbuffers *)arg)->count ? -1 : 0;
    case VIDIOC_STREAMON: return 0;
    case VIDIOC_STREAMOFF: return mode==2 ? -1 : 0;
    case VIDIOC_QUERYBUF: b->m.planes->length=sizeof(memory[0]); return 0;
    case VIDIOC_DQBUF:
        if (fault>=DRAIN) {
            if (fault==HALF && taken>empty) { ++empty; errno=EAGAIN; return -1; }
            unsigned limit=fault==BOUND ? 4 : 3;
            if (taken==limit) {
                errno=(fault==DRAIN && !inferred) ? EAGAIN : EIO;
                return -1;
            }
            b->index=taken;
            b->sequence=317+taken;
            b->flags=V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
            uint64_t ns=ep_now();
            if (fault==BUDGET && taken<2) ns-=UINT64_C(150000000);
            b->timestamp.tv_sec=ns/1000000000;
            b->timestamp.tv_usec=(ns%1000000000)/1000;
            b->m.planes->length=b->m.planes->bytesused=sizeof(memory[0]);
            b->m.planes->data_offset=(fault==BAD_NEXT && taken==1);
            ++taken;
            return 0;
        }
        if (inferred) { errno=EIO; return -1; }
        b->index=2;
        b->sequence=317;
        b->flags=V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        b->timestamp.tv_sec=100;
        b->m.planes->length=b->m.planes->bytesused=sizeof(memory[0]);
        b->m.planes->data_offset=fault==OFFSET;
        return 0;
    case VIDIOC_QBUF:
        assert(b->m.planes->m.fd==55);
        if (++queued<=4) return 0;
        if (fault>=DRAIN) {
            assert(b->index<taken && b->sequence==317+b->index && !(qmask&(1u<<b->index)));
            qmask|=1u<<b->index;
            return fault==DROP_FAIL ? -1 : 0;
        }
        assert(scaled==1 && queued==5 && !inferred);
        return fault==REQUEUE_FAIL ? -1 : 0;
    default: assert(0); return -1;
    }
}
static int init(const struct side_config *cfg)
{
    assert(cfg->contiguous && cfg->score==.45f && cfg->object_threshold==.25f);
    assert(cfg->plan.observe==(fault==HALF || fault==BOUND));
    assert(cfg->plan.inference.backend==(OUTPUT_SDK));
    assert(cfg->plan.inference.mean==(RGB_FULL));
    return 0;
}
static int scale(const void *p,unsigned w,unsigned h,unsigned stride,int fd)
{
    assert(fd==55 && w==640 && h==360 && stride==640);
    if (fault>=DRAIN) {
        unsigned idx=fault==BOUND ? 3 : fault==HALF && !scaled ? 0 : 2;
        assert(p==memory[idx] && qmask==(1u<<idx)-1 && queued==4+(int)idx);
    } else assert(p==memory[2] && queued==4);
    ++scaled;
    if (fault==STOP_SCALE) assert(!raise(SIGTERM));
    if (fault>=RECOVER && fault<=POOL_FAIL) {
        /* Stop while the input is still borrowed. Do not consume the request. */
        char mark;
        assert(send(3,"S",1,MSG_NOSIGNAL)==1);
        assert(recv(3,&mark,1,MSG_PEEK)==1);
        assert(!raise(SIGTERM));
    }
    return fault==SCALE_FAIL ? -1 : 0;
}
static int infer(struct ep_detection *d)
{
    if (fault>=DRAIN) assert(scaled==inferred+1 && queued==4+(int)taken);
    else assert(queued==5 && scaled==1 && !inferred);
    ++inferred;
    d->hit=1;
    if (fault==STOP_INFER) assert(!raise(SIGTERM));
    return fault==INFER_FAIL ? -1 : 0;
}

static void forget(void) {}
ssize_t __real_send(int,const void *,size_t,int);
static void wait_for_close(void)
{
    char token;
    /* Real parent sees this marker, calls its normal selfpath_stop.
     * Only select the interleaving. Let send report the actual kernel result. */
    assert(__real_send(3,"X",1,MSG_NOSIGNAL)==1);
    int n;
    do { n=recv(3,&token,1,0); } while (n<0 && errno==EINTR);
    assert(n==0);
}
ssize_t __wrap_send(int fd,const void *data,size_t len,int flags)
{
    assert(mode==1 && fd==3 && len==sizeof(struct side_packet));
    wait_for_close();
    errno=0;
    ssize_t rc=__real_send(fd,data,len,flags);
    int error=errno;
    fprintf(stderr,"fixture system_send rc=%zd errno=%d signal_suppressed=%d\n",rc,error,!!(flags&MSG_NOSIGNAL));
    if (fixed) assert(rc==(ssize_t)len && !error); else assert(rc<0 && error==EPIPE);
    errno=error;
    return rc;
}
static int finish_infer(struct ep_detection *v)
{
    int rc=infer(v);
    if (mode!=1) {
        wait_for_close();
        /* Wait for the parent's stop signal before returning from infer.
         * The signal is idempotent. No IPC send is attempted in this branch. */
        assert(!raise(SIGTERM));
    }
    return rc;
}
int main(int argc,char **argv)
{
    assert(argc==2); fixed=atoi(argv[1]);
    const char *label[]={"before_last_check","closing_during_send","streamoff_error",
                         "release_queue_error","release_pool_error"};
    fault=HALF;
    for (mode=0;mode<=4;++mode) {
        int pair[2],status=0;
        assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair));
        pid_t child=fork();
        assert(child>=0);
        if (!child) {
            alarm(4);
            close(pair[0]);
            assert(dup2(pair[1],3)==3);
            char parent[24];
            snprintf(parent,sizeof(parent),"%ld",(long)getppid());
            char *av[]={"evrec","--selfpath-worker","2","/dev/zero","test-model",
                        "0.45","0.25",parent,"contiguous","latest15","sdk","full",NULL};
            struct worker_ops ops={init,scale,finish_infer,io};
            int rc=selfpath_worker(12,av,&ops);
            fprintf(stderr,"fixture mode=%d rc=%d taken=%u qmask=%u queued=%d inferred=%d released=%d done=%d\n",
                    mode,rc,taken,qmask,queued,inferred,released,done);
            assert(taken==1 && qmask==1 && inferred==1 && released==4 && done);
            if (mode==0) assert(rc==0);
            if (mode==1) assert(rc==!fixed);
            _exit(rc);
        }
        close(pair[1]);
        char token;
        assert(recv(pair[0],&token,1,0)==1 && token=='X');
        struct side_session state={.fd=pair[0],.pid=child,.generation=2,.online=1};
        struct side_config cfg={.reset=forget,.plan.observe=1};
        int rc=selfpath_stop(&state,&cfg);
        assert(!state.pid && state.fd==-1);
        assert(waitpid(child,&status,WNOHANG)<0 && errno==ECHILD);
        assert(state.worker_fault==(rc!=0));
        assert(state.worker_fault==(mode>=2 || (mode==1 && !fixed)));
        printf("TRIAL %-21s parent_rc=%d worker_fault=%d reaped=1\n",label[mode],rc,state.worker_fault);
        fflush(stdout);
    }
    return 0;
}
