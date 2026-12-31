/*
 * #68 录像主循环。make entrance-next 将它作为 C 模块编译。
 * main.cpp 持有媒体会话，调用 recorder_run 并在退出时释放资源。
 *
 * 主路确认 MPP 归还输入并完成 V4L2 回队后才发布编码包。
 * 副路结果经匹配与新鲜度检查后参与事件决策。录像从预录环的
 * 可解码关键帧开始，写入器异步写段，交付进程核验并发布 MP4。
 *
 * 启动方式与配置见 docs/improvement/entrance-delivery.md。
 */
#define _GNU_SOURCE
#if defined(HAVE_RGA) && !defined(HAVE_RKNN)
#error "evrec RGA-only builds are unsupported; enable HAVE_RKNN with HAVE_RGA"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <time.h>
#include <stdint.h>
#include <limits.h>
#include <pthread.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <dirent.h>
#include "../preview/rtsp_hub.h"
#include "../storage/segment_writer.h"
#include "../health/frame_metrics.h"
#include "../detect/pipeline.h"
#include "../health/progress_guard.h"
#include "../health/channel.h"
#include "../health/capture_gaps.h"
static struct progress_channel monitor;
static struct capture_gaps main_gaps;
#include "../config/recorder_options.h"
#include "../storage/names.h"
#include "../storage/volume.h"
#include "../event/preroll.h"
#include "../event/policy.h"
#include "../event/shadow.h"
#include "../health/detection_stats.h"
#include "../health/result_rate.h"
#include "../health/side_trace.h"
static struct preroll g_history;
static struct event_policy g_policy;
static int g_new_episode;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
static struct confirmation g_confirmed;
#endif
static struct volume g_volume;
static struct progress_guard g_progress;
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <math.h>
#ifdef HAVE_RKNN
#include <rknn_api.h>
#endif
#ifdef HAVE_RGA
#include <rga/im2d.h>
#include <rga/rga.h>
#endif
#include <linux/videodev2.h>
#include <linux/dma-buf.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>

static unsigned g_pre_seq;      /* pre 窗口首帧的绝对 seq */
static unsigned long g_pushed;  /* 累计入环帧数(诊断) */
static int g_events, g_max_events;
static size_t ring_limit = 64u << 20;
static double t0_ms;
static volatile sig_atomic_t g_trigger;
static volatile sig_atomic_t g_stop;	/* SIGTERM: 优雅退出 */
static const char *g_trig_path;
static int g_osd;		/* --osd 烧 OSD; 默认关闭, 不加参数行为不变 */
static int g_detect_pipeline, g_pipeline_selfcheck;
static const char *g_side_dev;
static int g_side_contiguous;
static int g_side_poll;

static unsigned g_event_side_generation;
static int g_side_available;
static unsigned g_capture_epoch;
static struct ep_job g_dp_trigger_source, g_event_trigger_source;
static uint64_t g_dp_trigger_applied_ns, g_event_trigger_applied_ns;
static int g_input_dmabuf;       /* opt-in MPP-owned capture pool; no implicit fallback */
static int g_recover = 2;	/* --recover N: 链路故障重开设备次数(0=不恢复) */
/* --fault-sim dqbuf:N[,N...]: 第 N 次 DQBUF 强制失败(仅测试) */
static int g_fault_dqbuf[8];
static int g_fault_done[8];
static int g_fault_cnt;
static unsigned g_dqbuf_calls;
static struct evm_context g_frame_metrics;
static const char *g_frame_metrics_path;

static void frame_metrics_exit(void)
{
	if (evm_finish(&g_frame_metrics) < 0)
		fprintf(stderr, ">>> 帧观测写入失败\n");
}

/* 恢复后连续采到多少帧才算"链路稳定", 稳定后恢复计数复位 */
#define RECOVER_STABLE_FRAMES 30

static double now_ms(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void on_sig(int s)
{
	(void)s;
	g_trigger = 1;
}

/* 与 on_sig 分开: 退出信号绝不能顺带触发一次录像 */
static void on_term(int s)
{
	(void)s;
	g_stop = 1;
	rtsp_hub_set_stop();
}

/* ---------------- V4L2 ---------------- */
#include "media.h"
// Non-owning access from callbacks. Each executable runs one recorder.
static struct recorder_media *media_io;
#define cap (media_io->capture)

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
		/* g_stop 只由 SIGTERM 置位; 置位后不再重试 EINTR,
		 * 让阻塞中的 DQBUF 真正返回, 主线程才能 join 发送线程并退出 */
	} while (r < 0 && errno == EINTR && !g_stop);
	return r;
}

/*
 * 只释放采集侧: STREAMOFF -> munmap -> REQBUFS(count=0) -> close.
 * MPP 编码器与 RTSP 服务端一律不动 —— 恢复链路时它们必须活下来,
 * 否则 RTSP 客户端会断开、编码参数集也要重建。
 */
static void cap_release(void) { capture_close(&cap); }

static int cap_open(const char *dev, int w, int h, int nbufs)
{
	if (capture_open(&cap, dev, w, h, nbufs, g_input_dmabuf, g_osd, xioctl))
		return -1;
	++g_capture_epoch;
	progress_guard_on_streamon(&g_progress, ep_now());
	evm_new_epoch(&g_frame_metrics);
	return 0;
}

/* Only validated DQBUF metadata crosses this boundary. Independent of
 * status publication, packet count and whether the recorder is supervised. */
static void note_main_dq(uint32_t seq, uint64_t driver_ns, uint64_t dq_ns)
{
	progress_guard_on_dq(&g_progress, dq_ns);
	monitor.latest.gaps=capture_gaps_dq(&main_gaps,g_capture_epoch,seq,driver_ns);
	monitor.latest.dq_ns=dq_ns;
	monitor.latest.driver_seq=seq;
}

/* ---------------- OSD: 源帧 seq + 相对时间(烧在 NV12 的 Y 平面) ---------------- */
/* 5x7 点阵, 每行 5 bit; 沿用历史字形(0-9 : . # t) */
static const unsigned char font5x7[14][7] = {
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},	/* 0 */
	{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},	/* 1 */
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},	/* 2 */
	{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},	/* 3 */
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},	/* 4 */
	{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},	/* 5 */
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},	/* 6 */
	{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},	/* 7 */
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},	/* 8 */
	{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},	/* 9 */
	{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00},	/* : */
	{0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},	/* . */
	{0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A},	/* # */
	{0x04,0x04,0x0E,0x04,0x04,0x05,0x02},	/* t */
};

static unsigned g_osd_seq;	/* 源帧序号, 与写进 .json 的 seq/frame_seq 同源 */
static double g_osd_ms;		/* 相对首帧的毫秒数, 与 .json 的 ts_ms 同口径 */
static int g_ts_flags = -1;	/* 首帧的 V4L2_BUF_FLAG_TIMESTAMP_*(<0=还没见过帧) */

/* NV12 的 Y 平面单字节写: 步长用 S_FMT 回填的 stride, 不是 width */
static void put_y_px(unsigned char *y_plane, int stride, int W, int H,
		     int x, int y, unsigned char v)
{
	if (x < 0 || y < 0 || x >= W || y >= H)
		return;
	y_plane[(size_t)y * stride + x] = v;
}

static int glyph_idx(char ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch == ':')
		return 10;
	if (ch == '.')
		return 11;
	if (ch == '#')
		return 12;
	if (ch == 't')
		return 13;
	return -1;
}

static void draw_text(unsigned char *y_plane, int stride, int W, int H,
		      int x, int y0, const char *s, int sc)
{
	for (; *s; s++) {
		int gi = glyph_idx(*s), r, cc;

		if (gi < 0) {		/* 空格: 只前进 */
			x += 4 * sc;
			continue;
		}
		for (r = 0; r < 7; r++) {
			for (cc = 0; cc < 5; cc++) {
				int on = (font5x7[gi][r] >> (4 - cc)) & 1;
				int dy, dx;

				for (dy = 0; dy < sc; dy++)
					for (dx = 0; dx < sc; dx++)
						put_y_px(y_plane, stride, W, H,
							 x + cc * sc + dx,
							 y0 + r * sc + dy,
							 on ? 255 : 0);
			}
		}
		x += 6 * sc;
	}
}

/* 左上角两行: "#<seq>" / "t mm:ss.mmm" (相对首帧) */
static void draw_osd(unsigned char *y_plane, int stride, int W, int H)
{
	char l1[32], l2[32];
	unsigned el = g_osd_ms > 0 ? (unsigned)(g_osd_ms + 0.5) : 0;
	int sec = (int)(el / 1000), ms = (int)(el % 1000);
	int x, y;

	snprintf(l1, sizeof(l1), "#%u", g_osd_seq);
	snprintf(l2, sizeof(l2), "t %02d:%02d.%03d", sec / 60, sec % 60, ms);
	/* 先铺黑底再画白字, 保证任何背景上都可读(与 camd 同) */
	for (y = 2; y < 2 + 2 * 9 * 2 + 4; y++)
		for (x = 2; x < 2 + 14 * 12 + 4; x++)
			put_y_px(y_plane, stride, W, H, x, y, 0);
	draw_text(y_plane, stride, W, H, 4, 4, l1, 2);
	draw_text(y_plane, stride, W, H, 4, 4 + 16, l2, 2);
}

/* ---------------- MPP ---------------- */
#define encoder (media_io->codec)
static unsigned long long g_input_copy_bytes;
/* Adapter for the recorder loop and its recovery hooks. Only the
 * session module owns MPP handles and the exact-return protocol. */
#define g_mpi encoder.mpi
#define g_ctx encoder.ctx
#define g_fsize encoder.fsize
#define g_fbuf encoder.fbuf
#define g_shared_frame encoder.shared_frame
#define g_submitted_task encoder.submitted_task
#define g_input_returned encoder.input_returned

static int shared_cpu_sync(int fd, unsigned long long flags)
{
	struct dma_buf_sync sync = { .flags = flags };
	int ret, retries = 0;

	do {
		ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN) && !g_stop && ++retries < 4);
	return ret;
}

/* Task mode exposes the exact input returned by MPP; enqueue alone does not
 * authorize QBUF.  The capture buffer stays out of V4L2 until this round trip. */
static int enc_init(int w, int h, int stride, int kbps, int fps, int gop)
{
	return encoder_open(&encoder,w,h,stride,kbps,fps,gop,g_input_dmabuf);
}
static void enc_release(void) { encoder_close(&encoder); }
#define shared_submit(f) encoder_submit(&encoder,(f))
#define shared_get_packet(p) encoder_packet(&encoder,(p))


/* ---------------- ① RGA 缩放(验证移植的最小一步) ---------------- */
static int g_detect, g_rga_w = 640, g_rga_h = 360;
static int g_npu_input_dmabuf;
#define OBJ_THRESH 0.35f
#define NMS_THRESH 0.45f
#define MAX_BOX 512
static float g_obj_thresh = OBJ_THRESH;
#define MAX_OUT 16
static float g_det_score = 0.45f;   /* 触发所需分数 */
static int g_det_frames = 3;        /* 连续命中帧数 */
static unsigned g_det_every = 1;     /* sample one in N captured frames */
static int g_streak;
static int g_det_announced;	    /* 本轮连击是否已打过"检测触发" */
/* S1(事件治理,docs/37): 事件延长判定用 last_detect_ms,不用 streak ——
 * 检测偶尔漏一帧会清 streak,但"目标是否持续在场"应以最近一次命中时间
 * 加 post 窗口来判;streak 只保留触发门限语义。 */
static double g_last_detect_ms; /* 最近一次检测命中(ms,同 ring ts 基准) */
/* docs/37 §5 要求 JSON 自描述: 事件期间被合并的触发数、事件开始前冷却期
 * 被跳过的触发数。计数必须放在检测侧"每次连击 episode"上 —— 放在主循环
 * 触发门会每帧都命中, 按帧放大(命中帧率 12 fps 就是 12 倍)。 */
