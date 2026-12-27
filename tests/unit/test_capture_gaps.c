/* Host simulation. Use record boundaries like /dev/kmsg, never the host log. */
#include "../../src/health/capture_gaps.h"
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ISP "rkisp-vir0: CIF_ISP_DATA_LOSS"
#define OVERFLOW "rkisp-vir0: MIPI error: overflow: 0x00010000"
#define LINK "rkisp-vir0: MIPI error: packet: 0x00000001"
#define PHY "rkisp-vir0: MIPI error: phy: 0x00000001"
#define CRC "rockchip-mipi-csi2: ERR1: crc errors, reg: 0x1000000, cnt:1"
#define MS UINT64_C(1000000)

static void sample(struct capture_gaps *g, uint32_t epoch, uint32_t seq, uint64_t ms)
{
    uint64_t count=capture_gaps_dq(g,epoch,seq,ms*MS);
    capture_gaps_report(g,ms*MS);
    const struct gap_totals *t=&g->tracker.count;
    assert(count==t->events);
    assert(count==t->isp+t->link+t->conflict+t->unknown+t->duplicate+t->backward);
}

static void record(int fd, const char *s)
{
    assert(send(fd,s,strlen(s),MSG_NOSIGNAL)==(ssize_t)strlen(s));
}

static int mock(struct capture_gaps *g)
{
    int p[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,p));
    capture_gaps_init(g,NULL,-1);
    assert(g->fd==-1);
    g->fd=p[1];
    return p[0];
}

static void basic(void)
{
    struct capture_gaps g;
    capture_gaps_init(&g,NULL,-1);
    sample(&g,1,UINT32_MAX-1,100);
    sample(&g,1,UINT32_MAX,133);
    sample(&g,1,0,166);
    sample(&g,1,1,950); /* a scheduling stall alone is not a gap */
    assert(!g.tracker.count.events);
    sample(&g,1,5,1083);
    sample(&g,1,5,1120);
    sample(&g,1,4,1153);
    sample(&g,1,4u+(UINT32_C(1)<<31),1186);
    sample(&g,2,16,3300);
    sample(&g,4,UINT32_MAX-1,5300);
    sample(&g,4,1,5400);
    const struct gap_totals *t=&g.tracker.count;
    assert(t->events==5 && t->missing==5 && t->unknown==2);
    assert(t->duplicate==1 && t->backward==2 && t->reopen==2);
    assert(!t->isp && !t->link && !t->conflict);
    capture_gaps_close(&g);
    puts("PASS continuity, stall, forward and wrapped loss, duplicate, backward, epoch changes");
}

static void attribution(void)
{
    struct capture_gaps g;
    int fd=mock(&g);
    sample(&g,1,100,100);
    record(fd,"3,10,133333,-;" ISP "\n");
    record(fd,"4,11,233333,-;" LINK "\n"); /* read ahead into next gap */
    sample(&g,1,101,133);
    sample(&g,1,103,200);
    assert(g.tracker.count.isp==1);
    sample(&g,1,107,333);
    assert(g.tracker.count.link==1);
    record(fd,"3,12,350000,-;" ISP "\n");
    record(fd,"4,13,400000,-;" PHY "\n");
    sample(&g,1,109,400);
    assert(g.tracker.count.conflict==1);
    record(fd,"4,14,400000,-;" LINK "\n"); /* lower endpoint excluded */
    record(fd,"3,15,421000,-;" CRC "\n"); /* a different CSI route */
    record(fd,"3,16,439000,-;rkisp-vir1: CIF_ISP_DATA_LOSS\n");
    record(fd,"11,17,440000,-;" ISP "\n"); /* non-kernel facility */
    record(fd,"4,18,450000,-;noise " ISP "\n");
    record(fd,"4,19,452000,-;rkisp-vir0: MIPI error: phy: 0x00000000\n");
    sample(&g,1,112,500);
    assert(g.tracker.count.unknown==1);
    sample(&g,1,112,533);
    sample(&g,1,110,566);
    record(fd,"4,20,1000000,-;" PHY "\n");
    sample(&g,2,UINT32_MAX-1,2200);
    sample(&g,2,UINT32_MAX,2233);
    sample(&g,2,0,2266);
    sample(&g,2,2,2333);
    const struct gap_totals *t=&g.tracker.count;
    assert(t->events==7 && t->missing==8 && t->unknown==2 && t->reopen==1);
    assert(t->duplicate==1 && t->backward==1);
    assert(t->isp==1 && t->link==1 && t->conflict==1);
    record(fd,"4,21,2366000,-;" OVERFLOW "\n");
    sample(&g,2,4,2400);
    assert(t->isp==2);
    capture_gaps_report(&g,2500*MS);
    assert(t->isp==2); /* the same pending event is never consumed twice */
    capture_gaps_close(&g);
    close(fd);
    puts("PASS exact ISP, link, conflict, adjacent windows, foreign device, rollover and recovery");
}

static void closed_windows(void)
{
    struct capture_gaps g;
    int fd=mock(&g);
    sample(&g,1,1,100);
    record(fd,"3,1,133000,-;" ISP "\n");
    assert(capture_gaps_dq(&g,1,3,166*MS)==1);
    capture_gaps_report(&g,150*MS); /* impossible driver clock */
    assert(g.tracker.count.unknown==1 && !g.tracker.count.isp);
    sample(&g,1,5,232);
    assert(g.tracker.count.unknown==2 && g.dirty);
    sample(&g,1,6,1233); /* last rate-limited window must still surface */
    assert(!g.dirty);
    capture_gaps_close(&g);
    close(fd);

    capture_gaps_init(&g,"rkisp-vir0",-1);
    assert(g.fd==-1); /* no capture path to bind */
    sample(&g,1,1,100);
    sample(&g,1,3,166);
    assert(g.tracker.count.unknown==1);
    capture_gaps_close(&g);
    puts("PASS impossible clocks, delayed live summary, failed route lookup");
}

static void bad_evidence(void)
{
    struct capture_gaps g;
    int fd=mock(&g);
    sample(&g,1,1,100);
    record(fd,"4,1,110000,-;" PHY "\n");
    record(fd,"not a kmsg record");
    sample(&g,1,3,166);
    const struct gap_totals *t=&g.tracker.count;
    assert(t->unknown==1 && !t->link && t->incomplete==1);
    capture_gaps_close(&g);
    close(fd);

    fd=mock(&g);
    sample(&g,1,1,100);
    for (int i=0;i<40;++i) record(fd,"3,5,120000,-;" ISP "\n");
    sample(&g,1,3,166);
    assert(t->unknown==1 && !t->isp && t->incomplete==1);
    capture_gaps_close(&g);
    close(fd);

    fd=mock(&g);
    sample(&g,1,1,0);
    record(fd,"3,5,120000,-;" ISP "\n");
    sample(&g,1,3,166);
    sample(&g,1,5,166);
    record(fd,"3,6,1200000,-;" ISP "\n");
    sample(&g,1,7,2166);
    assert(t->events==3 && t->unknown==3 && !t->isp);
    assert(capture_gaps_dq(&g,1,9,2233*MS)==4);
    capture_gaps_close(&g); /* final DQ failed downstream */
    assert(t->events==4 && t->unknown==4 && g.fd==-1);
    close(fd);
    puts("PASS truncated, over-budget, missing clock, repeated stamp, stale window and terminal DQ");
}

int main(void)
{
    basic();
    attribution();
    bad_evidence();
    closed_windows();
    return 0;
}
