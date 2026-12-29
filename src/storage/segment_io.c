#define _GNU_SOURCE
#include "segment_io.h"
#include "names.h"
#include "volume.h"
#include <errno.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000 + t.tv_nsec;
}

int segment_open(struct segment_io *io, int fd, const struct segment_spec *spec)
{
    char name[560];
    *io=(struct segment_io){0};
    int error=journal_acquire(&io->lease,fd,spec->base);
    if (error) return error;
    if (!volume_unused(fd,spec->base)) return errno;
    snprintf(name,sizeof name,"%s.part",spec->base);
    io->video=volume_create(fd,name);
    if (!io->video) return errno ? errno : EIO;
    snprintf(name,sizeof name,"%s.packets.part",spec->base);
    io->index=volume_create(fd,name);
    if (!io->index || fputs("frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start\n",io->index)<0)
        return errno ? errno : EIO;
    io->opened_ns=now_ns();
    return 0;
}

static int io_error(struct segment_io *io, int error, const char *stage)
{
    if (error && !io->reported) io->reported=volume_fault(io->volume,error,stage);
    return error;
}

int segment_open_volume(struct segment_io *io, struct volume *v, const struct segment_spec *spec)
{
    if (!volume_attached(v)) {
        *io=(struct segment_io){.volume=v};
        return io_error(io,ESTALE,"open-identity");
    }
    int rc=segment_open(io,v->fd,spec);
    io->volume=v;
    return io_error(io,rc,"open");
}

int segment_write(struct segment_io *io, const struct rec *p)
{
    if (!io->have_data) {
        if (!p->key) return EPROTO;
        io->epoch=p->epoch;
        io->first_driver=p->driver_seq;
        io->first_ms=p->ts_ms;
    } else {
        if (p->epoch!=io->epoch) return EPROTO;
        if (p->seq==io->seq) {
            if (p->pkt!=io->pkt+1 || p->media_ns!=io->stamp || p->driver_seq!=io->driver)
                return EPROTO;
        } else {
            if (p->seq!=io->seq+1 || p->pkt || p->media_ns<=io->stamp) return EPROTO;
            uint64_t delta=p->media_ns-io->stamp;
            if (delta>io->max_interval) io->max_interval=delta;
            if (p->driver_seq!=io->driver+1 || p->gap!=PRE_CONTIGUOUS) ++io->gaps;
        }
    }
    errno=0;
    if (io->observe) {
        io->observe(io->context,1);
        errno=0;
    }
    size_t written=fwrite(p->data,1,p->len,io->video);
    int saved=errno;
    int failed=written!=(size_t)p->len || ferror(io->video);
    if (io->observe) io->observe(io->context,0);
    if (failed)
        return io_error(io,saved ? saved : EIO,"video-write");
    errno=0;
    if (fprintf(io->index,"%u,%u,%.3f,%.3f,%d,%d\n",p->seq,p->pkt,p->ts_ms,p->cap_ms,p->len,p->key)<0 || ferror(io->index))
        return io_error(io,errno ? errno : EIO,"index-write");
    io->have_data=1;
    io->bytes+=p->len;
    io->last_ms=p->ts_ms;
    io->seq=p->seq;
    io->pkt=p->pkt;
    io->driver=p->driver_seq;
    io->stamp=p->media_ns;
    return 0;
}

/* A segment can already have a non-storage error when fclose reports a
 * delayed write failure. Keep the original receipt, but fence the volume. */
struct output_stream {
    FILE *file;
    struct segment_io *io;
};

static int close_stream(struct output_stream *stream, int error)
{
    FILE *f=stream->file;
    struct segment_io *io=stream->io;
    stream->file=NULL;
    if (!f) return error;
    if (ferror(f)) {
        int failure=io_error(io,error ? error : (errno ? errno : EIO),"stream");
        if (!error) error=failure;
    }
    if (!error) {
        errno=0;
        if (fflush(f) || ferror(f)) error=io_error(io,errno ? errno : EIO,"flush");
        else if (fdatasync(fileno(f))) error=io_error(io,errno,"fdatasync");
    }
    errno=0;
    if (fclose(f)) {
        int closed=io_error(io,errno ? errno : EIO,"close");
        if (!error) error=closed;
    }
    return error;
}