static unsigned g_ev_coalesced;		/* 本事件期间被合并的触发数 */
static unsigned g_ev_cdskip_pend;	/* 冷却期内累计(等下一个事件认领) */
static unsigned g_ev_cdskip;		/* 本事件开始前冷却期跳过数 */
static int ev_active(void);
/* 观测(docs/37 §8.1): "连击开始/检测触发"只在状态变化时打印, 连续命中
 * 35 秒也只有 2 行 —— 据此无法区分"没有命中"与"一直命中但不打印", T3 的
 * 判读卡在这里。补两类客观计数: 5 秒一行的命中率统计 + 连击结束一行。
 * 纯观测, 不改变任何判定逻辑(命中仍按单帧 score 门限刷新 last_detect_ms)。 */
static struct detection_stats g_detection;
static double g_det_next_ms = 5000.0;		/* 下次统计打印(相对 t0_ms) */
static double g_det_end_ms;			/* 上次"连击结束"打印时刻 */
/* ---------------- ② RKNN 推理(只统计 det 数与最大分, 不画框) ---------------- */
static const char *g_model = "/root/npu/examples/yolov8/model/yolov8n_rk3568_i8.rknn";
static unsigned g_det_total, g_det_max;
static float g_score_max;

#ifdef HAVE_RKNN
static int open_detector(void)
{
	const struct detector_config cfg = {g_model,g_det_score,g_obj_thresh,
		g_npu_input_dmabuf,g_side_contiguous,g_pipeline_selfcheck};
	return detector_open(&media_io->detection,&cfg);
}
static void npu_account(const struct ep_detection *d, double t, int observe)
{
	struct detection_stats *win = &g_detection;
	detection_count(win,d);
	g_det_total += (unsigned)d->nd;
	if ((unsigned)d->nd > g_det_max) g_det_max = (unsigned)d->nd;
	if (d->maxscore > g_score_max) g_score_max = d->maxscore;
	if (t - t0_ms < g_det_next_ms) return;

	double avg;
	char mean[32] = "n/a";
	if (rgb_average(win,&avg)) snprintf(mean,sizeof(mean),"%.1f",avg);
	if (observe) {
		printf("observation window hits=%u accepted=%u peak=%.3f samples=%u mean=%s\n",
		       win->hits,win->frames,win->peak,win->samples,mean);
	} else {
		printf(">>> 检测统计 %.0fs: 命中 %u/%u 帧 (%.0f%%), "
		       "峰值 %.3f, 输入均值 %s, streak=%d, "
		       "最近命中 %.1fs 前\n",
		       (t - t0_ms) / 1000.0, win->hits,win->frames,
		       100.0 * win->hits / win->frames,win->peak,mean,g_streak,
		       g_last_detect_ms > 0 ? (t - g_last_detect_ms) / 1000.0 : -1.0);
	}
	fflush(stdout);
	g_det_next_ms += 5000.0;
	*win = (struct detection_stats){0};
}

static void npu_apply(const struct ep_detection *d)
{
	{	/* 触发判定: 目标类 + 分数门限, 且必须连续 N 帧。
		 * P5: 只在状态变化时打印, 不再每帧一行 ——
		 *   ① 连击开始(streak 0->1)一行: 本次连击的首帧分数;
		 *   ② 本次连击首次达标(streak 达到 g_det_frames)一行:
		 *      "检测触发", 报达标帧的 streak 与分数。
		 * 预热期主循环会把 g_trigger 复位(见 main 里"预热未满"),
		 * 因此不能用 "!g_trigger" 判断是否打印 —— 那样预热期每帧都会
		 * 重开一次门限, A1 曾连刷 28 行(streak=3..30)。这里用
		 * g_det_announced 记住"本轮连击已报过", 预热复位 g_trigger
		 * 不会影响它; 置位仍用 s >= g_det_frames, 预热结束后哪怕
		 * streak 已经很大也能立刻触发。连击中断(streak 归零)或事件
		 * 完成时清 g_det_announced, 下一轮连击照常各打一行。 */
		int hit = d->hit, s;

		if (hit) {
			s = g_streak = event_streak(g_streak, 1);
			/* S1: 命中即刷新"目标在场"时刻(事件延长判定唯一依据);
			 * 与主循环 ts 同用 CLOCK_MONOTONIC, 基准一致 */
			g_last_detect_ms = now_ms(CLOCK_MONOTONIC);
			if (s == 1 && g_det_frames > 1)
				printf(">>> 检测连击开始 streak=1 score=%.3f "
				       "(阈值 %.2f, 需连续 %d 帧)\n",
				       (double)d->score, (double)g_det_score,
				       g_det_frames);
			if (s >= g_det_frames) {
				if (!g_det_announced) {
					g_det_announced = 1;
					printf(">>> 检测触发 streak=%d score=%.3f\n",
					       s, (double)d->score);
					/* 本 episode 落在哪: 冷却期 -> 记跳过;
					 * 事件进行中 -> 记合并(docs/37 §5) */
					g_new_episode = 1;
				}
				g_trigger = 1;
			}
		} else {
			/* 观测: 连击结束必须可见 —— T3 的正确判读是"整段
			 * 没有出现任何一行连击结束"(说明 streak 一次没断),
			 * 而不是"没有命中日志"。噪声场景可能逐帧翻转, 节流 1 行/秒。 */
			if (g_streak > 0 &&
			    now_ms(CLOCK_MONOTONIC) - g_det_end_ms > 1000.0) {
				double tnow = now_ms(CLOCK_MONOTONIC);

				g_det_end_ms = tnow;
				printf(">>> 检测连击结束 streak=%d (最近命中 %.1fs 前)\n",
				       g_streak, g_last_detect_ms > 0 ?
				       (tnow - g_last_detect_ms) / 1000.0 : -1.0);
				fflush(stdout);
			}
			g_streak = event_streak(g_streak, 0);
			g_trigger = g_new_episode = 0;
			g_det_announced = 0;
		}
	}
	npu_account(d,now_ms(CLOCK_MONOTONIC),0);
}
#endif


#if defined(HAVE_RKNN) && defined(HAVE_RGA)
#include "evrec_detect_pipeline.h"
#include "../detect/worker.h"
#include "../config/observation_model.h"
static struct side_session side = {.fd=-1};
static struct side_config side_cfg;
static struct side_trace side_log;
static struct result_clock accepted_clock;

/* The observation branch has no event writer, business confirmation or
 * last-seen update. Its separate half-rate counter is for comparison only. */
static struct shadow_events observed;
static uint64_t observed_accepted, observed_samples;
static void observe_reset(void) { shadow_break(&observed); }
static void side_observe(const struct ep_detection *d, const struct main_sample *src, uint64_t now)
{
	shadow_accept(&observed,src->epoch,side.generation,src->driver_seq,src->stamp_ns,
	              d->hit,g_det_frames,SIDE_MAX_GAP_NS);
	++observed_accepted;
	if (rgb_present(d)) ++observed_samples;
	struct result_rate rate;
	if (rate_update(&accepted_clock,src->epoch,side.generation,side.match.totals[MATCH_ACCEPT],
	                now,UINT64_C(5000000000),&rate))
		fprintf(stderr,"observation epoch=%u gen=%u accepted_delta=%" PRIu64
		        " valid_delta_ns=%" PRIu64 " accepted_hz=%.6f\n",
		        src->epoch,side.generation,rate.count,rate.span_ns,1e9*rate.count/rate.span_ns);
	npu_account(d,now/1000000.0,1);
}

static void side_apply(const struct ep_detection *d, const struct main_sample *src, uint64_t now)
{
	npu_apply(d);
	if (d->hit && g_trigger && g_streak >= g_det_frames && !g_confirmed.accepted)
		g_confirmed = (struct confirmation){src->epoch, side.generation, src->seq,
			src->driver_seq, src->stamp_ns, now, g_new_episode};
	g_trigger = g_new_episode = 0;
}

/* Compose once. Even the SDK/full reference can run without event effects. */
static struct side_config recorder_side_config(struct side_plan plan)
{
	return (struct side_config){.device=g_side_dev,.model=g_model,
		.score=g_det_score,.object_threshold=g_obj_thresh,.contiguous=g_side_contiguous,
		.joint=g_side_poll,.accept=plan.observe ? side_observe : side_apply,
		.reset=plan.observe ? observe_reset : dp_reset_streak,.plan=plan};
}

static void side_tick(void) { selfpath_tick(&side, &side_cfg); }
static int side_stop(void) { return selfpath_stop(&side, &side_cfg); }

/* Serial debug and the compatibility two-slot pipeline share the same
 * typed detector. The entrance profile runs inference only in its worker. */
static int process_detection(const struct v4l2_buffer *b, int input_fd, uint32_t seq,
                             uint64_t dq_ns, double media_ms, double *stage,
                             double *scale_ms, double *infer_ms)
{
	int slot = 0;
	if (g_detect_pipeline) {
		++g_dp_eligible;
		slot = ep_reserve(&g_dp);
		if (slot < 0) return -1;
	}
	if (detector_scale(media_io->detection,cap.map[b->index],cap.w,cap.h,cap.stride,input_fd,slot))
		return -1;
	*scale_ms = now_ms(CLOCK_MONOTONIC) - *stage;
	*stage += *scale_ms;
	if (g_detect_pipeline) {
		struct ep_job job = {g_capture_epoch,seq,b->sequence,dq_ns,media_ms};
		return ep_submit(&g_dp,slot,&job);
	}
	struct ep_detection result;
	if (detector_run(media_io->detection,slot,0,&result)) return -1;
	npu_apply(&result);
	*infer_ms = now_ms(CLOCK_MONOTONIC) - *stage;
	*stage += *infer_ms;
	return 0;
}

static int worker_init(const struct side_config *cfg)
{
	const struct detector_config model = {cfg->model,cfg->score,cfg->object_threshold,
		1,cfg->contiguous,0};
	if (detector_open_options(&media_io->detection,&model,cfg->plan.inference,
	                          cfg->plan.observe ? OBSERVATION_SHA256 : NULL)) return -1;
	return detector_prefill(media_io->detection,1);
}

/* Stable entry points for the deployed rkcammon timing probes. */
static __attribute__((noinline,noclone)) int rga_scale_to(const void *data, unsigned w, unsigned h, unsigned stride, int fd)
{
	return detector_scale(media_io->detection,data,w,h,stride,fd,0);
}
static __attribute__((noinline,noclone)) int npu_infer(struct ep_detection *out)
{
	return detector_run(media_io->detection,0,1,out);
}
#endif

/* ---------------- 环形缓冲 ---------------- */
/* A standalone event starts only where SPS and PPS precede an IDR in the
 * same packet. Other packetization is rejected until explicitly supported. */
static int h264_packet_flags(const unsigned char *p, int len)
{
	int i, flags = 0;

	for (i = 0; i + 3 < len; i++) {
		if (p[i] != 0 || p[i + 1] != 0)
			continue;
		if (p[i + 2] == 1) {
			int t = p[i + 3] & 0x1f;

			if (t == 7)
				flags |= 2;
			else if (t == 8)
				flags |= 4;
			else if (t == 5) {
				flags |= 1;
				if ((flags & 6) == 6)
					flags |= 8;
			}
			i += 2;
		}
	}
	return flags;
}

static struct segment_writer g_writer;
static int g_segment_failed, g_wait_for_key;
/* S3: 分段语义 —— event_id 跨段不变; segment_index 每切一段 +1;
 * max-duration 切段不进 cooldown(docs/37 §3.2)。 */
static unsigned g_ev_event_seq;		/* 进程内事件序号: 命名与 event_id 同源 */
static unsigned g_ev_event_id;		/* 当前事件的 event_id(跨段不变) */
static unsigned g_ev_segment;		/* 当前事件内段号(0 基) */
static int g_max_event_sec;
/* S4: cooldown + 磁盘水位(docs/37 §3.2/§3.3) */
static int g_cooldown_sec;		/* --cooldown, 0=关(默认) */
static int g_disk_min_mb = VOL_LIMIT_MB;

static int ev_active(void)
{
	return g_policy.phase == EVENT_RECORDING;
}

