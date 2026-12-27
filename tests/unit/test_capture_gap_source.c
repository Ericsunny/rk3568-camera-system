/* Exercise the opt-in device adapter without opening kernel logs. */
#define _GNU_SOURCE
#include "../../src/health/capture_gaps.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <linux/videodev2.h>
#include <unistd.h>

static int video=42, log_fd=43;
static int lookups, opens, seeks, reads, closes;
static int wrong_bus, wrong_path, deny, no_seek, lost;

int __wrap_ioctl(int fd, unsigned long op, ...)
{
    assert(fd==video && op==VIDIOC_QUERYCAP);
    va_list args;
    va_start(args,op);
    struct v4l2_capability *c=va_arg(args,struct v4l2_capability *);
    va_end(args);
    strcpy((char *)c->card,wrong_path ? "rkisp_selfpath" : "rkisp_mainpath");
    strcpy((char *)c->bus_info,wrong_bus ? "platform:rkisp-vir1" : "platform:rkisp-vir0");
    ++lookups;
    return 0;
}

int __wrap_open(const char *name, int flags, ...)
{
    assert(!strcmp(name,"/dev/kmsg") && (flags&O_ACCMODE)==O_RDONLY);
    assert((flags&O_CLOEXEC) && (flags&O_NONBLOCK) && (flags&O_NOFOLLOW));
    ++opens;
    if (deny) { errno=EACCES; return -1; }
    return log_fd;
}

off_t __wrap_lseek(int fd, off_t offset, int whence)
{
    assert(fd==log_fd && !offset && whence==SEEK_END);
    ++seeks;
    return no_seek ? -1 : 0;
}

ssize_t __wrap_read(int fd, void *data, size_t n)
{
    assert(fd==log_fd && n>=100);
    ++reads;
    if (reads==1) {
        static const char msg[]="3,147,110000,-;rkisp-vir0: CIF_ISP_DATA_LOSS\n DEVICE=+platform:rkisp-vir0\n";
        memcpy(data,msg,sizeof msg-1);
        return sizeof msg-1;
    }
    errno=lost ? EPIPE : EAGAIN;
    return -1;
}

/* With glibc fortification the same read can call __read_chk under ASan.
 * Keep the destination bound and share the simulated kmsg stream. */
ssize_t __wrap___read_chk(int fd, void *data, size_t n, size_t capacity)
{
    assert(n<=capacity);
    return __wrap_read(fd,data,n);
}

int __wrap_close(int fd)
{
    assert(fd==log_fd);
    ++closes;
    return 0;
}

int main(void)
{
    struct capture_gaps g;
    capture_gaps_init(&g,NULL,video);
    capture_gaps_bind(&g,"/tmp/not-a-source",video);
    assert(!lookups && !opens && g.fd<0);
    const char *source="rkisp-vir0";
    wrong_bus=1;
    capture_gaps_bind(&g,source,video);
    wrong_bus=0;
    wrong_path=1;
    capture_gaps_bind(&g,source,video);
    assert(lookups==2 && !opens);
    wrong_path=0;
    deny=1;
    capture_gaps_bind(&g,source,video);
    assert(g.fd<0 && opens==1 && !closes);
    deny=0;
    no_seek=1;
    capture_gaps_bind(&g,source,video);
    assert(g.fd<0 && opens==2 && closes==1);
    no_seek=0;
    capture_gaps_bind(&g,source,video);
    assert(g.fd==log_fd && seeks==2 && opens==3);
    assert(!capture_gaps_dq(&g,1,1,60000000));
    capture_gaps_report(&g,70000000);
    assert(!capture_gaps_dq(&g,1,2,100000000));
    capture_gaps_report(&g,105000000);
    assert(capture_gaps_dq(&g,1,4,166000000)==1 && !reads);
    capture_gaps_report(&g,176000000);
    assert(reads==2 && g.tracker.count.isp==1);
    lost=1;
    assert(capture_gaps_dq(&g,1,6,233000000)==2);
    capture_gaps_report(&g,240000000);
    assert(reads==3 && seeks==3 && g.tracker.count.unknown==1 && g.tracker.count.incomplete==1);
    wrong_bus=1;
    capture_gaps_bind(&g,source,video);
    assert(closes==2 && opens==3 && g.fd<0);
    assert(capture_gaps_dq(&g,2,1000,1800000000)==2);
    capture_gaps_report(&g,1810000000);
    assert(g.tracker.count.reopen==1 && g.tracker.count.isp==1);
    capture_gaps_close(&g);
    assert(closes==2);
    puts("PASS disabled, route mismatch, denied, seek failure, no read before release, overrun, rebind");
}
