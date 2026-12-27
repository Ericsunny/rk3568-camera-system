/* Host-only, SDK headers, --gc-sections. Exercise the recorder's actual
 * validated DQ hook without emulating a sensor or opening a device. */
#define main recorder_main
#include "../../src/recorder/evrec.c"
#undef main
#include <assert.h>
#include <inttypes.h>

int main(int argc, char **argv)
{
    assert(argc==2 && (!strcmp(argv[1],"0") || !strcmp(argv[1],"1")));
    monitor.active=atoi(argv[1]);
    capture_gaps_init(&main_gaps,NULL,-1);
    char group[32];
    uint32_t epoch,seq;
    uint64_t ns;
    while (scanf("%31s %" SCNu32 " %" SCNu32 " %" SCNu64,group,&epoch,&seq,&ns)==4) {
        if (g_capture_epoch!=epoch) {
            if (g_capture_epoch) ++monitor.latest.recovery_count;
            g_capture_epoch=epoch;
            progress_guard_on_streamon(&g_progress,ns);
            if (monitor.active) {
                monitor.latest.epoch=epoch;
                monitor.latest.dq_ns=0;
            }
        }
        note_main_dq(seq,ns,ns+1000);
        capture_gaps_report(&main_gaps,ns+2000);
        const struct gap_totals *t=&main_gaps.tracker.count;
        assert(monitor.latest.driver_seq==seq && monitor.latest.dq_ns==ns+1000);
        assert(g_progress.last_valid_dq_ns==ns+1000 && t->events==monitor.latest.gaps);
        printf("%s,%d,%u,%u,%" PRIu64 ",%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 "\n",group,monitor.active,epoch,seq,
               t->events,monitor.latest.recovery_count,t->missing,t->duplicate,
               t->backward,t->reopen,t->unknown);
    }
    capture_gaps_close(&main_gaps);
    return !feof(stdin) || ferror(stdin) || !main_gaps.tracker.started;
}