static double g_ev_first_ts, g_ev_last_ts;	/* 媒体跨度: 首包/末包 ts_ms */
#define EV_BUF_CAP (4u << 20) /* 4 MiB event write batch, not a per-packet fsync */
static int g_pre_seconds, g_post_seconds;
static char g_out_base[512];		/* 事件输出前缀(带运行时间戳, main 里赋值) */


/* S2: 事件开启 —— 开 .part, 从 ring 写 pre-roll(自 IDR 到 ring 尾),
 * 之后 ring_push 的新包按包级游标(g_ev_last_pkts)过滤。 */

static struct rec *ring_at(int i);	/* 前向声明 */

/* S3: ring 内最新的 IDR 下标。续段(pre_i<0)必须从这里起写:
 * 旧实现把 pre_i<0 当成"从 ring 头写", 每段都把整个环(最多
 * --ring-mb)的历史再写一遍 —— 板上实测段体积 2.1/4.0/6.1/8.1MB
 * 逐段递增就是这个原因, 且新段开头是任意历史帧而非 IDR。 */
static int ring_last_idr(void)
{
	const int ring_cnt = g_history.count;
	int i;

	for (i = ring_cnt - 1; i >= 0; i--)
		if (ring_at(i)->key)
			return i;
	/* 环内无 IDR(切段条件保证不会走到): 宁可只写尾包, 也不把整个环
	 * 倒进新段 —— 后者正是旧实现"每段体积递增"的来源。 */
	return -1;
}

/* S3(docs/37 §3.2): "事件是否仍在场" —— 切段续录与收尾共用同一判据:
 * 最近一次命中/触发落在 post 窗口内才允许续段, 否则事件到此结束。
 * 没有这条门, 切段链会在无目标时自我续命(旧 S3 板上实测: 镜头无人
 * 仍连录 5 段、只有 SIGTERM 能停 —— 无限录 = 磁盘写满)。
 * 手动触发模式没有检测命中刷新 g_last_detect_ms, 触发时刻已写入该值
 * (见主循环), 因此 max-event-sec 到点即收尾, 行为可预期。 */

static int start_volume(const char *out)
{
	const char *slash = strrchr(out, '/');
	const char *expected = getenv("ENTRANCE_RUN_IDENTITY");
	char directory[512] = ".";
	if (slash) {
		size_t n = slash == out ? 1 : (size_t)(slash - out);
		if (n >= sizeof directory) return -1;
		memcpy(directory, out, n);
		directory[n] = 0;
	}
	if (volume_open_at(&g_volume, directory, g_disk_min_mb, -1, expected))
		return -1;
	time_t now = time(NULL);
	struct tm tmv;
	char stamp[16];
	if (!localtime_r(&now, &tmv) ||
	    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv) != 15) return -1;
	int n = snprintf(g_out_base, sizeof g_out_base, "%s_%s", out, stamp);
	if (n < 0 || n >= (int)sizeof g_out_base) return -1;
	fprintf(stderr, "recording volume=%s state=%d free_mb=%ld\n",
		g_volume.identity, g_volume.policy.state, g_volume.policy.free_mb);
	return 0;
}

static long disk_free_mb(void)
{
	return volume_space(&g_volume, ep_now() / 1000000, NULL);
}

static int disk_allow(void)
{
	int allowed;
	volume_space(&g_volume, ep_now() / 1000000, &allowed);
	return allowed;
}

/* 公共: 按 (事件序号, 段号) 开 .part + 写 pre-roll + 置包游标。
 * event_id / segment 由调用方决定, 本函数不改写它们 —— 旧实现每次
 * open 都把 g_ev_segment 归零、重新生成 event_id, 续段因此变成"新事件"。
 * 命名: 段 0 = PREFIX-NN, 续段 = PREFIX-NN-sN; NN 只随事件递增。 */

/* 事件完成: 计数 + 复位事件级状态(段号归零, 下一事件从 0 起)。
 * 只做计数与清理; --max-events 的 break 留给主循环。
 * 注意: 段文件落盘不调用本函数 —— 分段落盘 ≠ 事件完成。 */
static void evw_event_finish(void)
{
	g_events = (int)g_policy.ended;
	g_ev_segment = 0;
	g_ev_event_id = 0;
	g_pre_seq = 0;
	g_trigger = 0;
}

/* S4 评审修正: 事件结束的唯一收口 —— 打印 + 计数 + cooldown 置位。
 * 所有结束路径(目标离场 / 水位停录 / 续段失败)都只调它一次。
 * 旧实现里 disk_low 分支先 finish 又掉进 else 再 finish: g_events 双计、
 * 日志打两遍(第二次 event_id 已被清零)、还误报"续段失败"。
 * cooldown 只认 target_left: 切段(水位/时长)不该压制下一个真实目标。 */
static void evw_event_end(const char *reason)
{
	if (!ev_active()) return;
	event_ended(&g_policy, reason, ep_now(), g_cooldown_sec, g_max_events);
	printf(">>> 事件 %u 结束(末段索引 %u, %s)\n", g_ev_event_id, g_ev_segment, reason);
	evw_event_finish();
}

/* S2: 事件收尾 —— flush+close+rename+JSON。close_reason 由调用方给。
 * S3: 本函数只负责"落一段", 不再自增 g_events —— 分段落盘不等于
 * 事件完成, 事件计数由调用方在事件真正结束时 +1(--max-events 语义)。 */

/* Ownership transfers only on success. The caller retains d on failure. */
static struct rec *ring_at(int i)
{
	return preroll_at(&g_history, i);
}

static int push_recording_packet(struct rec packet, unsigned fps)
{
	if (preroll_push(&g_history, packet, ring_limit, fps)) return -1;
	struct rec *r = ring_at(g_history.count - 1);
	++g_pushed;
	if (ev_active() && !g_segment_failed) {
		if (sw_append(&g_writer,g_ev_event_id,g_ev_segment,r)) g_segment_failed=1;
		else g_ev_last_ts = r->ts_ms;
	}
	return 0;
}

#include "dispatch.h"
static struct frame_batch pending_frame;

static int g_rtsp_port;			/* 0=关闭, --rtsp PORT 开启 */

/* 丢掉恢复前编码器里残留的包: 否则旧包会顶着恢复后的新 frame_seq 入环,
 * .json/OSD 的序号就和码流内容对不上了。最多清 64 个, 防驱动异常时死循环。 */
static void enc_drain_packets(void)
{
	MppPacket pkt = NULL;
	int guard = 0;

	/* Shared task mode has no outstanding input after a successful frame. */
	if (g_input_dmabuf)
		return;
	while (g_mpi->encode_get_packet(g_ctx, &pkt) == MPP_OK && pkt &&
	       ++guard < 64) {
		mpp_packet_deinit(&pkt);
		pkt = NULL;
	}
}

/* The encoder and its input buffer survive capture recovery.  A newly
 * negotiated layout must therefore match the layout they were created for. */
static int capture_matches_encoder(int w, int h, unsigned stride, size_t capacity)
{
	size_t pixels, bytes;
	int i;

	if (w <= 0 || h <= 0 || cap.w != (unsigned)w || cap.h != (unsigned)h ||
	    cap.stride != stride || !cap.stride ||
	    cap.nbufs <= 0 || (size_t)cap.nbufs > sizeof(cap.len) / sizeof(cap.len[0]))
		return 0;
	if ((size_t)cap.stride > SIZE_MAX / cap.h)
		return 0;
	pixels = (size_t)cap.stride * cap.h;
	if (pixels > SIZE_MAX / 3)
		return 0;
	bytes = pixels * 3 / 2;
	if (bytes > capacity)
		return 0;
	for (i = 0; i < cap.nbufs; i++)
		if (cap.len[i] < bytes)
			return 0;
	return 1;
}

/* Return the cumulative attempt count on success, zero for a retryable
 * open failure, or -1 when capture must stop. */
static int reopen_main_once(const char *dev, int w, int h, int i, unsigned expected_stride)
{
	if (g_shared_frame || g_submitted_task) {
		fprintf(stderr, "capture recovery refused: MPP still owns input\n");
		return -1;
	}
	/* SIGTERM 后不再重开: 保证优雅退出的 2s 上限不被坏设备拖长 */
	if (i >= g_recover || g_stop)
		return -1;
	uint64_t start_ns=ep_now();
	cap_release();
	uint64_t released_ns=ep_now();
	if (g_stop)
		return -1;
	int r = cap_open(dev, w, h, 4);
	if (g_frame_metrics.enabled)
		fprintf(stderr,"capture recovery main_close_ns=%llu released_ns=%llu open_done_ns=%llu rc=%d\n",
			(unsigned long long)start_ns,(unsigned long long)released_ns,
			(unsigned long long)ep_now(),r);
	printf(">>> 恢复 第 %d/%d 次: 重开设备 %s\n", i + 1, g_recover,
	       r == 0 ? "成功" : "失败");
	fflush(stdout);
	if (r < 0)
		return 0;
	if (!capture_matches_encoder(w, h, expected_stride, g_fsize)) {
		fprintf(stderr,
			">>> 恢复格式与编码器不一致: %ux%u stride=%u, 原为 %dx%d stride=%u; 停止恢复\n",
			cap.w, cap.h, cap.stride, w, h, expected_stride);
		cap_release();
		return -1;
	}
	enc_drain_packets();
	/* 恢复后立刻要一个 IDR: 录像环/事件切片从这里重新对齐; RTSP
	 * 发送端等 IDR, EACH_IDR 模式下参数集随该 IDR 一起补发 */
	if (g_stop || g_mpi->control(g_ctx, MPP_ENC_SET_IDR_FRAME, NULL) != MPP_OK) {
		fprintf(stderr, "capture recovery: IDR unavailable\n");
		cap_release();
		return -1;
	}
	rtsp_hub_notify_recover();	/* H1: hub 内部重置发送端状态 */
	return i + 1;
}

/* The previous generation may only own its private detector during
 * the first reopen attempt. No new frames, matches, retries or worker
 * launches until reaped. */
static int link_recover(const char *dev, int w, int h, int used)
{
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev) {
		g_side_available=0;
		if (selfpath_prepare_reopen(&side,&side_cfg)) {
			fprintf(stderr,"capture recovery blocked: selfpath stop failed\n");
			return -1;
		}
		match_begin(&side.match,side.generation,ep_now());
	}
#endif
	/* An unsuccessful open clears cap. Keep the original encoder layout
	 * across retries, and never carry a retired worker into another try. */
	const unsigned expected_stride=cap.stride;
	do {
		int result=reopen_main_once(dev,w,h,used,expected_stride);
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_side_dev && side.pid>0) {
			int rc=side_stop();
			if (g_frame_metrics.enabled)
				fprintf(stderr,"capture recovery old_gen=%u reap_done_ns=%llu rc=%d\n",
					side.generation,(unsigned long long)ep_now(),rc);
			if (rc) return -1;
		}
#endif
		if (result) return result;
	} while (++used < g_recover);
	return -1;
}

/* 预览分发由 src/preview/rtsp_hub.c 管理，各连接独立推进。 */

/* With detection enabled, report stage cost per processed capture frame.
 * Sampling can skip RGA/RKNN on some frames; selected work remains serial.
 * The reciprocal of stage cost is not end-to-end measured FPS. */
static double g_t_rga, g_t_npu, g_t_enc;	/* 累计 ms */
static unsigned long g_t_frames;		/* 累计帧数 */
static double g_t_next_ms = 5000.0;		/* 下次打印时刻(相对 t_start) */

static void stage_report(void)
{
	const size_t ring_bytes = g_history.bytes;
	double tot;

	if (!g_t_frames)
		return;
	tot = g_t_rga + g_t_npu + g_t_enc;
	if (g_detect_pipeline) {
		printf(">>> 并行采集主路径(不含检测线程): RGA %.2f + 编码/归还 %.2f ms/帧 frames=%lu ring=%zu/%zu\n", g_t_rga/g_t_frames, g_t_enc/g_t_frames, g_t_frames, ring_bytes, ring_limit);
		return;
	}
	printf(">>> 阶段耗时(均值, %lu 帧): RGA %.2f + RKNN %.2f + 编码 %.2f "
	       "= %.2f ms/帧 -> %.1f fps\n",
	       g_t_frames, g_t_rga / g_t_frames, g_t_npu / g_t_frames,
	       g_t_enc / g_t_frames, tot / g_t_frames,
	       tot > 0 ? 1000.0 * (double)g_t_frames / tot : 0.0);
	fflush(stdout);
}

