#define _GNU_SOURCE
#include "capture_gaps.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <linux/videodev2.h>
#include <unistd.h>

#define SECOND UINT64_C(1000000000)
enum { ISP_HINT=1, LINK_HINT=2, READ_LIMIT=32 };

void capture_gaps_init(struct capture_gaps *g, const char *source, int video_fd)
{
    *g=(struct capture_gaps){.fd=-1};
    capture_gaps_bind(g,source,video_fd);
}

void capture_gaps_bind(struct capture_gaps *g, const char *source, int video_fd)
{
    if (g->fd>=0) close(g->fd);
    g->fd=-1;
    g->lookahead_us=0;
    if (!source || !*source) return;
    /* Explicitly scoped to IMX415 on this BSP. Do not read a global log
     * by default or attribute the other sensor's CSI host to this path. */
    struct v4l2_capability cap={0};
    if (!strcmp(source,"rkisp-vir0") && !ioctl(video_fd,VIDIOC_QUERYCAP,&cap) &&
        !memcmp(cap.card,"rkisp_mainpath",sizeof "rkisp_mainpath") &&
        !memcmp(cap.bus_info,"platform:rkisp-vir0",sizeof "platform:rkisp-vir0")) {
        int fd=open("/dev/kmsg",O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
        if (fd>=0 && lseek(fd,0,SEEK_END)>=0) g->fd=fd;
        else if (fd>=0) close(fd);
    }
    fprintf(stderr,"capture_gap evidence=%s\n",g->fd<0 ? "unavailable" : "rkisp-vir0");
}

uint64_t capture_gaps_dq(struct capture_gaps *g, uint32_t epoch, uint32_t seq,
                         uint64_t driver_ns)
{
    g->pending=gap_track(&g->tracker,(struct gap_frame){epoch,seq,driver_ns});
    return g->tracker.count.events;
}

static int register_error(const char *msg, const char *prefix)
{
    size_t n=strlen(prefix);
    if (strncmp(msg,prefix,n)) return 0;
    const char *hex=msg+n;
    return strspn(hex,"0123456789abcdefABCDEF")==8 && !hex[8] &&
           strcmp(hex,"00000000")!=0;
}

/* Match only kernel-facility messages emitted by this route. Overflow
 * indicates pressure, not proof that compute was the bottleneck. */
static unsigned hint(const char *msg)
{
    if (!strcmp(msg,"rkisp-vir0: CIF_ISP_DATA_LOSS") ||
        register_error(msg,"rkisp-vir0: MIPI error: overflow: 0x")) return ISP_HINT;
    if (register_error(msg,"rkisp-vir0: MIPI error: phy: 0x") ||
        register_error(msg,"rkisp-vir0: MIPI error: packet: 0x")) return LINK_HINT;
    return 0;
}

static int decimal(const char **s, uint64_t *value)
{
    const char *p=*s;
    uint64_t x=0;
    while (*p>='0' && *p<='9') {
        unsigned digit=(unsigned)(*p-'0');
        if (x>(UINT64_MAX-digit)/10) return -1;
        x=x*10+digit;
        ++p;
    }
    if (p==*s || *p!=',') return -1;
    *s=p+1;
    *value=x;
    return 0;
}

static int next_hint(struct capture_gaps *g)
{
    char buf[4096];
    ssize_t n=read(g->fd,buf,sizeof buf-1);
    if (n<0 && errno==EAGAIN) return 0;
    if (n<=0) return -1;
    buf[n]=0;
    const char *p=buf;
    uint64_t priority,seq,us;
    if (decimal(&p,&priority) || decimal(&p,&seq) || decimal(&p,&us) ||
        !p[0] || p[1]!=';') return -1;
    buf[strcspn(buf,"\n")]=0;
    g->lookahead_us=us;
    g->lookahead_mask=priority<=7 ? hint(p+2) : 0;
    return 1;
}

/* Drain only after QBUF, on forward jumps. printk's local clock and
 * V4L2 monotonic timestamps support correlation only on a checked BSP.
 * No history-wide scan, no guessing when data was lost or truncated. */
static unsigned evidence(struct capture_gaps *g, struct gap_event e)
{
    uint64_t a=e.before.stamp_ns, b=e.after.stamp_ns;
    if (g->fd<0 || !a || b<=a || b-a>SECOND) return 0;
    unsigned mask=0;
    for (int i=0;i<READ_LIMIT;++i) {
        if (!g->lookahead_us) {
            int rc=next_hint(g);
            if (!rc) return mask;
            if (rc<0) break;
        }
        if (g->lookahead_us>b/1000) return mask;
        if (g->lookahead_us>a/1000) mask|=g->lookahead_mask;
        g->lookahead_us=0;
    }
    ++g->tracker.count.incomplete;
    if (lseek(g->fd,0,SEEK_END)<0) {
        close(g->fd);
        g->fd=-1;
    }
    return 0;
}

static void totals(const struct gap_totals *t)
{
    fprintf(stderr,"capture_gap_summary gaps=%" PRIu64 " missing=%" PRIu64
            " isp_pressure_hint=%" PRIu64 " link_error_hint=%" PRIu64
            " conflict=%" PRIu64 " unknown=%" PRIu64 " duplicate=%" PRIu64
            " backward=%" PRIu64 " reopen_boundaries=%" PRIu64 " incomplete=%" PRIu64 "\n",
            t->events,t->missing,t->isp,t->link,t->conflict,t->unknown,
            t->duplicate,t->backward,t->reopen,t->incomplete);
}

void capture_gaps_report(struct capture_gaps *g, uint64_t now_ns)
{
    struct gap_event e=g->pending;
    if (e.change==GAP_NONE && !g->dirty) return;
    g->pending.change=GAP_NONE;
    struct gap_totals *t=&g->tracker.count;
    const char *reason="unknown";
    if (e.change==GAP_REOPEN) reason="reopen";
    else if (e.change==GAP_DUPLICATE) reason="duplicate";
    else if (e.change==GAP_BACKWARD) reason="backward";
    else if (e.change==GAP_FORWARD && now_ns && e.after.stamp_ns<=now_ns) {
        unsigned mask=evidence(g,e);
        if (mask) {
            --t->unknown;
            if (mask==ISP_HINT) { ++t->isp; reason="isp_pressure_hint"; }
            else if (mask==LINK_HINT) { ++t->link; reason="link_error_hint"; }
            else { ++t->conflict; reason="conflict"; }
        }
    }
    g->dirty=1;
    if (!now_ns || (g->last_report_ns && now_ns-g->last_report_ns<SECOND)) return;
    g->dirty=0;
    g->last_report_ns=now_ns;
    if (e.change==GAP_NONE) {
        totals(t);
        return;
    }
    fprintf(stderr,"capture_gap reason=%s epoch=%u prev_epoch=%u seq=%u prev_seq=%u"
            " missing=%u missing_known=%d from_ns=%" PRIu64 " to_ns=%" PRIu64 "\n",
            reason,e.after.epoch,e.before.epoch,e.after.seq,e.before.seq,
            e.missing,e.change==GAP_FORWARD,e.before.stamp_ns,e.after.stamp_ns);
    totals(t);
}

void capture_gaps_close(struct capture_gaps *g)
{
    if (g->fd>=0) close(g->fd);
    g->fd=-1;
    capture_gaps_report(g,0);
    totals(&g->tracker.count);
}
