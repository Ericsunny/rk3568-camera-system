#define _GNU_SOURCE
#include "side_trace.h"
#include "../resource/exclusive_file.h"
#include <inttypes.h>
#include <stdlib.h>

int side_trace_close(struct side_trace *s)
{
    FILE *f=s->log;
    s->log=NULL;
    return f ? fclose(f) : 0;
}

int side_trace_open(struct side_trace *s, const char *path)
{
    if (side_trace_close(s)) return -1;
    if (s->log_files>=SIDE_FILES) return 0;
    s->metrics_path=path;
    char *name=NULL;
    int n=s->log_files ? asprintf(&name,"%s.side.%u.csv",path,s->log_files)
                       : asprintf(&name,"%s.side.csv",path);
    if (n<0) return -1;
    s->log=evm_exclusive(name);
    free(name);
    if (!s->log) return -1;
    ++s->log_files;
    s->log_rows=0;
    if (setvbuf(s->log,NULL,_IOLBF,0) ||
        fputs("generation,packet_generation,driver_seq,stamp_ns,epoch,frame_seq,apply_ns,hit,score,result,ready_ns,"
              "policy,dq_ns,scale_done_ns,qbuf_ns,cpu_ns,serial,skipped,dq_total,q_total,driver_breaks,send_lost,restart\n",s->log)<0) {
        side_trace_close(s);
        return -1;
    }
    return 0;
}

void side_trace_note(void *ctx, const struct side_observation *item)
{
    struct side_trace *s=ctx;
    if (s->log && s->log_rows>=SIDE_ROWS && side_trace_open(s,s->metrics_path)) {
        ++s->errors;
        fprintf(stderr,"side metrics rotation failed, logging stopped\n");
    }
    if (!s->log) { ++s->skipped; return; }
    const struct side_packet *m=item->packet;
    const struct match_decision *d=item->decision;
    if (fprintf(s->log,"%u,%u,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%d,%.6f,%s,%" PRIu64 ","
                "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d\n",
            item->generation,m->generation,m->driver_seq,m->driver_ns,d->source.epoch,
            d->source.seq,item->now_ns,m->detection.hit,(double)m->detection.score,
            match_reason(d->result),m->ready_ns,side_name(item->mode),m->dq_ns,
            m->scale_ns,m->qbuf_ns,m->cpu_ns,m->serial,m->skipped,m->dq_total,m->q_total,
            m->breaks,m->send_lost,d->restart_streak)<0) {
        ++s->errors;
        ++s->skipped;
        side_trace_close(s);
        fprintf(stderr,"side metrics write failed, logging stopped\n");
        return;
    }
    ++s->log_rows;
}