/* --fault-sim dqbuf:N[,N...]: 解析注入点(仅测试用) */
static int parse_fault_sim(const char *s)
{
	const char *p;
	int maxn = (int)(sizeof(g_fault_dqbuf) / sizeof(g_fault_dqbuf[0]));

	if (strncmp(s, "dqbuf:", 6) != 0)
		return -1;
	p = s + 6;
	while (*p) {
		char *end = NULL;
		long n;

		if (g_fault_cnt >= maxn)
			return -1;
		n = strtol(p, &end, 10);
		if (end == p || n <= 0 || n > 100000000L)
			return -1;
		g_fault_dqbuf[g_fault_cnt++] = (int)n;
		p = end;
		if (*p == ',')
			p++;
		else if (*p)
			return -1;
	}
	return g_fault_cnt > 0 ? 0 : -1;
}

/* 第 N 次 DQBUF 强制返回 -1(模拟链路断开), 每个注入点只生效一次 */
static int fault_sim_dqbuf(void)
{
	int i;

	g_dqbuf_calls++;
	for (i = 0; i < g_fault_cnt; i++)
		if (!g_fault_done[i] && g_fault_dqbuf[i] == (int)g_dqbuf_calls) {
			g_fault_done[i] = 1;
			fprintf(stderr, ">>> [fault-sim] 第 %u 次 DQBUF 注入失败\n",
				g_dqbuf_calls);
			fflush(stderr);
			errno = EIO;
			return -1;
		}
	return 0;
}

static void discard_preroll(void)
{
	preroll_clear(&g_history);
}

static void app_release(void)
{
	#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	dp_release();
	#endif
	recorder_media_close(media_io);
	discard_preroll();
}

/* One bounded wait. Return to the outer loop even on a side-only wakeup or
 * EINTR so writer failure, SIGTERM and the deadline all remain observable. */
enum main_wait { WAIT_AGAIN, WAIT_READY, WAIT_FAULT, WAIT_STOP };

static enum main_wait main_deadline(int *wait_ms)
{
	uint64_t now = ep_now();
	enum progress_status s = progress_guard_check(&g_progress, now, g_stop, wait_ms);
	if (s == PROGRESS_STOP)
		return WAIT_STOP;
	if (s == PROGRESS_OK)
		return WAIT_READY;
	fprintf(stderr, "capture timeout=%s epoch=%u now_ns=%llu stream_on_ns=%llu "
		"last_dq_ns=%llu last_complete_ns=%llu\n",
		s == PROGRESS_FIRST_TIMEOUT ? "first" : "steady", g_capture_epoch,
		(unsigned long long)now, (unsigned long long)g_progress.stream_on_ns,
		(unsigned long long)g_progress.last_valid_dq_ns,
		(unsigned long long)g_progress.last_complete_ns);
	return WAIT_FAULT;
}

static enum main_wait wait_capture(struct pollfd *inputs, nfds_t count, int *side_due)
{
	int wait_ms, rc, saved;
	enum main_wait s = main_deadline(&wait_ms);
	*side_due = 0;
	if (s != WAIT_READY)
		return s;
	rc = poll(inputs, count, wait_ms);
	saved = errno;
	s = main_deadline(&wait_ms);
	if (s != WAIT_READY)
		return s;
	if (rc < 0 && saved == EINTR)
		return WAIT_AGAIN;
	if (rc < 0 || (inputs[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
		fprintf(stderr, "capture poll error=%d revents=0x%x\n",
			rc < 0 ? saved : 0, inputs[0].revents);
		return WAIT_FAULT;
	}
	*side_due = !rc || (count > 1 && inputs[1].revents);
	return inputs[0].revents & POLLIN ? WAIT_READY : WAIT_AGAIN;
}

static int capture_dq(struct v4l2_buffer *b)
{
	/* Unlike setup ioctls, an interrupted nonblocking DQ must recheck time. */
	return ioctl(cap.fd, VIDIOC_DQBUF, b);
}

struct event_runtime {
	struct timespec trig_mtime;
	int pre_ready;
	double preroll_unready_since;
	unsigned trig_seq;
	double trig_ts;
	const char *end_reason;
};

enum tick_result { TICK_OK, TICK_STOP, TICK_MAX, TICK_ERROR };

static int start_segment(struct event_runtime *run, int from, int rotate)
{
	struct segment_spec spec = {
		.event=rotate ? g_ev_event_id : g_ev_event_seq+1,
		.segment=rotate ? g_ev_segment+1 : 0,
		.trigger=run->trig_seq, .trigger_ms=run->trig_ts,
		.source_epoch=g_event_trigger_source.epoch, .source_seq=g_event_trigger_source.seq,
		.applied_ns=g_event_trigger_applied_ns, .generation=g_event_side_generation,
		.driver_clock=g_ts_flags==1, .pre=g_pre_seconds, .post=g_post_seconds,
		.pipeline=g_detect_pipeline, .free_mb=disk_free_mb(),
		.skipped=rotate ? g_ev_cdskip : g_ev_cdskip_pend
	};
	int n = rotate ? snprintf(spec.base,sizeof spec.base,"%s-%02u-s%u",g_out_base,spec.event,spec.segment) :
		snprintf(spec.base,sizeof spec.base,"%s-%02u",g_out_base,spec.event);
	if (n<0 || n>=(int)sizeof spec.base ||
	    sw_begin(&g_writer,&spec,&g_history,from,rotate,g_ev_coalesced)) return -1;
	g_ev_segment=spec.segment;
	monitor.latest.trigger_kind=g_detect ? (g_side_dev ? 3 : 2) : 1;
	monitor.latest.trigger_seq=g_detect ? spec.source_seq : spec.trigger;
	g_ev_event_seq=g_ev_event_id=spec.event;
	g_ev_first_ts=ring_at(from)->ts_ms;
	g_ev_last_ts=ring_at(g_history.count-1)->ts_ms;
	if (!rotate) {
		g_ev_coalesced=0;
		g_ev_cdskip=spec.skipped;
		g_ev_cdskip_pend=0;
	}
	return 0;
}

static void writer_receipts(void)
{
	struct segment_ack a;
	while (sw_collect(&g_writer,&a)) {
		fprintf(stderr,"segment event=%u index=%u opened=%d status=%s errno=%d ns=%llu\n",
			a.event,a.segment,a.opened,a.error ? "FAILED" : "SEALED",a.error,
			(unsigned long long)ep_now());
		if (a.error) {
			g_wait_for_key=1;
			if (ev_active() && a.event==g_ev_event_id) g_segment_failed=1;
		}
	}
}

/* Only the recorder main loop reports. Detector traffic and writer
 * activity must never stand in for successful encoder returns. */
static void report_progress(unsigned phase)
{
	if (!monitor.active) return;
	uint64_t now=ep_now();
	channel_control(&monitor);
	if (!monitor.pending && now<monitor.next_ns && phase==monitor.latest.phase) return;
	struct progress_sample *p=&monitor.latest;
	p->epoch=g_capture_epoch;
	p->cooldown_until_ns=g_policy.cooldown_until_ns;
	p->dq_ns=g_progress.last_valid_dq_ns;
	p->event=g_ev_event_id;
	p->segment=g_ev_segment;
	p->first_us=(uint64_t)(g_ev_first_ts*1000.);
	p->last_us=(uint64_t)(g_ev_last_ts*1000.);
	rtsp_sample(p,now);
	if ((g_writer.started || phase==DRAINING) && !pthread_mutex_trylock(&g_writer.lock)) {
		p->writer_ns=now;
		p->admitted=g_writer.next_ticket;
		p->opened=g_writer.opened;
		p->refused=g_writer.refused;
		p->throttled=g_writer.throttled &&
			(g_writer.bytes>g_writer.max_bytes/2 || g_writer.count>g_writer.max_count/2 ||
			 g_writer.slot[0].error || g_writer.slot[1].error);
		p->seal_ns=g_writer.seal_ns;
		p->queue_bytes=g_writer.bytes;
		p->queue_peak=g_writer.peak_bytes;
		p->sealed=g_writer.sealed;
		p->failed=g_writer.failed;
		p->writer_progress=g_writer.progress;
		p->busy=0;
		for (int i=0;i<2;++i) {
			enum segment_phase state=g_writer.slot[i].phase;
			if (state==SW_PENDING || state==SW_OPENED) p->busy=1;
		}
		pthread_mutex_unlock(&g_writer.lock);
	}
	if (!pthread_mutex_trylock(&g_volume.lock)) {
		struct volume_policy current=g_volume.policy;
		volume_ready(&current,now/1000000);
		p->volume_state=current.state;
		p->volume_sample_ms=current.sampled_ms;
		p->free_mb=current.free_mb;
		pthread_mutex_unlock(&g_volume.lock);
	}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev) {
		p->generation=side.generation;
		p->health=side.health;
		p->received=side.match.received_total;
		p->accepted=side.match.totals[MATCH_ACCEPT];
		p->positive=side.match.positive_total;
		p->valid_ns=side.match.accepted_ns;
		p->result_source_ns=side.online ? side.match.accepted_source_ns : 0;
		p->result_ready_ns=side.online ? side.match.accepted_ready_ns : 0;
		p->streak=g_streak;
		for (unsigned i=0;i<6;i++) p->reject[i]=side.match.totals[i+1];
	}
#endif
	channel_publish(&monitor,now,phase);
}

/* Single main-thread adapter. Media comes from the encoded ring, while
 * cooldown, retriggers and IDR deadlines use the processing clock. */
static enum tick_result event_tick(struct event_runtime *run, unsigned frame_seq,
				   int pre_sec, int post_sec, uint64_t now_ns)
{
	struct stat st;
	const double ts = (double)now_ns / 1000000.0;
	const double warmup_timeout_ms = 60000.0;
	enum gap_reason gap;
	int pre_i = preroll_start(&g_history, pre_sec, &gap);
	struct rec *tail = ring_at(g_history.count - 1);
	if (!tail || tail->seq != frame_seq || tail->epoch != g_capture_epoch) {
		run->end_reason = "missing_encoded_frame";
		return TICK_ERROR;
	}
	if (pre_i >= 0 && !run->pre_ready) {
		run->pre_ready = 1;
		printf(">>> 预录就绪: 已覆盖 %d 秒并包含起始 IDR\n", pre_sec);
	} else if (pre_i < 0) {
		if (run->pre_ready || (gap != PRE_CONTIGUOUS && g_history.gaps == 1)) {
			if (run->pre_ready || tail->gap != PRE_CONTIGUOUS)
				fprintf(stderr, "preroll_gap epoch=%u driver=%u cause=%s\n",
					tail->epoch, tail->driver_seq, preroll_reason(gap));
			if (run->pre_ready) run->preroll_unready_since = ts;
			run->pre_ready = 0;
		}
		if (ts - run->preroll_unready_since >= warmup_timeout_ms) {
			fprintf(stderr, "preroll_timeout gaps=%llu rejected=%u\n",
				(unsigned long long)g_history.gaps, g_policy.gap_rejections);
			if (!g_detect || g_side_dev || g_detect_pipeline) {
				run->end_reason = "preroll_timeout";
				return TICK_ERROR;
			}
			/* Serial detection remains available for debugging. */
			run->preroll_unready_since = ts;
		}
	}
	if (g_trig_path && !stat(g_trig_path, &st) &&
	    (run->trig_mtime.tv_sec != st.st_mtim.tv_sec || run->trig_mtime.tv_nsec != st.st_mtim.tv_nsec)) {
		run->trig_mtime = st.st_mtim;
		g_trigger = 1;
	}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev && g_confirmed.accepted) {
		struct confirmation c;
		if (consume_confirmation(&g_confirmed,g_capture_epoch,side.generation,
		                         now_ns,MATCH_AGE_NS,&c) && g_side_available) {
			g_dp_trigger_source = (struct ep_job){.epoch=c.epoch,.seq=c.seq,.driver_seq=c.driver};
			g_dp_trigger_applied_ns = c.accepted;
			g_trigger = 1;
			g_new_episode = c.episode;
		} else fprintf(stderr,"event cancelled source=%u stale or invalid session\n",c.driver);
	}
#endif
	int request = g_trigger;
	if (request) g_trigger = 0;
	int due = ev_active() && g_max_event_sec > 0 &&
		g_ev_last_ts - g_ev_first_ts >= (double)g_max_event_sec * 1000.0;
	int idr = due ? ring_last_idr() : -1;
	struct event_input in = {
		.now_ns=now_ns, .hit_ns=(uint64_t)(g_last_detect_ms * 1000000.0),
		.post_ns=(uint64_t)post_sec * 1000000000, .idr_wait_ns=2000000000,
		.stop=g_stop, .writable=disk_allow(), .ready=run->pre_ready,
		.unavailable=g_side_dev && !g_side_available,
		.request=request, .manual=!g_detect, .new_episode=g_new_episode,
		.due=due, .key=idr >= 0 && ring_at(idr)->seq == frame_seq
	};
	g_new_episode = 0;
	const unsigned suppressed = g_policy.suppressed;
	struct event_decision decision = event_step(&g_policy, in);
	g_ev_cdskip_pend += g_policy.suppressed - suppressed;
	g_ev_coalesced = g_policy.merged;
	if (g_stop) return TICK_STOP;
	if (g_segment_failed) {
		g_segment_failed=0;
		g_wait_for_key=1;
		evw_event_end("write_error");
		return g_max_events && g_events>=g_max_events ? TICK_MAX : TICK_OK;
	}
	if (decision.action == EVENT_REJECT) {
		unsigned reason = !strcmp(decision.reason,"cooldown") ? BLOCK_COOLDOWN :
		                  !strcmp(decision.reason,"disk_low") ? BLOCK_SPACE : BLOCK_PREROLL;
		const char *why=decision.reason;
		if (reason==BLOCK_SPACE) {
			pthread_mutex_lock(&g_volume.lock);
			if (g_volume.policy.state!=VOL_LOW) { why="storage_unavailable"; reason=BLOCK_WRITER; }
			pthread_mutex_unlock(&g_volume.lock);
		}
		++monitor.latest.open_reject[reason];
		fprintf(stderr, "event rejected reason=%s epoch=%u driver=%u pre=%s\n",
			why, tail->epoch, tail->driver_seq,
			run->pre_ready ? "ready" : preroll_reason(gap));
	} else if (decision.action == EVENT_OPEN) {
		if (monitor.latest.admission) {
			if (monitor.latest.admission & ADMISSION_BACKLOG) ++monitor.latest.open_reject[BLOCK_BACKLOG];
			if (monitor.latest.admission & ADMISSION_WRITER) ++monitor.latest.open_reject[BLOCK_WRITER];
			fprintf(stderr,"event rejected reason=admission flags=%u seq=%u\n",
				monitor.latest.admission,frame_seq);
			return TICK_OK;
		}
		if (g_detect_pipeline || g_side_dev) {
			g_event_trigger_source = g_dp_trigger_source;
			g_event_trigger_applied_ns = g_dp_trigger_applied_ns;
		}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_side_dev) g_event_side_generation = side.generation;
#endif
		run->trig_seq = frame_seq;
		run->trig_ts = tail->ts_ms;
		g_pre_seq = ring_at(pre_i)->seq;
		if (g_wait_for_key || start_segment(run,pre_i,0)) {
			++monitor.latest.open_reject[g_wait_for_key ? BLOCK_PREROLL : BLOCK_CAPACITY];
			fprintf(stderr,"event rejected reason=writer_unavailable epoch=%u seq=%u\n",tail->epoch,tail->seq);
			return TICK_OK;
		}
		event_opened(&g_policy, in.now_ns);
		fprintf(stderr, "[evw] open event_id=%u trigger=%u pre_seq=%u epoch=%u\n",
			g_ev_event_id, run->trig_seq, g_pre_seq, tail->epoch);
	} else if (decision.action == EVENT_REQUEST_IDR) {
		if (g_mpi->control(g_ctx, MPP_ENC_SET_IDR_FRAME, NULL) != MPP_OK) {
			run->end_reason = "idr_request_failed";
			return TICK_ERROR;
		}
	} else if (decision.action == EVENT_END || decision.action == EVENT_ROTATE) {
		if (decision.action == EVENT_ROTATE && !g_stop && !monitor.latest.admission && !start_segment(run,idr,1)) {
			printf(">>> 分段 %u (event_id=%u, IDR 边界)\n", g_ev_segment,g_ev_event_id);
		} else {
			const char *why=g_stop ? "sigterm" :
				decision.action==EVENT_ROTATE ? "rotation_refused" : decision.reason;
			if (decision.action==EVENT_ROTATE)
				fprintf(stderr,"rotation refused event=%u seq=%u\n",g_ev_event_id,frame_seq);
			if (sw_seal(&g_writer,why,g_ev_coalesced)) why="write_error";
			evw_event_end(why);
			if (g_max_events && g_events >= g_max_events) {
				return TICK_MAX;
			}
		}
	}
	return TICK_OK;
}

