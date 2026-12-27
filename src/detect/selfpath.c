#define _GNU_SOURCE
#include "selfpath.h"
#include "release.h"
#include "../resource/monotonic.h"
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int launch(struct side_session *s, const struct side_config *cfg)
{
    if (!side_plan_allowed(&cfg->plan,s->mode,1,cfg->contiguous)) { errno=EINVAL; return -1; }
    int pair[2];
    char gen[16], parent[24], score[32], obj[32];
    posix_spawn_file_actions_t act;
    if (socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0,pair)) return -1;
    snprintf(gen,sizeof(gen),"%u",++s->generation);
    snprintf(parent,sizeof(parent),"%ld",(long)getpid());
    snprintf(score,sizeof(score),"%.9g",cfg->score);
    snprintf(obj,sizeof(obj),"%.9g",cfg->object_threshold);
    char *args[] = {"evrec","--selfpath-worker",gen,(char*)cfg->device,(char*)cfg->model,
                    score,obj,parent,cfg->contiguous ? "contiguous" : "reference",
                    (char *)side_name(s->mode),NULL,NULL,NULL};
    if (cfg->plan.observe) {
        args[10]=(char *)backend_name(cfg->plan.inference.backend);
        args[11]=(char *)mean_name(cfg->plan.inference.mean);
    }
    int rc = posix_spawn_file_actions_init(&act);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&act,pair[1],3);
        if (!rc) rc = posix_spawn(&s->pid,"/proc/self/exe",&act,NULL,args,environ);
        posix_spawn_file_actions_destroy(&act);
    }
    close(pair[1]);
    if (rc) { close(pair[0]); s->pid=0; errno=rc; return -1; }
    s->fd = pair[0];
    s->retired_at = 0;
    s->health = DETECT_LOADING;
    s->last_key = (struct result_key){0};
    s->last_result = MATCH_COUNT;
    /* First tick follows a completed main frame. Preserve that anchor
     * across a worker-only restart. Capture recovery clears the window. */
    struct main_sample anchor=s->match.samples[s->match.latest];
    int have_anchor=s->match.have_main;
    match_begin(&s->match,s->generation,ep_now());
    s->prior=(struct side_cadence){0};
    if (have_anchor) match_main(&s->match,anchor);
    fprintf(stderr,"selfpath start gen=%u pid=%ld ns=%llu\n",s->generation,(long)s->pid,
            (unsigned long long)s->match.started_ns);
    return 0;
}

enum retire_mode { DROP_CHANNEL, FINAL_STOP, REQUEST_RELEASE };

/* Return a private fd only to the synchronous owner. No later tick can
 * receive from the retired generation. */
static int retire(struct side_session *s, const struct side_config *cfg, const char *why,
                  enum retire_mode mode)
{
    int channel=-1;
    if (s->fd >= 0) {
        const struct result_window *w = &s->match;
        fprintf(stderr,"selfpath retire gen=%u pid=%ld reason=%s ns=%llu rx=%llu accepted=%llu positive=%llu",
                s->generation,(long)s->pid,why,(unsigned long long)ep_now(),
                (unsigned long long)w->received_total,(unsigned long long)w->totals[MATCH_ACCEPT],
                (unsigned long long)w->positive_total);
        for (int i=MATCH_GENERATION;i<MATCH_DEFER;++i)
            fprintf(stderr," %s=%llu",match_reason(i),(unsigned long long)w->totals[i]);
        fprintf(stderr," pending=%d\n",s->pending);
        if (mode!=DROP_CHANNEL && s->pid>0 && !s->retired_at)
            channel=s->fd;
        else
            close(s->fd);
        s->fd = -1;
    }
    s->online = s->pending = 0;
    cfg->reset();
    if (s->pid > 0 && !s->retired_at) {
        s->retired_at = ep_now();
        if (channel>=0 && mode==REQUEST_RELEASE) {
            const struct side_release request={SIDE_RELEASE_REQUEST,s->generation,0,0};
            if (send(channel,&request,sizeof(request),MSG_DONTWAIT|MSG_NOSIGNAL)!=sizeof(request)) {
                close(channel);
                channel=-1;
            }
        } else if (channel>=0) {
            /* Wake the peer's poll with EOF. Keep our receive half alive
             * through waitpid: a result already past the last stopping
             * check must still be able to send. Never apply that result. */
            if (shutdown(channel,SHUT_WR)<0) {
                fprintf(stderr,"selfpath stop gen=%u shutdown errno=%d\n",s->generation,errno);
                if (cfg->plan.observe) s->worker_fault=1;
                close(channel);
                channel=-1;
            }
        }
        kill(s->pid,SIGTERM);
    }
    return channel;
}

