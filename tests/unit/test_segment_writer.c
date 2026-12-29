#define _GNU_SOURCE
#include "../../src/storage/segment_writer.h"
#include "../../src/storage/volume.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static atomic_int delayed, blocked, release_sync, short_write, fail_sync;
static _Thread_local int allocation;
void *__real_malloc(size_t);
void *__wrap_malloc(size_t n)
{
    if (allocation>0 && !--allocation) return NULL;
    return __real_malloc(n);
}
int __real_fdatasync(int);
int __wrap_fdatasync(int fd)
{
    if (atomic_exchange(&delayed,0)) {
        blocked=1;
        while (!release_sync) usleep(1000);
        usleep(500000);
        blocked=0;
    }
    int error=atomic_exchange(&fail_sync,0);
    if (error) { errno=error; return -1; }
    return __real_fdatasync(fd);
}
static atomic_int flag_write, fail_close;
static _Thread_local FILE *flagged_stream, *close_stream;
int __real_ferror(FILE *);
int __wrap_ferror(FILE *f)
{
    if (f==flagged_stream) { flagged_stream=NULL; return 1; }
    return __real_ferror(f);
}
int __real_fclose(FILE *);
int __wrap_fclose(FILE *f)
{
    if (f!=close_stream) return __real_fclose(f);
    close_stream=NULL;
    assert(!__real_fclose(f));
    errno=EIO;
    return EOF;
}
size_t __real_fwrite(const void *,size_t,size_t,FILE *);
size_t __wrap_fwrite(const void *p,size_t sz,size_t n,FILE *f)
{
    if (atomic_exchange(&short_write,0)) {
        assert(n>1 && __real_fwrite(p,sz,n-1,f)==n-1);
        errno=ENOSPC;
        return n-1;
    }
    if (atomic_exchange(&fail_close,0)) close_stream=f;
    size_t wrote=__real_fwrite(p,sz,n,f);
    if (atomic_exchange(&flag_write,0)) {
        assert(wrote==n);
        flagged_stream=f;
        errno=ENOSPC;
    }
    return wrote;
}

static uint64_t now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC,&t));
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static struct segment_writer writer;
static struct preroll h;
static int directory;
static unsigned char data[]="payload";
static struct rec packet(unsigned n)
{
    return (struct rec){.len=7,.data=data,.epoch=1,.seq=n,.driver_seq=n+11,
        .media_ns=n*UINT64_C(33333333),.ts_ms=n*33.333,.cap_ms=n*33.333,.key=1};
}
static void push(unsigned seq)
{
    struct rec p=packet(seq);
    p.data=(unsigned char *)strdup((char *)data);
    assert(!preroll_push(&h,p,65536,30));
}
static int begin(unsigned id,unsigned segment,int from)
{
    struct segment_spec s={.event=id,.segment=segment};
    snprintf(s.base,sizeof s.base,"event-%u-%u",id,segment);
    return sw_begin(&writer,&s,&h,from,segment!=0,2);
}
static void ack(unsigned id,unsigned seg,int expected)
{
    struct segment_ack a;
    for (int i=0;i<4000;++i) {
        if (!sw_collect(&writer,&a)) { usleep(1000); continue; }
        if (a.error!=expected)
            fprintf(stderr,"event=%u opened=%d phase=%d errno=%d expected=%d\n",
                    a.event,a.opened,a.phase,a.error,expected);
        assert(a.event==id && a.segment==seg && a.error==expected);
        assert(a.phase==(expected ? SW_FAILED : SW_SEALED));
        char name[64];
        snprintf(name,sizeof name,"event-%u-%u.json",id,seg);
        assert((faccessat(directory,name,F_OK,0)==0)==!expected);
        printf("event=%u segment=%u opened=%d terminal=%s errno=%d\n",id,seg,a.opened,
               expected ? "failed" : "sealed",expected);
        return;
    }
    assert(0);
}
static void finish(void)
{
    assert(!sw_shutdown(&writer,3000));
    struct segment_ack a;
    assert(!sw_collect(&writer,&a));
    assert(!writer.bytes && !writer.count && writer.peak_bytes<=writer.max_bytes &&
           writer.peak_count<=writer.max_count);
    sw_destroy(&writer);
}