static void usage(void)
{
	printf(
"用法: ./evrec -d <video> -w <宽> -h <高> -o <输出前缀> [选项]\n"
"\n"
"必填/常用:\n"
"  -d DEV            采集设备, 如 /dev/video5\n"
"  -w W              宽, 如 1920\n"
"  -h H              高, 如 1080 (单独写 -h 则打印本帮助)\n"
"  -o PREFIX         输出前缀, 生成 PREFIX-<时间>-<序号>.h264/.json\n"
"  --pre SEC         事件前保留秒数 (默认 3)\n"
"  --post SEC        事件后继续录秒数 (默认 2)\n"
"  --ring-mb MB      环形缓冲上限(默认 24)\n"
"  --kbps KBPS       编码码率 (默认 8000)\n"
"  --fps FPS         编码标称帧率 (默认 30；应与相机配置一致)\n"
"  --gop FRAMES      IDR 周期 (默认等于标称帧率)\n"
"  --encoder-input M copy(默认) 或 dmabuf(MPP 采集池共享输入，无隐式回退)\n"
"  --frame-metrics P 可选独立 CSV，最多 4096 帧，退出后写出；默认关闭\n"
"\n"
"触发:\n"
"  --trigger FILE    监听文件 mtime 变化触发; 不给则等 SIGUSR1\n"
"  --max-event-sec N 单段最长秒数: 到点且 ring 尾为 IDR 时切段,\n"
"                    event_id 跨段不变, segment_index+1; 目标已离场则\n"
"                    直接收尾不再续段(实际段长最多超 1 个 GOP)\n"
"  --max-events N    最多录 N 个事件(0=不限, 默认 0)\n"
"  --cooldown S      事件结束后的冷却秒数(target_left 后, 0=关)\n"
"  --disk-min-mb M   磁盘低于 M MB 停录, 回升 M+1000 才恢复(默认 1000;\n"
"                    量的是 -o 前缀所在文件系统)\n"
"\n"
"检测(内置 YOLOv8n):\n"
"  --detect          启用检测, 命中即自动触发\n"
"  --model PATH      RKNN 模型路径\n"
"  --npu-input MODE  copy(默认) 或 dmabuf(共享 RGB 输入, runtime 转换)\n"
"  --det-score F     命中分数阈值 (默认 0.45)\n"
"  --det-frames N    连续命中帧数才触发 (默认 3)\n"
"  --detect-every N  每 N 个采集帧检测一次 (1..120, 默认 1)\n"
"  --detect-pipeline 双RGB槽并行自动检测，要求detect/dmabuf/every=1；忽略SIGUSR1\n"
"  --detect-selfpath DEV  同源 ISP 小图检测，副路独立重开，要求detect/dmabuf/every=1\n"
"  --selfpath-contiguous  副路按 INT8 类别平面扫描\n"
"  --selfpath-poll        主循环同时等待采集和副路结果\n"
"  --selfpath-policy MODE fifo (default), latest15 (30 Hz source), latest, deadline100\n"
"  --selfpath-observe     仅观测，不触发录像。要求 contiguous 和 latest15 或 latest\n"
"  --selfpath-output MODE sdk (默认) 或 nc8，仅观测模式可指定\n"
"  --selfpath-mean MODE   full (默认) 或 sampled，仅观测模式可指定\n"
"  --pipeline-selfcheck 仅生成图像验证双槽输入，不打开摄像头\n"
"  --obj-thresh F    objectness 阈值 (默认 0)\n"
"  --rga-size WxH    RGA 缩放目标 (默认 640x360)\n"
"\n"
"OSD(叠加源帧序号与时间戳):\n"
"  --osd / --no-osd  开/关, 默认关(不开参数时行为与旧版一致)\n"
"\n"
"RTSP 推流(多客户端):\n"
"  --rtsp [PORT]     开推流, 省略端口=8554, 0=关闭(默认关闭)\n"
"  --rtsp-clients N  最大并发播放客户端数(默认 4, 超出的 PLAY 收 453)\n"
"  --rtsp-deadline-s N  慢客户端硬上限: 连续 N 秒零发送进展判死(默认 5)\n"
"  --ts-offset N    RTP 时间戳注入偏移(回绕测试用, 默认 0=关); 例:\n"
"                   --ts-offset $((0xFFFFFFFF-90000*60)) 使 ts 在第 60s 回绕\n"
"  --rtsp-ring N     推流分发环深度(包数, 默认 30)\n"
"  --rtsp-ring-mb M  推流分发环字节上限(MB, 默认 8; 双上限, 字节优先逐出)\n"
"  --rtp-trace FILE  每个 RTP 包一行(seq/ts/mark/nal/fu/s/e/payload/send),\n"
"                    仅 --rtsp 时生效; 默认关闭, 不影响正常发送路径\n"
"\n"
"链路恢复与退出:\n"
"  --recover N       链路故障后重开设备次数 (默认 2, 0=不恢复)\n"
"  --fault-sim dqbuf:N  第 N 次 DQBUF 强制失败(仅测试, 可逗号列多个)\n"
"\n"
"运行时指标: 每秒 `rtsp: conn= play=N/M sent= epoch= rej453= fds=` 加每个\n"
"            客户端一行 `rtsp cN: sent=包/字节 skip= evict= dead= lag= idle=`;\n"
"            evict=被环逐出(被动丢), skip=等 IDR 主动跳帧, dead=发送判死\n");
}

