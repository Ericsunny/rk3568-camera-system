#define _GNU_SOURCE
#include "../../src/detect/worker.h"
#include "../../src/detect/release.h"
#include "../../src/resource/monotonic.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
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
{ assert(released==4); done=1; return fault==POOL_FAIL ? MPP_NOK : MPP_OK; }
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
        if ((fault==FREE_FAIL || fault==STOP_FAIL) && !((struct v4l2_requestbuffers *)arg)->count) {
            errno=EBUSY;
            return -1;
        }
        return 0;
    case VIDIOC_STREAMON: return 0;
    case VIDIOC_STREAMOFF:
        if (fault==STOP_FAIL) { errno=EIO; return -1; }
        return 0;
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
        if (fault==REQUEUE_FAIL) { errno=EIO; return -1; }
        return 0;
    default: assert(0); return -1;
    }
}
static int init(const struct side_config *cfg)
{
    assert(cfg->contiguous && cfg->score==.45f && cfg->object_threshold==.25f);
    assert(cfg->plan.observe==(fault==HALF || fault==BOUND));
    assert(cfg->plan.inference.backend==(fault==HALF ? OUTPUT_NC8 : OUTPUT_SDK));
    assert(cfg->plan.inference.mean==(fault==HALF ? RGB_SAMPLED : RGB_FULL));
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
/* Verify the first failing operation, including an EIO followed by EBUSY.
 * An SDK return code must not inherit errno from an earlier syscall. */
static void check_exit(pid_t pid, FILE *trace)
{
    int status;
    assert(waitpid(pid,&status,0)==pid);
    rewind(trace);
    char line[512], stage[64]={0};
    int rc=0, error=0;
    while (fgets(line,sizeof(line),trace)) {
        fputs(line,stderr);
        char *at=strstr(line,"stage=");
        if (at && !*stage)
            assert(sscanf(at,"stage=%63s rc=%d errno=%d",stage,&rc,&error)==3);
    }
    assert(!ferror(trace) && !fclose(trace));
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
    switch (fault) {
    case REQUEUE_FAIL: assert(!strcmp(stage,"qbuf") && error==EIO); break;
    case INFER_FAIL: assert(!strcmp(stage,"infer") && rc==-1 && !error); break;
    case STOP_FAIL: assert(!strcmp(stage,"streamoff") && error==EIO); break;
    case FREE_FAIL: assert(!strcmp(stage,"reqbufs_zero") && error==EBUSY); break;
    case POOL_FAIL: assert(!strcmp(stage,"mpp_group_put") && rc==MPP_NOK && !error); break;
    case RECOVER: case STOP_CHANNEL: case STOP_INFER: case STOP_SCALE:
        assert(!*stage);
        break;
    default: break;
    }
}

int main(void)
{
    char *bad[]={"evrec","--selfpath-worker","7","/dev/zero","test-model",
                 "0.45","0.25","1","contiguous","latest","nc8","wrong",NULL};
    assert(selfpath_worker(11,bad,NULL)==1);
    assert(selfpath_worker(12,bad,NULL)==1);
    bad[11]="sampled"; bad[9]="fifo";
    assert(selfpath_worker(12,bad,NULL)==1);
    bad[9]="latest"; bad[8]="reference";
    assert(selfpath_worker(12,bad,NULL)==1);
    for (fault=NORMAL;fault<=BOUND;++fault) {
        int pair[2];
        assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair));
        FILE *trace=tmpfile();
        assert(trace);
        pid_t pid=fork();
        assert(pid>=0);
        if (!pid) {
            close(pair[0]);
            assert(dup2(pair[1],3)==3);
            assert(dup2(fileno(trace),STDERR_FILENO)==STDERR_FILENO);
            // Force a closed peer before the first ready camera frame.
            if (fault==STOP_CHANNEL) {
                char byte;
                assert(recv(3,&byte,1,0)==0);
            }
            char parent[24];
            snprintf(parent,sizeof(parent),"%ld",(long)getppid());
            char *av[]={"evrec","--selfpath-worker","7","/dev/zero","test-model",
                        "0.45","0.25",parent,"contiguous",
                        fault<DRAIN ? "fifo" : fault==HALF ? "latest15" :
                        fault==BUDGET ? "deadline100" : "latest",NULL,NULL,NULL};
            int argc=10;
            if (fault==HALF || fault==BOUND) {
                av[10]=fault==HALF ? "nc8" : "sdk";
                av[11]=fault==HALF ? "sampled" : "full";
                argc=12;
            }
            if (fault==NORMAL) { av[9]=NULL; argc=9; }
            struct worker_ops ops={init,scale,infer,io};
            int stopping=fault==STOP_SCALE || fault==STOP_INFER || fault==STOP_CHANNEL ||
                         fault==RECOVER || fault==WRONG_GEN;
            assert(selfpath_worker(argc,av,&ops)==!stopping && done);
            if (fault==STOP_CHANNEL) {
                assert(!taken && !scaled && !inferred && queued==4);
                _exit(0);
            }
            if (fault>=DRAIN) {
                if (fault==DROP_FAIL || fault==BAD_NEXT)
                    assert(!inferred && !scaled && taken==2 && qmask==(fault==DROP_FAIL ? 1u : 0u));
                else assert(inferred==(fault==HALF ? 2 : 1) && qmask==(1u<<taken)-1);
                _exit(0);
            }
            assert(queued==4+(fault!=OFFSET && fault!=SCALE_FAIL));
            assert(inferred==(fault==NORMAL || fault==INFER_FAIL || fault==STOP_INFER));
            _exit(0);
        }
        close(pair[1]);
        if (fault==STOP_CHANNEL) {
            close(pair[0]);
            check_exit(pid,trace);
            continue;
        }
        if (fault>=RECOVER && fault<=POOL_FAIL) {
            char mark;
            assert(recv(pair[0],&mark,1,0)==1 && mark=='S');
            struct side_release request={.kind=SIDE_RELEASE_REQUEST,.generation=fault==WRONG_GEN ? 6 : 7};
            assert(send(pair[0],&request,sizeof(request),MSG_NOSIGNAL)==sizeof(request));
            struct side_release ack;
            ssize_t size=recv(pair[0],&ack,sizeof(ack),MSG_TRUNC);
            if (fault==RECOVER) {
                assert(size==sizeof(ack) && ack.kind==SIDE_CAPTURE_RELEASED && ack.generation==7);
                assert(ack.begin_ns && ack.begin_ns<=ack.end_ns);
                assert(!recv(pair[0],&mark,1,0));
            } else assert(!size || (size<0 && errno==ECONNRESET));
            close(pair[0]);
            check_exit(pid,trace);
            continue;
        }
        struct side_packet m;
        ssize_t n=recv(pair[0],&m,sizeof(m),0);
        if (fault>=DRAIN && fault!=DROP_FAIL && fault!=BAD_NEXT) {
            if (fault==HALF) {
                assert(n==sizeof m && m.driver_seq==317 && !m.skipped && m.serial==1);
                n=recv(pair[0],&m,sizeof(m),0);
            }
            assert(n==sizeof m && m.driver_seq==(fault==BOUND ? 320u : 319u) &&
                   m.dq_total==m.q_total && m.q_total==m.driver_seq-316 &&
                   m.serial+m.skipped==m.dq_total && !m.breaks && !m.send_lost &&
                   m.dq_ns<=m.scale_ns && m.scale_ns<=m.qbuf_ns && m.qbuf_ns<=m.ready_ns);
            assert(!recv(pair[0],&m,sizeof(m),0));
        } else if (fault==NORMAL) {
            assert(n==sizeof(m) && m.detection.hit && m.generation==7 &&
                   m.driver_seq==317 && m.driver_ns==UINT64_C(100000000000));
            assert(!recv(pair[0],&m,sizeof(m),0));
        } else assert(n==0);
        close(pair[0]);
        check_exit(pid,trace);
    }
    puts("PASS first failure preserves the worker, queue or pool operation and its own error");
    puts("PASS release only after QBUF and teardown, no ACK on wrong generation/STREAMOFF/REQBUFS/pool failure");
    puts("PASS private worker options: 9/10/12 args, SDK/full and NC8/sampled, 4 invalid plans before init");
    puts("PASS worker fd3, scale before QBUF before infer, normal=1, offset/scale/QBUF/infer failures=0 packets");
    puts("PASS worker stop on peer close, SIGTERM during scale/infer, QBUF and capture teardown, no late result");
    puts("PASS drain EAGAIN, fixed parity, 100ms age budget, failed skip QBUF, bad next, bounded at 4 slots");
    return 0;
}