static void health(struct side_session *s, const struct side_config *cfg, uint64_t now)
{
    const struct result_window *w = &s->match;
    const enum detect_health status = match_health(w,now);
    if (status != s->health) {
        static const char *const names[] = {"loading","ok","no_valid_result","no_driver_clock","silent"};
        const struct main_sample *slot = &w->samples[s->last_key.driver_seq % MATCH_SLOTS];
        fprintf(stderr,"selfpath health=%s gen=%u pid=%ld ns=%llu epoch=%u driver=%u "
                "packet_ns=%llu main_ns=%llu result=%s last_rx=%llu last_valid=%llu accepted=%llu\n",
                names[status],s->generation,(long)s->pid,(unsigned long long)now,
                w->epoch,s->last_key.driver_seq,(unsigned long long)s->last_key.stamp_ns,
                (unsigned long long)(slot->driver_seq==s->last_key.driver_seq ? slot->stamp_ns : 0),
                match_reason(s->last_result),(unsigned long long)w->received_ns,
                (unsigned long long)w->accepted_ns,(unsigned long long)w->totals[MATCH_ACCEPT]);
        s->health = status;
    }
    if (s->online && !match_fresh(w,now)) {
        s->online = 0;
        cfg->reset();
    }
}

void selfpath_tick(struct side_session *s, const struct side_config *cfg)
{
    uint64_t now = ep_now();
    if (s->pid > 0) {
        int status;
        pid_t r = waitpid(s->pid,&status,WNOHANG);
        if (r == s->pid || (r < 0 && errno == ECHILD)) {
            fprintf(stderr,"selfpath exit gen=%u pid=%ld status=%d ns=%llu\n",s->generation,
                    (long)s->pid,r<0 ? -1 : status,(unsigned long long)now);
            if (cfg->plan.observe) s->worker_fault=1;
            s->pid=0;
            retire(s,cfg,"exit",DROP_CHANNEL);
            s->retry_at=now+500000000;
        }
    }
    if (!s->pid) {
        if (now >= s->retry_at && launch(s,cfg)) {
            if (cfg->plan.observe) s->worker_fault=1;
            fprintf(stderr,"selfpath spawn gen=%u ns=%llu errno=%d\n",s->generation,
                    (unsigned long long)now,errno);
            s->retry_at=now+1000000000;
        }
        return;
    }
    if (s->retired_at) {
        if (now-s->retired_at > 500000000) kill(s->pid,SIGKILL);
        return;
    }
    struct pollfd p = {.fd=s->fd,.events=POLLIN};
    int ready = poll(&p,1,0);
    if (ready < 0 && errno == EINTR) return;
    if (ready < 0 || (p.revents & (POLLHUP|POLLERR|POLLNVAL))) {
        retire(s,cfg,"channel",DROP_CHANNEL);
        return;
    }
    for (int i=0;i<16;++i) {
        struct side_packet m;
        if (s->pending) {
            m=s->pending_packet;
            s->pending=0;
        } else {
            ssize_t n=recv(s->fd,&m,sizeof(m),MSG_DONTWAIT|MSG_TRUNC);
            if (n<0 && (errno==EAGAIN || errno==EINTR)) break;
            if (n!=sizeof(m)) { retire(s,cfg,"packet",DROP_CHANNEL); return; }
            match_rx(&s->match,ep_now());
        }
        now=ep_now();
        s->last_key=(struct result_key){m.generation,m.driver_seq,m.driver_ns};
        struct match_decision d=side_evaluate(&s->match,&s->prior,s->mode,cfg->joint,&m,now);
        s->last_result=d.result;
        if (d.result==MATCH_DEFER) {
            s->pending_packet=m;
            s->pending=1;
            break;
        }
        if (d.result!=MATCH_ACCEPT || d.restart_streak) cfg->reset();
        if (d.result==MATCH_ACCEPT) {
            cfg->accept(&m.detection,&d.source,now);
            s->online=1;
        }
        if (cfg->trace) {
            const struct side_observation item={&m,&d,now,s->generation,s->mode};
            cfg->trace(cfg->trace_ctx,&item);
        }
    }
    health(s,cfg,ep_now());
    if (s->health==DETECT_SILENT) retire(s,cfg,"no_messages",DROP_CHANNEL);
}