int recorder_run(int argc, char **argv, struct recorder_media *io)
{
	media_io = io;
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
	struct side_plan plan={0};
	int has_backend=0, has_mean=0, policies=0, devices=0;
	if (argc>1 && !strcmp(argv[1],"--selfpath-worker")) {
		const struct worker_ops ops = {worker_init,rga_scale_to,npu_infer,xioctl};
		int status = selfpath_worker(argc, argv, &ops);
		uint64_t cleanup_ns=ep_now();
		if (detector_finish(&media_io->detection)) {
			fprintf(stderr,"selfpath worker RKNN cleanup failed\n");
			status=1;
		}
		fprintf(stderr,"selfpath detector cleanup pid=%ld begin_ns=%llu end_ns=%llu status=%d\n",
			(long)getpid(),(unsigned long long)cleanup_ns,(unsigned long long)ep_now(),status);
		app_release();
		return status;
	}
#endif
	const char *dev = "/dev/video5", *out = "/root/ev/ev";
	int w = 1920, h = 1080, pre_sec = 3, post_sec = 2, kbps = 8000;
	int fps = 30, gop = 0;
	int i;
	int rc = 0;		/* 进程退出码: 0=正常, 1=真错误, 2=链路恢复失败 */
	const char *end_reason = "runtime_error";
	int reached_max = 0;	/* 因 --max-events 正常结束 */
	struct event_runtime events = {0};
	int got_term;		/* 主循环退出时是否已收到 SIGTERM */
	int recover_used = 0;	/* 本轮故障链已用掉的恢复次数 */
	unsigned seq = 0;	/* 源帧序号: 只有 DQBUF 成功才 +1, 编码包循环不碰 */
	unsigned frame_seq = 0;	/* 当前帧的源帧序号(编码包循环内只读) */
	double t_start, previous_cap_ms = -1;

	/* 带值参数缺值时 argv[++i] 取到 argv[argc](NULL), atoi/sscanf(NULL)
	 * 直接段错误 —— 与 "-h 单独出现"是同一个坑, 其余带值参数在这里统一
	 * 预检一遍; 缺值报错退出 1, 不再崩在解析里。 */
	{
		static const char * const need_val[] = {
			"-d", "-w", "--pre", "--post", "--ring-mb", "-o",
			"--trigger", "--kbps", "--fps", "--gop", "--model", "--max-events",
			"--det-score", "--det-frames", "--detect-every", "--obj-thresh",
			"--rga-size", "--rtsp-ring", "--rtsp-ring-mb",
			"--rtsp-clients", "--rtsp-deadline-s", "--ts-offset",
			"--recover", "--fault-sim", "--rtp-trace", "--encoder-input", "--npu-input",
			"--frame-metrics","--detect-selfpath",
			"--selfpath-policy","--selfpath-output","--selfpath-mean",
		};
		size_t j;

		for (i = 1; i < argc; i++)
			for (j = 0; j < sizeof(need_val) / sizeof(need_val[0]); j++)
				if (!strcmp(argv[i], need_val[j])) {
					if (i + 1 >= argc) {
						fprintf(stderr, "%s 缺少参数值\n", argv[i]);
						return 1;
					}
					i++;	/* 跳过参数值, 吃法与主循环一致 */
					break;
				}
	}

	for (i = 1; i < argc; i++) {
		if ((strcmp(argv[i], "-h") || i + 1 < argc) &&
		    (strcmp(argv[i], "--rtsp") || (i + 1 < argc && argv[i+1][0] != '-')) &&
		    !recorder_number(argv[i], argv[i+1])) {
			fprintf(stderr, "invalid numeric option: %s\n", argv[i]);
			return 1;
		}
		if (!strcmp(argv[i], "--detect-pipeline")) g_detect_pipeline = 1;
		else if (!strcmp(argv[i],"--detect-selfpath")) {
			g_side_dev = argv[++i];
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
			++devices;
#endif
		}
		else if (!strcmp(argv[i],"--selfpath-contiguous")) g_side_contiguous = 1;
		else if (!strcmp(argv[i],"--selfpath-poll")) g_side_poll = 1;
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
		else if (!strcmp(argv[i],"--selfpath-observe")) {
			if (plan.observe) { fprintf(stderr,"duplicate observation option\n"); return 1; }
			plan.observe=1;
		}
		else if (!strcmp(argv[i],"--selfpath-output")) {
			if (has_backend || !parse_backend(argv[++i],&plan.inference.backend)) {
				fprintf(stderr,"invalid or duplicate selfpath output\n"); return 1;
			}
			has_backend=1;
		}
		else if (!strcmp(argv[i],"--selfpath-mean")) {
			if (has_mean || !parse_mean(argv[++i],&plan.inference.mean)) {
				fprintf(stderr,"invalid or duplicate selfpath mean\n"); return 1;
			}
			has_mean=1;
		}
		else if (!strcmp(argv[i],"--selfpath-policy")) {
			++policies;
			side.mode=side_parse(argv[++i]);
			if (side.mode==SIDE_INVALID) { fprintf(stderr,"invalid selfpath policy\n"); return 1; }
		}
#endif
		else if (!strcmp(argv[i], "--pipeline-selfcheck")) { g_pipeline_selfcheck = 1; g_detect_pipeline = 1; }
		else if (!strcmp(argv[i], "-d")) dev = argv[++i];
		else if (!strcmp(argv[i], "-w")) w = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-?")) {
			usage();
			return 0;
		}
		else if (!strcmp(argv[i], "-h")) {
			/* 单独一个 -h 当"帮助"用: 以前直接 atoi(NULL) 段错误。
			 * 后面跟着数字仍然按"高度"解释, 保持老脚本兼容。 */
			if (i + 1 >= argc) {
				usage();
				return 0;
			}
			h = atoi(argv[++i]);
		}
		else if (!strcmp(argv[i], "--pre")) pre_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--post")) post_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--ring-mb")) ring_limit = (size_t)atoi(argv[++i]) << 20;
		else if (!strcmp(argv[i], "-o"))
			out = argv[++i];
		else if (!strcmp(argv[i], "--trigger")) g_trig_path = argv[++i];
		else if (!strcmp(argv[i], "--frame-metrics")) g_frame_metrics_path = argv[++i];
		else if (!strcmp(argv[i], "--kbps")) kbps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fps")) fps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--gop")) gop = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--encoder-input")) {
			const char *mode = argv[++i];
			if (strcmp(mode, "copy") && strcmp(mode, "dmabuf")) {
				fprintf(stderr, "--encoder-input 只支持 copy 或 dmabuf\n");
				return 1;
			}
			g_input_dmabuf = !strcmp(mode, "dmabuf");
		}
		else if (!strcmp(argv[i], "--detect")) g_detect = 1;
		else if (!strcmp(argv[i], "--model")) g_model = argv[++i];
		else if (!strcmp(argv[i], "--npu-input")) {
			const char *mode;
			if (i + 1 >= argc) {
				fprintf(stderr, "--npu-input 缺少参数\n");
				return 1;
			}
			mode = argv[++i];
			if (strcmp(mode, "copy") && strcmp(mode, "dmabuf")) {
				fprintf(stderr, "--npu-input 只支持 copy 或 dmabuf\n");
				return 1;
			}
			g_npu_input_dmabuf = !strcmp(mode, "dmabuf");
		}
		else if (!strcmp(argv[i], "--max-events")) g_max_events = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--max-event-sec")) g_max_event_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cooldown")) g_cooldown_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--disk-min-mb")) g_disk_min_mb = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--det-score")) g_det_score = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--det-frames")) g_det_frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--detect-every")) {
			char *end;
			long value;
			errno = 0;
			value = strtol(argv[++i], &end, 10);
			if (errno || !*argv[i] || *end || value < 1 || value > 120) {
				fprintf(stderr, "--detect-every 取 1..120\n");
				return 1;
			}
			g_det_every = (unsigned)value;
		}
		else if (!strcmp(argv[i], "--obj-thresh")) g_obj_thresh = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--rga-size")) sscanf(argv[++i], "%dx%d", &g_rga_w, &g_rga_h);
		else if (!strcmp(argv[i], "--osd")) g_osd = 1;
		else if (!strcmp(argv[i], "--no-osd")) g_osd = 0;
		else if (!strcmp(argv[i], "--rtsp")) {
			/* 省略 PORT 时用默认端口 8554; 0 显式关闭 */
			if (i + 1 < argc && argv[i + 1][0] != '-')
				g_rtsp_port = atoi(argv[++i]);
			else
				g_rtsp_port = 8554;
		}
		else if (!strcmp(argv[i], "--rtsp-ring")) rtsp_hub_set_ring_depth(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-ring-mb")) rtsp_hub_set_ring_mb(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-clients")) rtsp_hub_set_max_clients(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-deadline-s")) rtsp_hub_set_deadline(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--ts-offset")) rtsp_hub_set_ts_offset((uint32_t)strtoul(argv[++i], NULL, 0));
		else if (!strcmp(argv[i], "--rtp-trace")) rtsp_hub_set_trace_path(argv[++i]);
		else if (!strcmp(argv[i], "--recover")) {
			g_recover = atoi(argv[++i]);
			if (g_recover < 0)
				g_recover = 0;
			if (g_recover > 100)
				g_recover = 100;
		}
		else if (!strcmp(argv[i], "--fault-sim")) {
			if (parse_fault_sim(argv[++i]) < 0) {
				fprintf(stderr, "--fault-sim 只支持 dqbuf:N[,N...] (N>0)\n");
				return 1;
			}
		}
		else {
			fprintf(stderr, "unknown option: %s\n", argv[i]);
			return 1;
		}
	}
	if (g_side_dev && (g_detect_pipeline || !strcmp(dev,g_side_dev))) return 1;
	if (g_side_contiguous && !g_side_dev) { fprintf(stderr, "contiguous scan requires selfpath\n"); return 1; }
	if (g_side_poll && !g_side_dev) { fprintf(stderr, "result poll requires selfpath\n"); return 1; }
	if (g_side_dev) fprintf(stderr, "selfpath result wait=%s\n", g_side_poll ? "joint" : "frame");
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
	if (side.mode!=SIDE_FIFO && !g_side_dev) return 1;
	if (plan.observe && policies>1) { fprintf(stderr,"duplicate selfpath policy\n"); return 1; }
	if (plan.observe && devices>1) { fprintf(stderr,"duplicate selfpath device\n"); return 1; }
	if (((has_backend || has_mean) && !plan.observe) ||
	    !side_plan_allowed(&plan,side.mode,g_side_dev && *g_side_dev,g_side_contiguous)) {
		fprintf(stderr,"observation requires --selfpath-observe, contiguous and latest15 or latest\n");
		return 1;
	}
	side_cfg=recorder_side_config(plan);
#endif
	if ((g_detect_pipeline || g_side_dev) && (!g_detect || !g_npu_input_dmabuf || g_det_every != 1 || g_trig_path)) {
		fprintf(stderr, "pipeline requires detect, NPU dmabuf, every=1 and no manual trigger\n"); return 1;
	}
#if !defined(HAVE_RGA) || !defined(HAVE_RKNN)
	if (g_detect_pipeline) { fprintf(stderr, "pipeline requires RGA/RKNN\n"); return 1; }
#endif
	if (g_npu_input_dmabuf && !g_detect) {
		fprintf(stderr, "--npu-input dmabuf 需要 --detect\n");
		return 1;
	}
#if !defined(HAVE_RGA) || !defined(HAVE_RKNN)
	if (g_npu_input_dmabuf) {
		fprintf(stderr, "--npu-input dmabuf 需要 RGA 和 RKNN\n");
		return 1;
	}
#endif
	if (g_rtsp_port < 0 || g_rtsp_port > 65535) {
		fprintf(stderr, "--rtsp 取值 0..65535 (0=关闭)\n");
		return 1;
	}
	if (pre_sec < 0 || post_sec < 0 || fps < 1 || fps > 120 || gop < 0) {
		fprintf(stderr, "预录/后录必须非负，fps 取 1..120，gop 必须非负\n");
		return 1;
	}
	if (!gop)
		gop = fps;
	g_pre_seconds = pre_sec;
	g_post_seconds = post_sec;
	if (!event_prefix_ok(out)) {
		fprintf(stderr, "invalid or too long event path\n");
		return 1;
	}
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
	if (plan.observe) {
		fprintf(stderr,"selfpath observe policy=%s output=%s mean=%s recording=disabled\n",
		        side_name(side.mode),backend_name(plan.inference.backend),mean_name(plan.inference.mean));
		if (!observation_model_ok(g_model)) {
			fprintf(stderr,"observation model missing or digest mismatch\n");
			return 1;
		}
	}
#endif
	if (!g_pipeline_selfcheck && start_volume(out)) {
		fprintf(stderr, "recording volume preflight failed\n");
		return 1;
	}
	if (g_frame_metrics_path) {
		if (evm_open(&g_frame_metrics, g_frame_metrics_path) < 0) {
			perror("frame metrics");
			return 1;
		}
		if (atexit(frame_metrics_exit)) {
			frame_metrics_exit();
			return 1;
		}
	}

	/* Experimental async mode attributes events to accepted detector results. */
	signal(SIGUSR1, (g_detect_pipeline || g_side_dev) ? SIG_IGN : on_sig);
	{	/* SIGTERM 用不带 SA_RESTART 的 sigaction:
		 * 否则阻塞的 DQBUF 会被内核自动重启, 收不到 EINTR, 无法及时退出 */
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_term;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
	}
	const uint64_t origin_ns = ep_now();
	if (g_frame_metrics.enabled) g_frame_metrics.media_origin_ns = origin_ns;
	t0_ms = (double)origin_ns / 1000000.0;
	t_start = t0_ms;
	events.preroll_unready_since = t_start;