int main(void)
{
    char dir[]="/tmp/segment-test-XXXXXX";
    assert(mkdtemp(dir));
    directory=open(dir,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    assert(directory>=0);
    for (unsigned i=0;i<=30;++i) push(i);
    assert(!sw_start(&writer,directory,SW_BYTES,32));
    assert(writer.published && writer.published->version==1 && writer.stats_fd>=0);
    assert(writer.published->phase==EVW_IDLE && writer.published->kernel_fd==-1);
    int monitor_fd=writer.stats_fd;
    assert((fcntl(monitor_fd,F_GET_SEALS)&(F_SEAL_GROW|F_SEAL_SHRINK))==(F_SEAL_GROW|F_SEAL_SHRINK));
    allocation=5;
    assert(begin(1,0,0)<0 && !writer.bytes && !writer.count && writer.active==-1);
    assert(!begin(1,0,0));
    delayed=1;
    assert(!begin(1,1,30));
    while (!blocked) usleep(1000);
    uint64_t t=now();
    for (unsigned i=31;i<46;++i) {
        struct rec p=packet(i);
        assert(!sw_append(&writer,1,1,&p));
        push(i);
    }
    assert(begin(1,2,45)<0 && !sw_seal(&writer,"slots_full",2));
    uint64_t producer=now()-t;
    assert(blocked && producer<UINT64_C(100000000));
    struct evw_live stats;
    assert(pread(monitor_fd,&stats,sizeof stats,0)==sizeof stats);
    assert(stats.phase==EVW_DRAINING && stats.in_bytes==31*7 && stats.out_bytes==31*7 &&
           stats.generation && stats.tid && !stats.waiting && !stats.consume_start && !(stats.seq&1));
    release_sync=1;
    ack(1,0,0);
    ack(1,1,0);
    assert(writer.published->phase==EVW_DONE && writer.published->generation>stats.generation &&
           writer.published->in_bytes==16*7 && writer.published->out_bytes==16*7 &&
           writer.published->kernel_fd==-1 && writer.published->io_max_start);
    uint64_t elapsed=now()-t;
    assert(elapsed>=UINT64_C(500000000));
    printf("PASS producer_us=%llu total_us=%llu refused_third=1 queued_during_sync=15\n",
           (unsigned long long)(producer/1000),(unsigned long long)(elapsed/1000));
    short_write=1;
    assert(!begin(2,0,45));
    (void)sw_seal(&writer,"short",0);
    ack(2,0,ENOSPC);
    assert(writer.published->phase==EVW_FAILED && writer.published->errors==1 &&
           !writer.published->out_bytes && !writer.published->io_start);
    fail_sync=EIO;
    assert(!begin(3,0,45) && !begin(3,1,45));
    ack(3,0,EIO);
    ack(3,1,ECANCELED);
    assert(!begin(4,0,45));
    struct rec p=packet(45);
    assert(sw_append(&writer,4,0,&p)<0);
    ack(4,0,EPROTO);
    assert(!begin(5,0,45));
    p=packet(46);
    assert(sw_append(&writer,5,1,&p)<0);
    ack(5,0,EPROTO);
    assert(!begin(6,0,45) && !sw_seal(&writer,"recovered",0));
    ack(6,0,0);
    assert(writer.published->phase==EVW_DONE && !writer.published->errors);
    finish();
    assert(fcntl(monitor_fd,F_GETFD)<0 && errno==EBADF);
    puts("PASS rkcam-evw-v1 sealed fd, two generations, short write, recovery, closed");

    assert(!sw_start(&writer,directory,SW_BYTES,2));
    assert(begin(7,0,0)<0 && !writer.count && !writer.bytes);
    assert(!begin(7,0,45));
    delayed=1;
    release_sync=0;
    assert(!begin(7,1,45));
    while (!blocked) usleep(1000);
    assert(!sw_append(&writer,7,1,&p));
    p=packet(47);
    assert(sw_append(&writer,7,1,&p)<0);
    assert(sw_shutdown(&writer,5)<0 && writer.started);
    release_sync=1;
    ack(7,0,0);
    ack(7,1,ENOBUFS);
    assert(writer.published->capacity_rejects==1);
    finish();

    /* Exercise the shared writer below device selection. No fixed-MMC
     * identity is fabricated on a host filesystem. */
    assert(!setenv("CAMERA_STORAGE","emmc",1));
    assert(!setenv("CAMERA_RETENTION_ROOT",dir,1));
    assert(!unsetenv("CAMERA_SD_UUID"));
    struct volume v;
    assert(!volume_open(&v,dir,0) && !v.block_inode);
    assert(!sw_start_volume(&writer,&v,SW_BYTES,32));
    delayed=1;
    release_sync=0;
    assert(!begin(9,0,45) && !sw_seal(&writer,"fault",0));
    while (!blocked) usleep(1000);
    /* Another event can already be queued while the old one is syncing. */
    assert(!begin(10,0,45) && !sw_seal(&writer,"queued",0));
    fail_sync=EIO;
    release_sync=1;
    ack(9,0,EIO);
    ack(10,0,ECANCELED);
    assert(v.policy.state==VOL_FAILED && v.first_error==EIO);
    assert(begin(11,0,45)<0 && !writer.count && !writer.bytes);
    assert(faccessat(directory,"event-10-0.part",F_OK,0)<0 && errno==ENOENT);
    assert(faccessat(directory,"event-11-0.part",F_OK,0)<0 && errno==ENOENT);
    assert(!volume_sample(&v) && begin(11,0,45)<0);
    assert(volume_sample(&v) && !begin(11,0,45) && !sw_seal(&writer,"recovered",0));
    ack(11,0,0);
    assert(writer.failed==2 && writer.sealed==1 && writer.refused==2);
    short_write=1;
    assert(!begin(12,0,45));
    (void)sw_seal(&writer,"pressure",0);
    ack(12,0,ENOSPC);
    assert(v.first_error==ENOSPC && v.policy.low_latched && v.policy.state==VOL_LOW);
    struct stat partial;
    assert(!fstatat(directory,"event-12-0.part",&partial,0) && partial.st_size==6);
    assert(begin(13,0,45)<0);
    finish();
    assert(!volume_close(&v));
    puts("PASS volume-bound writer: EIO cancels queued event, rejects new event until two probes, ENOSPC gates admission");
    /* Replace the run between periodic samples, both after and before open. */
    char held[96];
    snprintf(held,sizeof held,"%s.held",dir);
    assert(!volume_open(&v,dir,0) && !sw_start_volume(&writer,&v,SW_BYTES,32));
    assert(!begin(14,0,45));
    for (int i=0;sw_opened(&writer,14,0)!=1;++i) { assert(i<4000); usleep(1000); }
    assert(!rename(dir,held) && !mkdir(dir,0700));
    assert(!sw_seal(&writer,"replaced",0));
    ack(14,0,ESTALE);
    assert(v.policy.state==VOL_FAILED && !v.detached && begin(15,0,45)<0);
    assert(!rmdir(dir) && !rename(held,dir));
    assert(!volume_sample(&v) && volume_sample(&v));
    assert(!rename(dir,held) && !mkdir(dir,0700));
    assert(!begin(15,0,45));
    (void)sw_seal(&writer,"replaced-before-open",0);
    ack(15,0,ESTALE);
    assert(faccessat(directory,"event-15-0.part",F_OK,0)<0 && errno==ENOENT);
    assert(!rmdir(dir) && !rename(held,dir));
    assert(!volume_sample(&v) && volume_sample(&v));
    assert(!begin(16,0,45) && !sw_seal(&writer,"restored",0));
    ack(16,0,0);
    flag_write=1;
    assert(!begin(17,0,45));
    (void)sw_seal(&writer,"stream-error",0);
    ack(17,0,ENOSPC);
    assert(!flag_write && v.first_error==ENOSPC && volume_sample(&v));
    fail_close=1;
    assert(!begin(18,0,45));
    for (int i=0;fail_close;++i) { assert(i<4000); usleep(1000); }
    sw_abort(&writer,ENOBUFS);
    ack(18,0,ENOBUFS);
    assert(v.first_error==EIO && v.policy.state==VOL_FAILED && begin(19,0,45)<0);
    puts("PASS full-count stream error and close fault during abort, original reason retained");
    finish();
    assert(!volume_close(&v));
    puts("PASS emmc mode: replaced run rejected at seal and open, original recovered, replacement empty");

    assert(!sw_start(&writer,directory,1,SW_PACKETS));
    assert(begin(8,0,45)<0 && !writer.bytes);
    finish();
    preroll_clear(&h);
    close(directory);
    printf("PASS atomic batch rollback, short write, ENOSPC, EIO, duplicate, wrong segment, "
           "byte/packet limits, timeout retry, no extra ack. dir=%s\n",dir);
    return 0;
}