int selfpath_stop(struct side_session *s, const struct side_config *cfg)
{
    int channel=-1;
    if (s->fd>=0 || !s->retired_at) channel=retire(s,cfg,"stop",FINAL_STOP);
    int killed=0;
    for (int i=0;s->pid>0 && i<100;++i) {
        int status;
        pid_t r=waitpid(s->pid,&status,WNOHANG);
        if (r==s->pid || (r<0 && errno==ECHILD)) {
            if (cfg->plan.observe && (r<0 || !WIFEXITED(status) || WEXITSTATUS(status))) {
                s->worker_fault=1;
                fprintf(stderr,"observation worker stop gen=%u status=%d\n",s->generation,r<0?-1:status);
            }
            s->pid=0;
            break;
        }
        /* Time spent waiting for a receipt or reopening the main queue
         * counts against the existing exit budget. */
        uint64_t elapsed=ep_now()-s->retired_at;
        if (!killed && (i==25 || elapsed>=UINT64_C(250000000))) {
            kill(s->pid,SIGKILL);
            killed=1;
        }
        if (elapsed>=UINT64_C(1000000000)) break;
        usleep(10000);
    }
    if (channel>=0) close(channel);
    return s->pid>0 || s->worker_fault ? -1 : 0;
}

static int released(int fd, const struct side_session *s)
{
    const uint64_t deadline=s->retired_at+UINT64_C(200000000);
    struct pollfd p={.fd=fd,.events=POLLIN};
    for (;;) {
        uint64_t now=ep_now();
        if (now>=deadline) return 0;
        int timeout=(int)((deadline-now+999999)/1000000);
        int rc=poll(&p,1,timeout);
        if (rc<0 && errno==EINTR) continue;
        if (rc<=0 || !(p.revents&POLLIN)) return 0;
        struct side_release ack;
        ssize_t n=recv(fd,&ack,sizeof(ack),MSG_TRUNC|MSG_DONTWAIT);
        if (n<0 && errno==EINTR) continue;
        /* The channel may still hold a final frame. It must never be
         * applied to the next epoch or mistaken for a release receipt. */
        if (n==sizeof(struct side_packet)) continue;
        now=ep_now();
        if (n!=sizeof(ack) || ack.kind!=SIDE_CAPTURE_RELEASED ||
            ack.generation!=s->generation || ack.begin_ns<s->retired_at ||
            ack.end_ns<ack.begin_ns || ack.end_ns>now || now>deadline) return 0;
        fprintf(stderr,"selfpath released gen=%u begin_ns=%llu end_ns=%llu received_ns=%llu\n",
                s->generation,(unsigned long long)ack.begin_ns,
                (unsigned long long)ack.end_ns,(unsigned long long)now);
        return 1;
    }
}

int selfpath_prepare_reopen(struct side_session *s, const struct side_config *cfg)
{
    int fd=retire(s,cfg,"stop",REQUEST_RELEASE);
    if (fd>=0) {
        int safe=released(fd,s);
        close(fd);
        if (safe) return 0;
    }
    if (s->pid>0)
        fprintf(stderr,"selfpath synchronous recovery gen=%u\n",s->generation);
    return selfpath_stop(s,cfg);
}