#if defined(HAVE_RGA) && defined(HAVE_RKNN)
	if (g_side_dev && g_frame_metrics_path) {
		if (side_trace_open(&side_log,g_frame_metrics_path)) return 1;
		side_cfg.trace=side_trace_note;
		side_cfg.trace_ctx=&side_log;
	}
	if (g_pipeline_selfcheck) {
		int check;
		if (open_detector()) return 1;
		check = dp_selfcheck(); app_release(); return check ? 1 : 0;
	}
#endif
	if (volume_monitor(&g_volume)) {
		fprintf(stderr, "recording volume monitor failed\n");
		return 1;
	}
	progress_guard_init(&g_progress);
	if (channel_open(&monitor)) {
		fprintf(stderr,"invalid progress channel\n");
		return 1;
	}
	report_progress(STARTING);
	if (cap_open(dev, w, h, 4) < 0)
		return 1;
	/* 分辨率以 S_FMT 回填为准(驱动可能改), stride 同理 */
	w = (int)cap.w;
	h = (int)cap.h;
	if (enc_init(w, h, (int)cap.stride, kbps, fps, gop) < 0) {
		cap_release();
		enc_release();
		return 1;
	}
#ifdef HAVE_RGA
	if (g_detect && !g_side_dev) {
		if (open_detector()) return 1;
		if (g_detect_pipeline && dp_start()) { app_release(); return 1; }
	}
#endif
	printf(">>> 采集 %s %dx%d,pre=%ds post=%ds ring=%zuMB 编码标称fps=%d gop=%d\n",
	       dev, w, h, pre_sec, post_sec, ring_limit >> 20, fps, gop);
	printf(">>> 编码输入模式=%s\n", g_input_dmabuf ? "dmabuf" : "copy");
	if (g_detect)
		printf(">>> 检测间隔=%u 采集帧; 连续命中按检测帧计数\n", g_det_every);
	if (g_osd)
		printf(">>> OSD 开启: #<seq> + t mm:ss.mmm @左上角(4px, sc=2), stride=%u\n",
		       cap.stride);

	/* 采集/编码初始化都成功后再起线程: 失败路径直接 return, 不需要 join */
	if (pkb_start(0) != 0) {
		app_release();
		return 1;
	}
	/* RTSP is required when requested. */
	if (g_rtsp_port > 0) {
		signal(SIGPIPE, SIG_IGN);
		if (rtsp_start(g_rtsp_port) < 0) {
			fprintf(stderr, ">>> RTSP 启动失败(端口 %d 被占?)\n",
				g_rtsp_port);
			pkb_stop();
			app_release();
			return 1;
		}
	}

	if (sw_start_volume(&g_writer,&g_volume,SW_BYTES,SW_PACKETS)) {
		fprintf(stderr,"segment writer start failed\n");
		pkb_set_stop(); rtsp_stop(); pkb_stop();
		app_release(); volume_close(&g_volume);
		return 1;
	}
	capture_gaps_init(&main_gaps,getenv("CAMERA_GAP_KMSG"),cap.fd);
	for (;;) {
		struct v4l2_buffer b;
		struct v4l2_plane pl;
		struct pollfd inputs[2] = {{ .fd = cap.fd, .events = POLLIN }, { .fd = -1, .events = POLLIN }};
		MppFrame frame = NULL;
		MppPacket pkt = NULL;
		MppBuffer encoder_buffer;
		int input_fd = -1;
		double ts, cap_ms, t_stage = 0, t_rga = 0, t_npu = 0;
		RK_S64 frame_pts;
		struct evm_row *metrics_row = NULL;
		uint64_t source_dq_ns;
		uint64_t media_ns;

		if (g_stop)
			break;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_detect_pipeline && dp_drain()) { end_reason = "detection_error"; rc = 1; break; }
#endif
		/* A blocked camera must not hide a writer failure indefinitely. */
		writer_receipts();
		monitor.latest.preroll_ready=events.pre_ready && !g_wait_for_key;
		report_progress(CAPTURING);
		if (!ev_active() && g_wait_for_key) {
			discard_preroll();
			events.pre_ready=0;
			events.preroll_unready_since=now_ms(CLOCK_MONOTONIC);
			g_wait_for_key=0;
		}
		{
			nfds_t count = 1;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_poll && side.fd >= 0 && !side.pending) {
				inputs[1].fd = side.fd;
				count = 2;
			}
#endif
			int side_due;
			enum main_wait status = wait_capture(inputs, count, &side_due);
			if (status == WAIT_STOP)
				break;
			if (status == WAIT_FAULT)
				goto link_fault;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_poll && side_due && side.pid > 0) {
				side_tick();
				g_side_available = side.online;
			}
#endif
			if (status == WAIT_AGAIN)
				continue;
		}
		memset(&pl, 0, sizeof(pl));
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = g_input_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
		b.length = 1;
		b.m.planes = &pl;
		if (fault_sim_dqbuf() < 0 || capture_dq(&b) < 0) {
			if (g_stop)
				break;	/* SIGTERM: 不再重试, 尽快退出 */
			if (errno == EINTR || errno == EAGAIN)
				continue;
			perror("DQBUF");
			goto link_fault;
		}
		source_dq_ns = ep_now();
		if (g_frame_metrics.enabled)
			metrics_row = evm_begin(&g_frame_metrics, seq, b.sequence,
				b.index, b.flags,
				(uint64_t)b.timestamp.tv_sec * UINT64_C(1000000000) +
				(uint64_t)b.timestamp.tv_usec * 1000, g_input_dmabuf);
		if (b.index >= (unsigned)cap.nbufs || !cap.map[b.index]) {
			fprintf(stderr, ">>> DQBUF 返回无效缓冲区索引 %u\n", b.index);
			end_reason = "capture_buffer_error";
			rc = 1;
			break;
		}
		if (capture_take(&cap, &b, 0)) {
			fprintf(stderr, ">>> invalid main capture layout index=%u bytes=%u\n",
				b.index, pl.bytesused);
			end_reason = "capture_buffer_error";
			rc = 1;
			break;
		}
		if (g_input_dmabuf) {
			input_fd = mpp_buffer_get_fd(cap.input[b.index]);
			if (input_fd < 0) {
				fprintf(stderr, ">>> 共享输入 DMA-BUF fd 无效\n");
				end_reason = "capture_buffer_error";
				rc = 1;
				break;
			}
		}
		ts = now_ms(CLOCK_MONOTONIC);
		{
			/* V4L2 驱动时间标签: 取样位置须核对 TSTAMP_SRC 和 BSP，
			 * 不能仅凭 MONOTONIC 就认定是曝光/采集完成时刻。
			 * MONOTONIC flag 表示可与用户态 CLOCK_MONOTONIC 比较；
			 * 驱动没给(时间戳为 0/非 MONOTONIC)则退化为 DQBUF 时刻,
			 * 口径由首帧打印的 flags 与 json 的 cap_ms 诚实标明。 */
			double vb2_ms = (double)b.timestamp.tv_sec * 1000.0 +
					(double)b.timestamp.tv_usec / 1000.0;
			int flags = (int)(b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK);

			int source = vb2_ms > 0 && flags == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;

			if (g_ts_flags < 0) {
				g_ts_flags = source;
				if (source)
					printf(">>> vb2 ts = MONOTONIC(驱动时间标签，与 DQBUF 同钟源，取样位置另核对)\n");
				else
					printf(">>> vb2 ts flags=0x%x(非 MONOTONIC, cap 退化为 DQBUF 时刻)\n",
					       flags);
				fflush(stdout);
			}
			if (source != g_ts_flags) {
				fprintf(stderr, ">>> 采集时间戳来源改变，停止本次运行\n");
				end_reason = "timestamp_source_changed";
				rc = 1;
				break;
			}
			uint64_t stamp_ns = source ?
				(uint64_t)b.timestamp.tv_sec * UINT64_C(1000000000) +
				(uint64_t)b.timestamp.tv_usec * 1000 : source_dq_ns;
			if (stamp_ns < origin_ns) {
				end_reason = "timestamp_discontinuity";
				rc = 1;
				break;
			}
			media_ns = stamp_ns - origin_ns;
			cap_ms = (double)media_ns / 1000000.0;
		}
		if (cap_ms < 0 || (previous_cap_ms >= 0 && cap_ms < previous_cap_ms)) {
			fprintf(stderr, ">>> 采集时间戳不连续，停止本次运行\n");
			end_reason = "timestamp_discontinuity";
			rc = 1;
			break;
		}
		previous_cap_ms = cap_ms;
		note_main_dq(b.sequence, g_ts_flags == 1 ? origin_ns+media_ns : 0, source_dq_ns);
		/* 帧序号在这里 +1: 一次 DQBUF = 一个源帧。编码器一帧可能吐出
		 * 多个包(SPS/PPS 单独成包等), 但包循环里只读 frame_seq, 所以
		 * OSD 的 # 与 .json 的 seq 永远按源帧递增, 不会被包数带偏。 */
		frame_seq = seq++;
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
		if (g_side_dev) {
			match_main(&side.match, (struct main_sample){g_capture_epoch,frame_seq,b.sequence,
				g_ts_flags == 1 ? (uint64_t)b.timestamp.tv_sec*1000000000+b.timestamp.tv_usec*1000ULL : 0});
		}