static int publish(int fd,const char *base,const char *src,const char *dst)
{
    char from[560],to[560];
    snprintf(from,sizeof from,"%s%s",base,src);
    snprintf(to,sizeof to,"%s%s",base,dst);
    return volume_publish(fd,from,to) ? (errno ? errno : EIO) : 0;
}

static int commit_segment(struct segment_io *io, int fd, const struct segment_slot *s, int error)
{
    const struct segment_spec *m=&s->spec;
    if (!error && (!io->have_data || io->seq!=s->last_seq || io->pkt!=s->last_pkt ||
                   io->epoch!=s->epoch)) error=EPROTO;
    struct output_stream video={io->video,io}, index={io->index,io};
    io->video=io->index=NULL;
    error=close_stream(&video,error);
    error=close_stream(&index,error);
    if (error) return error;
    if (io->volume && !volume_attached(io->volume))
        return io_error(io,ESTALE,"seal-identity");
    char file[sizeof m->base*6],reason[sizeof s->reason*6],name[560];
    if (event_escape(file,sizeof file,m->base) || event_escape(reason,sizeof reason,s->reason))
        return EINVAL;
    snprintf(name,sizeof name,"%s.pending.json",m->base);
    struct output_stream j={volume_create(fd,name),io};
    if (!j.file) return errno ? errno : EIO;
    errno=0;
    if (fprintf(j.file,
        "{\"schema\":2,\"file\":\"%s.h264\",\"trigger_seq\":%u,"
        "\"trigger_ts_ms\":%.1f,\"close_reason\":\"%s\",\"bytes\":%zu,\"duration_ms\":%.1f,"
        "\"event_id\":%u,\"segment_index\":%u,\"coalesced\":%u,\"cooldown_skipped\":%u,"
        "\"disk_free_mb\":%ld,\"first_ts_ms\":%.1f,\"last_ts_ms\":%.1f,"
        "\"requested_pre_sec\":%d,\"requested_post_sec\":%d,\"actual_preroll_ms\":%.1f,"
        "\"timestamp_source\":\"%s\",\"detection_pipeline\":%s,\"trigger_source_frame_seq\":%u,"
        "\"trigger_source_epoch\":%u,\"trigger_result_applied_ns\":%" PRIu64 ","
        "\"detector_generation\":%u,\"write_error\":false,\"epoch\":%u,"
        "\"first_driver_seq\":%u,\"last_driver_seq\":%u,\"source_gap_count\":%u,"
        "\"max_source_interval_ns\":%" PRIu64 ",\"opened_mono_ns\":%" PRIu64 "}\n",
        file,m->trigger,m->trigger_ms,reason,io->bytes,io->last_ms-io->first_ms,
        m->event,m->segment,s->merged,m->skipped,m->free_mb,io->first_ms,io->last_ms,
        m->pre,m->post,m->segment ? 0.0 : m->trigger_ms-io->first_ms,
        m->driver_clock ? "v4l2-monotonic" : "dqbuf-monotonic",m->pipeline ? "true" : "false",
        m->source_seq,m->source_epoch,m->applied_ns,m->generation,io->epoch,io->first_driver,
        io->driver,io->gaps,io->max_interval,io->opened_ns)<0) error=errno ? errno : EIO;
    error=close_stream(&j,error);
    if (error) return error;
    commit_point("raw-files");
    error=journal_prepare(fd,io->lease.jobs,m->base,m->event,m->segment);
    if (error) return error;
    commit_point("prepared");
    if ((error=publish(fd,m->base,".part",".h264"))) return error;
    commit_point("video");
    if ((error=publish(fd,m->base,".packets.part",".packets.csv"))) return error;
    commit_point("index");
    if (fsync(fd)) return io_error(io,errno,"directory-fsync");
    commit_point("payload-sync");
    /* Digest calculation and sync can outlive the original directory name. */
    if (io->volume && !volume_attached(io->volume))
        return io_error(io,ESTALE,"publish-identity");
    if ((error=publish(fd,m->base,".pending.json",".json"))) return error;
    commit_point("metadata");
    if (fsync(fd)) return io_error(io,errno,"directory-fsync");
    commit_point("sealed");
    return 0;
}

int segment_finish(struct segment_io *io, int fd, const struct segment_slot *s, int error)
{
    int result=commit_segment(io,fd,s,error);
    if (!error && result) io_error(io,result,"commit");
    journal_release(&io->lease);
    return result;
}