#endif
		/* 阶段计时: t_stage 从"送 RGA"起算, 编码段在取包循环结束后补上 */
		const uint32_t captured_driver = b.sequence;
		t_stage = now_ms(CLOCK_MONOTONIC);
		if (g_detect && !g_side_dev && frame_seq % g_det_every == 0 &&
		    process_detection(&b,input_fd,frame_seq,source_dq_ns,cap_ms,&t_stage,&t_rga,&t_npu)) {
			dp_reset_streak();
			end_reason = "detection_error";
			rc = 1;
			break;
		}
		encoder_buffer = g_input_dmabuf ? cap.input[b.index] : g_fbuf;
		if (!encoder_buffer || !mpp_buffer_get_ptr(encoder_buffer)) {
			fprintf(stderr, ">>> 编码输入缓冲映射失败\n");
			end_reason = "encoding_buffer_error";
			rc = 1;
			break;
		}
		if (!g_input_dmabuf) {
			memcpy(mpp_buffer_get_ptr(encoder_buffer), cap.map[b.index],
			       (size_t)cap.stride * h * 3 / 2);
			g_input_copy_bytes += (size_t)cap.stride * h * 3 / 2;
		}
		/* OSD 画在编码输入缓冲(最终被编码的那块内存)上, 必须在 encode_put_frame 之前 */
		if (g_osd) {
			if (g_input_dmabuf &&
			    shared_cpu_sync(input_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW) < 0) {
				perror("DMA_BUF_SYNC_START");
				end_reason = "input_sync_error";
				rc = 1;
				break;
			}
			g_osd_seq = frame_seq;	/* 与 .json 的 seq/frame_seq 同源 */
			/* 时间标签用 vb2 采集时刻(口径统一), 首帧 ≈ 0 */
			g_osd_ms = cap_ms;
			draw_osd(mpp_buffer_get_ptr(encoder_buffer), (int)cap.stride, w, h);
			if (g_input_dmabuf &&
			    shared_cpu_sync(input_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW) < 0) {
				perror("DMA_BUF_SYNC_END");
				end_reason = "input_sync_error";
				rc = 1;
				break;
			}
		}
		if (!g_input_dmabuf) {
			if (capture_requeue(&cap, &b)) {
				if (g_stop) break;
				perror("QBUF");
				goto link_fault;
			}
			evm_qbuf(metrics_row);
		}
		frame_pts = (RK_S64)(cap_ms * 1000.0) + 1;
		if (encoder_prepare(&encoder, encoder_buffer, frame_pts, &frame)) {
			fprintf(stderr, ">>> 编码输入准备失败\n");
			end_reason = "encoding_frame_error";
			rc = 1;
			break;
		}
		if (g_input_dmabuf && frame_handoff(&cap.slots[b.index], b.sequence)) {
			mpp_frame_deinit(&frame);
			end_reason = "input_handoff_error";
			rc = 1;
			break;
		}
		if ((g_input_dmabuf ? shared_submit(frame) :
		     g_mpi->encode_put_frame(g_ctx, frame)) != MPP_OK) {
			if (!g_input_dmabuf || g_shared_frame != frame)
				mpp_frame_deinit(&frame);
			fprintf(stderr, ">>> encode_put_frame 失败\n");
			end_reason = "encoding_error";
			rc = 1;
			break;
		}
		if (!g_input_dmabuf)
			mpp_frame_deinit(&frame);

		{
			unsigned pkn = 0;	/* 帧内包序号, 只用于 json 的 pkt */
			int enc_fault = 0;
			int frame_complete = 0;

			for (;;) {
				MPP_RET er = g_input_dmabuf ? shared_get_packet(&pkt) :
					g_mpi->encode_get_packet(g_ctx, &pkt);
				void *pos;
				size_t len;
				unsigned char *copy;
				int isk, nal_flags, last_packet;

				if (er != MPP_OK) {
					fprintf(stderr,
						">>> encode_get_packet 失败 ret=%d\n",
						(int)er);
					enc_fault = 1;
					break;
				}
				if (!pkt) {
					fprintf(stderr, ">>> 编码帧未在超时内完成\n");
					enc_fault = 1;
					break;
				}
				last_packet = !mpp_packet_is_partition(pkt) || mpp_packet_is_eoi(pkt);
				if (mpp_packet_get_pts(pkt) != frame_pts) {
					fprintf(stderr, ">>> 编码包 PTS 与输入帧不匹配\n");
					mpp_packet_deinit(&pkt);
					enc_fault = 1;
					break;
				}
				pos = mpp_packet_get_pos(pkt);
				len = mpp_packet_get_length(pkt);
				if (len == 0) {
					mpp_packet_deinit(&pkt);
					if (last_packet) {
						enc_fault = 1;
						break;
					}
					continue;
				}
				if (!pos || !batch_fits(&pending_frame,ring_limit,len) || !(copy = malloc(len))) {
					fprintf(stderr, ">>> 编码包分配失败或过大: %zu\n", len);
					mpp_packet_deinit(&pkt);
					end_reason = "packet_memory_error";
					rc = 1;
					break;
				}
				memcpy(copy, pos, len);
				nal_flags = h264_packet_flags(copy, (int)len);
				isk = !!(nal_flags & 1);
				/* seq 只读: 同一帧的所有包共用 frame_seq */
				struct rec packet = {.data=copy, .len=(int)len, .seq=frame_seq,
					.pkt=pkn, .key=!!(nal_flags & 8), .epoch=g_capture_epoch,
					.driver_seq=captured_driver, .media_ns=media_ns};
				if (stage_packet(&pending_frame,ring_limit,packet,isk))
				{
					fprintf(stderr, ">>> 编码包无法放入录像环: %zu\n", len);
					free(copy);
					mpp_packet_deinit(&pkt);
					end_reason = "ring_capacity_error";
					rc = 1;
					break;
				}
				/* 同一包的副本进投递环; malloc/memcpy 后立即返回,
				 * 与录像环完全独立, 环满由 pkb_push 丢最旧 */
				pkn++;
				mpp_packet_deinit(&pkt);
				if (last_packet) {
					frame_complete = 1;
					break;
				}
			}
			if (enc_fault || (!frame_complete && !rc)) {
				end_reason = "encode_error";
				rc = 1;
			}
			if (rc) {
				drop_batch(&pending_frame);
				break;
			}
		}
		evm_encoded(metrics_row);
		const struct dispatch_target target = {media_io,&g_frame_metrics,push_recording_packet};
		enum frame_finish finished = finish_batch(&pending_frame,&target,g_capture_epoch,
		                                         &b,encoder_buffer,frame_pts,fps,metrics_row);
		if (finished == FINISH_QBUF) {
			if (g_stop) break;
			goto link_fault;
		}
		if (finished != FINISH_OK) {
			end_reason = finished == FINISH_INPUT ? "input_return_error" : "write_error";
			rc = 1;
			break;
		}
		if (progress_guard_on_complete(&g_progress, ep_now()) && recover_used) {
			fprintf(stderr, "capture stable epoch=%u completed=%u reset_budget=%d\n",
				g_capture_epoch, g_progress.completed, recover_used);
			recover_used = 0;
		}
		++monitor.latest.completed;
		monitor.latest.complete_ns=g_progress.last_complete_ns;
		capture_gaps_report(&main_gaps,monitor.latest.complete_ns);
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_side_dev) { side_tick(); g_side_available = side.online; }
		if (g_detect_pipeline && dp_drain()) { end_reason = "detection_error"; rc = 1; break; }
#endif

		/* 阶段耗时累计(仅 --detect): 编码段 = 拷入缓冲 + OSD + 送帧到取包 */
		if (g_detect && !g_side_dev) {
			g_t_rga += t_rga;
			g_t_npu += t_npu;
			g_t_enc += now_ms(CLOCK_MONOTONIC) - t_stage;
			g_t_frames++;
			if (ts - t_start >= g_t_next_ms) {
				stage_report();
				g_t_next_ms += 5000.0;
			}
		}

		/* S4/H1: 投递环收支与聚合日志移入 hub(自带节拍), 主循环只轮询 */
		rtsp_hub_poll_reports(ts - t_start);

		enum tick_result step = event_tick(&events, frame_seq, pre_sec, post_sec, ep_now());
		if (step == TICK_ERROR) {
			end_reason = events.end_reason;
			rc = 1;
			break;
		}
		if (step == TICK_MAX) reached_max = 1;
		if (step != TICK_OK) break;
		continue;

link_fault:
		capture_gaps_report(&main_gaps,0);
		/* 采集链路故障: 只重建 V4L2, MPP 编码器与 RTSP 服务端不动 */
		{
			int used;
			if (g_stop)
				break;
			fprintf(stderr, "capture fault dev=%s epoch=%u next_seq=%u used=%d limit=%d\n",
				dev, g_capture_epoch, seq, recover_used, g_recover);
			report_progress(REOPENING);
			if (ev_active()) {
				int failed=sw_seal(&g_writer,"capture_fault",g_ev_coalesced);
				evw_event_end(failed ? "write_error" : "capture_fault");
				g_segment_failed=0;
				if (g_max_events && g_events >= g_max_events) {
					reached_max = 1;
					break;
				}
			}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_detect)
				dp_reset_streak();
#endif
			g_dp_trigger_source = (struct ep_job){0};
			g_dp_trigger_applied_ns = 0;
			g_last_detect_ms = 0;
			g_streak = g_det_announced = g_new_episode = 0;
			g_trigger = 0;
			discard_preroll();
			events.pre_ready = 0;
			used = link_recover(dev, w, h, recover_used);
			if (used < 0) {
				if (g_stop) {
					printf(">>> 恢复中止(SIGTERM)\n");
					fflush(stdout);
					break;	/* 走优雅退出, 不算链路失败 */
				}
				printf(">>> 恢复失败, 退出\n");
				fflush(stdout);
				rc = 2;
				break;
			}
			recover_used = used;
			events.preroll_unready_since = now_ms(CLOCK_MONOTONIC);
			++monitor.latest.recovery_count;
			capture_gaps_bind(&main_gaps,getenv("CAMERA_GAP_KMSG"),cap.fd);
			fprintf(stderr, "capture reopened epoch=%u next_seq=%u used=%d stream_on_ns=%llu\n",
				g_capture_epoch, seq, used, (unsigned long long)g_progress.stream_on_ns);
			printf(">>> 恢复成功, 继续采集(frame_seq 从 %u 起)\n",
			       frame_seq);
			fflush(stdout);
		}
	}

	capture_gaps_close(&main_gaps);
	/* P9: 检测开启时收尾打一行三阶段均值(每 5 s 也打过), 作为
	 * "RGA+RKNN+编码三者串行 -> ~10 fps" 的可复核数字 */
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev && side_stop()) { rc=1; end_reason="worker_stop_error"; }
	if (plan.observe) {
		fprintf(stderr,"observation accepted=%" PRIu64 " samples=%" PRIu64
		        " selected=%" PRIu64 " confirmations=%" PRIu64 " worker_fault=%d\n",
		        observed_accepted,observed_samples,observed.selected,observed.confirmations,side.worker_fault);
		if (!observed_accepted && !rc) { rc=1; end_reason="no_observations"; }
	}
	/* Keep the observation file open across worker retirement/reopen. */
	if (side_trace_close(&side_log)) ++side_log.errors;
	if (side_log.errors || side_log.skipped)
		fprintf(stderr,"side metrics errors=%u skipped=%" PRIu64 "\n",
		        side_log.errors,side_log.skipped);
	if (g_detect_pipeline && dp_stop()) { rc = 1; end_reason = "detection_error"; }
#endif
	stage_report();
	printf(">>> 输入统计 mode=%s copy_bytes=%llu returned=%llu\n",
	       g_input_dmabuf ? "dmabuf" : "copy", g_input_copy_bytes, g_input_returned);
	/* 先记下退出原因: 停线程会唤醒发送线程, 不能事后区分 */
	got_term = g_stop;
	if (!strncmp(end_reason,"encod",5)) ++monitor.latest.encoder_failures;
	if (!strcmp(end_reason,"input_return_error")) ++monitor.latest.return_failures;
	if (!strcmp(end_reason,"packet_memory_error")) ++monitor.latest.packet_alloc_failures;
	report_progress(DRAINING);
	if (ev_active()) {
		const char *reason=rc ? end_reason : got_term ? "sigterm" : "stopped";
		if (sw_seal(&g_writer,reason,g_ev_coalesced)) rc=1;
		evw_event_end(reason);
	}
	fprintf(stderr, "event summary ended=%u gaps=%llu preroll_rejected=%u suppressed=%u\n",
		g_policy.ended, (unsigned long long)g_history.gaps, g_policy.gap_rejections, g_policy.suppressed);
	uint64_t stop_preview_ns=ep_now();
	pkb_set_stop();
	rtsp_stop();
	pkb_stop();
	monitor.latest.preview_stop_ns=ep_now()-stop_preview_ns;
	app_release();
	if (sw_shutdown(&g_writer,15000)) {
		fprintf(stderr,"segment writer stop timeout, leaving ownership with worker\n");
		return 1;
	}
	writer_receipts();
	fprintf(stderr,"writer sealed=%llu failed=%llu refused=%llu peak_bytes=%zu peak_packets=%zu\n",
		(unsigned long long)g_writer.sealed,(unsigned long long)g_writer.failed,
		(unsigned long long)g_writer.refused,g_writer.peak_bytes,g_writer.peak_count);
	if (g_writer.failed) rc=1;
	monitor.next_ns=0;
	report_progress(DRAINING);
	sw_destroy(&g_writer);
	if (volume_close(&g_volume)) {
		fprintf(stderr, "recording volume monitor did not close cleanly\n");
		rc = 1;
	}
	if (evm_finish(&g_frame_metrics) < 0) {
		fprintf(stderr, ">>> 帧观测写入失败\n");
		rc = 1;
	}
	evm_report(&g_frame_metrics);
	/* SIGTERM: 优雅退出; 进行中的事件已在上面收尾落盘。
	 * 若同时已有真错误(rc!=0), 以错误码为准, 不掩盖失败。 */
	if (got_term && !rc) {
		printf(">>> 收到 SIGTERM, 已停止\n");
		return 0;
	}
	/* 达到 --max-events 属正常结束(事件已在循环内落盘); 落盘失败已打印过 */
	if (reached_max || rc)
		return rc;
	/* 触发到 dump 的旧兜底路径已删除; 保留原无数据退出行为。 */
	fprintf(stderr, "未触发或无数据, 不落盘\n");
	return 1;
}
