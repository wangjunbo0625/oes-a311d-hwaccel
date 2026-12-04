/*
 * oes_vdec_fix.so —— LD_PRELOAD 修复 Amlogic aml-vcodec-dec 与 libavcodec 的契约差异
 *
 * === 实测根因（A311D / fnOS，/dev/video26 = aml-vcodec-dec）===
 *
 * 1) capture 格式描述与真实内存布局不一致（致命）
 *    libavcodec hevc_v4l2m2m 默认请求单平面 V4L2_PIX_FMT_YUV420(YU12)，驱动照单全收，
 *    但实际按 **两个平面**(Y 983040 + 交错 UV 491520，768 行宏块对齐) 出货：
 *    G_FMT 报 np=1 / sizeimage=983040，而 QUERYBUF 报 nplanes=2。
 *    于是 libavcodec 产出的 AVFrame 是畸形的：
 *        fmt=yuv420p 1280x720, data[0..1] 有效, data[2]=NULL, linesize[1..3]=0
 *    任何按 yuv420p 语义拷贝它的代码（av_packet_from_frame() →
 *    av_image_copy_to_buffer()）都会读到 NULL 源指针 → SIGSEGV。
 *    → 修复：S_FMT(CAPTURE) 请求的 fourcc 改写成 V4L2_PIX_FMT_NV12M(np=2)，
 *      与驱动真实布局对齐；G_FMT 里再补全每个平面的 bytesperline/sizeimage。
 *    （地面真相：按 NV12M 裸调用实测，硬解输出与软件解码逐像素一致 MAD=0.00，
 *      plane1 为标准 NV12 交错 UV，可见 720 行位于 768 行缓冲顶部。）
 *
 * 2) 假 V4L2_EVENT_SOURCE_CHANGE + EOS 语义
 *    驱动在 STOP 后吐 SOURCE_CHANGE(type=5)。若改写成 EOS，libavcodec 立刻
 *    ctx->done=1 → EOF，capture 队列里还没取出的已解码帧全部作废（实测 60 帧
 *    素材出 0 帧）；若让事件原样过去，又走 "resolution 未变 → start_decode →
 *    返回 0 → dequeue 返回 NULL → EAGAIN"，EAGAIN 在 draining 期间冒到
 *    fftools/ffmpeg_dec.c:758 av_assert0(pkt) 崩溃。
 *    → 修复：draining 期间吞掉该假事件，并在 poll() 层等待真实数据；真没数据了
 *      再补一个 POLLIN，DQBUF 层返回 bytesused=0 + FLAG_LAST 的空缓冲，
 *      让 libavcodec 干净收尾 EOF，且不会有裸 EAGAIN 泄漏到上层。
 *
 * 3) G_FMT 报宏块对齐高度(768) 与 S_FMT 请求值(720) 不一致
 *    → 修复：记录 S_FMT 请求值，G_FMT 回填请求宽高；平面尺寸仍按驱动对齐高度算，
 *      保证不越界。
 *
 * === 开关（环境变量）===
 *   OES_VDEC_FIX=0              整体禁用（默认启用）
 *   OES_VDEC_FIX_DEBUG=1        打印观测日志
 *   OES_VDEC_FIX_FMT=1          强制 capture 用双平面（默认 1）
 *   OES_VDEC_FIX_DEEP           10-bit 判定：未设=自动（capture 请求 MJPG 即判 10-bit），
 *                               1=强制 10-bit(NM12)，0=强制 8-bit(NV12M)
 *   OES_VDEC_FIX_MAIN10         ★ v5.2.0：Main10 硬解色彩修正。
 *                               1=强制 capture 改写为 NV21M，0=强制 NV12M，
 *                               未设=听 avfix 的 oes_vdec_fix_set_main10() 通知。
 *   OES_VDEC_FIX_SMOOTH=1       G_FMT 宽高回填请求值（默认 1）
 *   OES_VDEC_FIX_WAIT_MS=3000   draining 时等真实帧的上限（毫秒）
 *   OES_VDEC_FIX_EOS=0          假事件处理：0=吞掉（默认，不丢帧），
 *                               1=改写成 EOS（旧行为，会丢剩余帧，仅作对照）
 *
 * 构建：gcc -shared -fPIC -O2 -o oes_vdec_fix.so oes_vdec_fix.c -ldl
 *
 * 版本：3.10.0（2026-10-15）★ Main10 色彩修正：avfix 通知 ⇒ CAPTURE 改写 NV21M。
 *   （3.9.1，2026-10-08：修复 10-bit 路径 SIGSEGV——禁止把 bpl/sizeimage
 *     报成驱动未分配的大小。
 *   ★ 修复 10-bit 路径的 SIGSEGV：**禁止把 bpl/sizeimage 报成驱动未分配的大小**。
 *     现象：10-bit HEVC 硬解时 ffmpeg 段错误，core 栈
 *       __memcpy_generic ← libswscale.so.9 ← libavutil.so.60 ← start_thread
 *     根因：shim 曾把 10-bit 的 plane bpl/sizeimage 强制 ×2（bpl=2560, size=1966080），
 *           但驱动实际只按 8-bit 分配（983040/491520）⇒ swscale 按 2 倍 memcpy 越界。
 *     修法：bps 恒为 1；G_FMT 只如实汇报驱动值；移除无效的 DEEP_BPL 请求端放大。
 *   ★ 10-bit 本质结论（10-15 修正）：A311D 硬件原生支持 10-bit 且解码正确；
 *     驱动 8-bit 输出为 NV21 平面序，v4.8.2 的"数据错"实为 NV12 误读。
 *     ⇒ Main10 **走硬解 + NV21M 宣告**才是正解（avfix 联动，见上方注释）。
 *
 * 版本：3.9.0-10bit（2026-10-08）新增 10-bit NM12 双平面支持
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <linux/videodev2.h>

typedef int (*ioctl_fn)(int, unsigned long, void *);
typedef int (*close_fn)(int);
typedef int (*poll_fn)(struct pollfd *, nfds_t, int);

static ioctl_fn real_ioctl;
static close_fn real_close;
static poll_fn real_poll;

static int enabled = -1;
static int dbg = -1;
static int fix_fmt = -1;      /* 强制 NV12M 双平面 */
static int smooth_mode = -1;  /* G_FMT 宽高回填 */
static int wait_ms = -1;      /* draining 等帧上限 */
static int eos_mode = -1;     /* 0 吞事件 / 1 改写成 EOS */
static int ts_fix = -1;       /* 时间戳回填：capture buffer timestamp 全 0 导致 ffmpeg 疯狂丢帧 */
static int ts_fps = -1;       /* 合成时间戳用的帧率（OES_VDEC_FIX_FPS，0=不合成） */
static int pos_ts = -1;       /* ★ 负时间戳归一化（OES_POS_TS，默认 1） */
static int dma_export = -1;   /* ★ v5.3 零拷贝：解码帧 dma-buf 导出（OES_VDEC_FIX_DMABUF，默认 1） */
static int dma_egl_selftest_on = 0; /* ★ 仅排障：OES_VDEC_DMA_EGL=1 时对首个 fd 做 EGL 导入自检 */

/* ★★★ v5.2.0（2026-10-15）：Main10 硬解色彩修正 ★★★
 * 设备实测（10-15）：aml-vcodec-dec 对 HEVC Main10 的 8-bit 输出数据**完全
 * 正确**，但 UV 平面是 NV21（CrCb）序 —— v4.8.2 判"数据错"实为按 NV12
 * 误读（Y 53.9 dB；U/V 按 NV21 序 54.8/55.6 dB；PNG 目视红↔蓝互换）。
 * ⇒ avfix 探测到 Main10 且放行硬解时调用 oes_vdec_fix_set_main10(1)，
 *   本 shim 随即把 CAPTURE 改写目标从 NV12M 换成 NV21M：
 *   libavcodec 的 v4l2_m2m 把 V4L2_PIX_FMT_NV21M 映射为 AV_PIX_FMT_NV21，
 *   下游 swscale / oes_hdr_fix / oes_lut3d(_gpu) 全链路原生支持 nv21。
 * 环境变量 OES_VDEC_FIX_MAIN10：1=强制 NV21M，0=强制 NV12M，未设=听 avfix 通知。 */
static void dlog(const char *fmt, ...);   /* 前向声明（定义在下方） */
static int g_main10 = -1;     /* -1=未定（按 0 处理，等 avfix 通知） */

void oes_vdec_fix_set_main10(int v)
{
    int nv = v ? 1 : 0;
    if (g_main10 == nv)
        return;
    g_main10 = nv;
    dlog("avfix 通知 Main10=%d ⇒ CAPTURE 改写目标 = %s",
         nv, nv ? "NV21M" : "NV12M");
}

/* ★ v5.2.0：hdr_fix 图改写用 —— 查询本进程是否在做 Main10 硬解
 *   （解码器输出为 8bit NV21 布局）。hdr_fix 据此在图里 scale 之前
 *   插入 format=yuv420p，避开 swscale 的 NV21 4K 慢路径
 *   （实测 4K：scale 直吃 nv21 = 16.6s；先归一化 planar 再 scale = 4.3s）。 */
int oes_vdec_fix_main10_active(void)
{
    return g_main10 > 0;
}

static int main10_want(void)
{
    if (g_main10 >= 0)
        return g_main10;
    {
        const char *e = getenv("OES_VDEC_FIX_MAIN10");
        g_main10 = (e && *e) ? (atoi(e) ? 1 : 0) : 0;
    }
    return g_main10;
}

/* ★★★ v4.8.0：大尺寸捕获缓冲数上限（OES_VDEC_MAX_CAP_BUFS）★★★
 * 【背景】mediasrv 侧 ffmpeg 走 v4l2_m2m 申请 capture buffer。单帧 NV12 大小
 *   = w*h*1.5：1080p ≈ 3.1MB、4K ≈ 12.4MB。若缓冲数很大（如 64），4K 下
 *   就接近 800MB —— 而 CmaTotal 只有 1.18GB。
 *
 * 【★★ 2026-10-12 设备实测：本机**不构成瓶颈**，故默认关闭 ★★】
 *   打开 DEBUG 后实测本机两个 ffmpeg 的真实申请量：
 *     mediasrv 自己的 ffmpeg：
 *       解码器 CAPTURE type=10 count=16、OUTPUT type=9 count=20
 *       编码器 CAPTURE type=10 count=32、OUTPUT type=9 count=32
 *     ffmpeg CLI（解码 4K）：CAPTURE type=10 count=16、OUTPUT type=9 count=20
 *   ⇒ **capture 只有 16 个**（4K 时约 192MB），远低于任何合理上限。
 *   同一时刻 4K 转码期间 CmaFree 采样 = 689MB（健康）。
 *   ⇒ 4K 的 CMA 压力**不来自捕获缓冲**，而来自解码器内部参考帧与硬件
 *     canvas（这部分用户态改不了）。
 *   ⇒ 因此本策略默认 **0 = 关闭**，只在"第三方 ffmpeg 申请 ≥64 个捕获缓冲"
 *     这类异机环境下才建议打开（例如 OES_VDEC_MAX_CAP_BUFS=32）。
 *
 * 【开关语义】0 = 关闭（默认）；>0 = 上限，且只在**帧确实很大**时生效：
 *   已记录的捕获帧高 > OES_VDEC_CAP_BIG_H（默认 1088）。1080p 及以下永不受影响。
 */
static int cap_buf_max = -1;  /* 上限；0 = 关闭（默认） */
static int cap_big_h = -1;    /* 触发该策略的帧高阈值 */

static long t_start_ms;

static long now_ms(void);   /* 前向声明：dlog 里要用，避免隐式声明把 long 截成 int */

static void dlog(const char *fmt, ...)
{
    va_list ap;
    if (dbg < 0) {
        const char *e = getenv("OES_VDEC_FIX_DEBUG");
        dbg = (e && !strcmp(e, "1")) ? 1 : 0;
    }
    if (!dbg)
        return;
    if (!t_start_ms)
        t_start_ms = now_ms();
    fprintf(stderr, "[vdecfix][+%5ldms] ", now_ms() - t_start_ms);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static int envnum(const char *name, int def)
{
    const char *e = getenv(name);
    return (e && *e) ? atoi(e) : def;
}

static void load_env(void)
{
    const char *e = getenv("OES_VDEC_FIX");
    enabled = (e && !strcmp(e, "0")) ? 0 : 1;
    fix_fmt = envnum("OES_VDEC_FIX_FMT", 1);
    smooth_mode = envnum("OES_VDEC_FIX_SMOOTH", 1);
    wait_ms = envnum("OES_VDEC_FIX_WAIT_MS", 3000);
    eos_mode = envnum("OES_VDEC_FIX_EOS", 0);
    ts_fix = envnum("OES_VDEC_FIX_TS", 1);
    ts_fps = envnum("OES_VDEC_FIX_FPS", 0);
    pos_ts = envnum("OES_POS_TS", 1);
    dma_export = envnum("OES_VDEC_FIX_DMABUF", 1);
    dma_egl_selftest_on = envnum("OES_VDEC_DMA_EGL", 0);
    /* ★ v4.8.0：大尺寸捕获缓冲数上限。
     *   ★ 默认 **0 = 关闭** —— 2026-10-12 设备实测本机解码器 capture 只有 16 个
     *   （4K 时约 192MB），不构成 CMA 瓶颈；详见上方声明处的完整实测数据。
     *   仅在"第三方 ffmpeg 申请 ≥64 个捕获缓冲"的异机环境下才建议打开（如设 32）。 */
    cap_buf_max = envnum("OES_VDEC_MAX_CAP_BUFS", 0);
    cap_big_h = envnum("OES_VDEC_CAP_BIG_H", 1088);
}

__attribute__((constructor))
static void vdecfix_init(void)
{
    load_env();
    fprintf(stderr, "[vdecfix] loaded enabled=%d fmt=%d smooth=%d wait=%dms eos=%d "
                    "capmax=%d(big_h>%d) dmabuf=%d\n",
            enabled, fix_fmt, smooth_mode,             wait_ms, eos_mode,
            cap_buf_max, cap_big_h, dma_export);
}

/* ---------------- 时间戳回填 FIFO ----------------
 * ★ 根因（2026-10-10 破案）：Amlogic amvdec 在 FRAME_BLOCK 模式下**不把 output
 *   buffer 的 timestamp 回传给 capture buffer**，所有出帧 buf.timestamp 恒为 0。
 *   ffmpeg v4l2_m2m 直接把它当 frame->pts ⇒ 全部帧 pts=0 ⇒ 默认 -fps_mode(CFR)
 *   判定"重复时间戳"⇒ `*** dropping frame N at ts 0` ⇒ 90 帧的片只出 2 帧。
 *   （实测：软解 90 帧，硬解默认参数只出 2 帧；加 -fps_mode passthrough 才 90 帧。）
 *   而 mediasrv 内部不会设 passthrough ⇒ 转码实际一直在丢帧。
 * 修法：QBUF(output) 时把 timestamp 压入 FIFO，DQBUF(capture) 出帧时若 timestamp
 *   为 0 就弹出回填（等价于标准 V4L2 M2M 的行为）。FIFO 空则按上一步长外推，
 *   保证严格单调递增 —— 只要 pts 递增，ffmpeg 就不会丢帧。
 */
#define TS_FIFO 256

/* ---------------- 10-bit 相关常量 ----------------
 * 注意：Amlogic 驱动 ENUM_FMT 报出的 'NM12'/'NM21' 其实就是标准头文件里的
 * V4L2_PIX_FMT_NV12M / V4L2_PIX_FMT_NV21M（fourcc 小端拼出来正好是 NM12/NM21），
 * 它们是**8-bit** 的多平面格式，不是 10-bit 专用格式。
 * 10-bit 走 P010 系（见下面的 P010M / OES_V4L2_PIX_FMT_P010）。
 *
 * 判据（实测 2026-10-08）：
 *   ffmpeg 的 v4l2_m2m 在 8-bit 时请求 capture=YU12(NV12/YUV420 系)，
 *   在 10-bit 时因为找不到对应的原始格式映射，会退化请求 capture=MJPG。
 *   MJPG 是该路径下 10-bit 的“哨兵值”，8-bit 从不出现。
 */
#define OES_V4L2_PIX_FMT_P010    0x30313050U  /* 'P010'  */
#define OES_V4L2_PIX_FMT_P010M   0x30313050U  /* 占位：Amlogic 用 P010 单/多平面同名 */
#define OES_V4L2_PIX_FMT_MJPG    0x47504a4dU  /* 'MJPG'  */

/* ---------------- per-fd 状态 ---------------- */
#define MAX_FD 256
#define VDEC_MAX_DMABUF 64      /* v5.3：单 fd 最多记录的 dma-buf 数 */
struct fd_state {
    int fd;             /* 存 fd+1，0 表示空槽 */
    int stopped;        /* 已发 V4L2_DEC_CMD_STOP（draining 中） */
    int deep;           /* 1 = 该 fd 走 10-bit(NM12) 路径 */
    unsigned deep_fmt;  /* 改写后使用的 fourcc */
    int dq_ok;          /* 成功取到的 capture 帧数 */
    int dq_cnt;         /* DQBUF 次数 */
    int ev_seen, ev_swallowed, ev_faked_eos, fake_last, poll_waits;
    long t_open, t_first_ok, t_last_ok;   /* 打开/首帧/上一帧（相对 t_start_ms） */
    int dq_eagain;                        /* DQBUF 空转次数 */
    int q_out, q_cap;                     /* QBUF(output) / QBUF(capture) 次数 */
    unsigned w, h, bpl, pixfmt, nplanes;
    unsigned req_w, req_h;   /* ★ S_FMT 时**用户请求**的宽高（驱动回填前的值） */
    int req_valid;
    unsigned sizeimage[4];
    int cap_valid;
    /* 时间戳回填（见 ts_push/ts_pop 注释） */
    struct timeval ts_fifo[TS_FIFO];
    int ts_head, ts_tail;
    long long ts_last_us;
    long long ts_delta_us;
    int ts_last_valid;
    int ts_fixed;
    /* ★ 负时间戳归一化：以首条 OUTPUT 时间戳为基准整体抬到 >=0 */
    long long pos_shift_us;
    int pos_valid;

    /* ---------- v5.3 零拷贝：解码帧的 dma-buf 导出表 ----------
     * REQBUFS(CAPTURE) 成功后立即对每个 index 发 VIDIOC_EXPBUF，
     * 拿到 dma-buf fd 存在这里；DQBUF 回来的 index 直接查这张表，
     * 即可把「刚解码完、还在内核里的帧」零拷贝交给 GPU / 编码器。
     * ★ 实测（2026-10-15）：本平台解码器 aml-vcodec-dec **支持** VIDIOC_EXPBUF
     *   （返回 EINVAL 而非 ENOTTY ⇒ vidioc_expbuf 已注册）。 */
    int dmabuf[VDEC_MAX_DMABUF];      /* 每个缓冲的 **Y 平面**（plane0）dma-buf fd */
    int dmabuf_uv[VDEC_MAX_DMABUF];   /* 每个缓冲的 **UV 交织平面**（plane1）fd，<0 表示无 */
    unsigned n_dmabuf;      /* 已成功导出的缓冲数（=REQBUFS 的实际 count） */
    int dma_tried;          /* 是否已经尝试过导出（避免每次 REQBUFS 重试） */
    int dma_ok;             /* 1=本 fd 导出成功可用 */
    unsigned last_dq_index; /* 最近一次 DQBUF 回来的 capture index */
};
static struct fd_state states[MAX_FD];

/* ---- 时间戳 FIFO 实现（必须在 struct fd_state 定义之后） ---- */
static void ts_reset(struct fd_state *s)
{
    s->ts_head = s->ts_tail = 0;
    s->ts_last_us = 0;
    s->ts_delta_us = 0;
    s->ts_last_valid = 0;
    s->ts_fixed = 0;
    s->pos_shift_us = 0;
    s->pos_valid = 0;
}

static void ts_push(struct fd_state *s, struct timeval tv)
{
    int next = (s->ts_head + 1) % TS_FIFO;
    if (next == s->ts_tail)                       /* 满：丢最旧的 */
        s->ts_tail = (s->ts_tail + 1) % TS_FIFO;
    s->ts_fifo[s->ts_head] = tv;
    s->ts_head = next;
}

static int ts_pop(struct fd_state *s, struct timeval *tv)
{
    if (s->ts_tail == s->ts_head)
        return 0;
    *tv = s->ts_fifo[s->ts_tail];
    s->ts_tail = (s->ts_tail + 1) % TS_FIFO;
    return 1;
}

static struct fd_state *st_lookup(int fd)
{
    int i;
    if (fd < 0)
        return NULL;
    for (i = 0; i < MAX_FD; i++)
        if (states[i].fd == fd + 1)
            return &states[i];
    return NULL;
}

static struct fd_state *st_create(int fd)
{
    int i;
    struct fd_state *s = st_lookup(fd);
    if (s)
        return s;
    if (fd < 0)
        return NULL;
    for (i = 0; i < MAX_FD; i++) {
        if (!states[i].fd) {
            states[i].fd = fd + 1;
            return &states[i];
        }
    }
    return NULL;
}

static void st_clear(int fd)
{
    struct fd_state *s = st_lookup(fd);
    if (s) {
        dlog("fd=%d CLOSE stop=%d dq(cnt=%d ok=%d eagain=%d) qout=%d qcap=%d "
             "ev=%d sw=%d faked=%d fakelast=%d waits=%d | first=%ldms last=%ldms span=%ldms",
             fd, s->stopped, s->dq_cnt, s->dq_ok, s->dq_eagain,
             s->q_out, s->q_cap, s->ev_seen, s->ev_swallowed,
             s->ev_faked_eos, s->fake_last, s->poll_waits,
             s->t_first_ok, s->t_last_ok, s->t_last_ok - s->t_first_ok);
        memset(s, 0, sizeof(*s));
    }
}

int close(int fd)
{
    if (!real_close)
        real_close = (close_fn)dlsym(RTLD_NEXT, "close");
    if (enabled >= 0)
        st_clear(fd);
    return real_close(fd);
}

static void fourcc(char *out, unsigned v)
{
    out[0] = v & 0xff;
    out[1] = (v >> 8) & 0xff;
    out[2] = (v >> 16) & 0xff;
    out[3] = (v >> 24) & 0xff;
    out[4] = 0;
}

static int is_capture_type(unsigned type)
{
    return type == V4L2_BUF_TYPE_VIDEO_CAPTURE ||
           type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 420 系（含单缓冲与多平面）统一映射到 NV12M：驱动实际就是 2 平面 NV12 布局 */
static int is_420_family(unsigned pixelformat)
{
    switch (pixelformat) {
    case V4L2_PIX_FMT_YUV420:
    case V4L2_PIX_FMT_YVU420:
    case V4L2_PIX_FMT_NV12:
    case V4L2_PIX_FMT_NV21:
    case V4L2_PIX_FMT_YUV420M:
    case V4L2_PIX_FMT_YVU420M:
    case V4L2_PIX_FMT_NV12M:
    case V4L2_PIX_FMT_NV21M:
        return 1;
    default:
        return 0;
    }
}

/* 判定一次 S_FMT(CAPTURE) 是否属于 10-bit（MJPG 哨兵）
 * 显式环境变量 OES_VDEC_FIX_DEEP 可强制：1=强制当 10-bit，0=强制当 8-bit，未设=自动 */
static int deep_forced(void)
{
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("OES_VDEC_FIX_DEEP");
        v = (e && *e) ? atoi(e) : -1;
    }
    return v;
}

static int is_deep_request(unsigned pf)
{
    int f = deep_forced();
    if (f == 1)
        return 1;
    if (f == 0)
        return 0;
    return pf == OES_V4L2_PIX_FMT_MJPG;
}

static void record_capture_fmt(struct fd_state *s, struct v4l2_format *f)
{
    int mp = V4L2_TYPE_IS_MULTIPLANAR(f->type);
    int i;
    s->cap_valid = 1;
    if (mp) {
        s->w = f->fmt.pix_mp.width;
        s->h = f->fmt.pix_mp.height;
        s->bpl = f->fmt.pix_mp.plane_fmt[0].bytesperline;
        s->pixfmt = f->fmt.pix_mp.pixelformat;
        s->nplanes = f->fmt.pix_mp.num_planes;
        for (i = 0; i < 4; i++)
            s->sizeimage[i] = (i < (int)f->fmt.pix_mp.num_planes)
                              ? f->fmt.pix_mp.plane_fmt[i].sizeimage : 0;
    } else {
        s->w = f->fmt.pix.width;
        s->h = f->fmt.pix.height;
        s->bpl = f->fmt.pix.bytesperline;
        s->pixfmt = f->fmt.pix.pixelformat;
        s->nplanes = 1;
        s->sizeimage[0] = f->fmt.pix.sizeimage;
    }
}

/* G_FMT：补全每个平面的 bytesperline/sizeimage，并按策略回填请求宽高。
 * ★ 不变式：**绝不把尺寸报得比驱动实际分配的大**（否则 libswscale 越界崩溃）。
 * deep(10-bit) 仅影响内部记账，不改变对外的 bpl/sizeimage。 */
static void sanitize_capture_fmt(struct fd_state *s, struct v4l2_format *f,
                                 unsigned raw_h)
{
    int mp = V4L2_TYPE_IS_MULTIPLANAR(f->type);
    unsigned w_out, h_out, h_buf, bpl0;
    int bps = 1;   /* ★ 恒为 1：驱动只按 8-bit 布局交付，绝不自作主张按 2 字节/像素 */
    int i, n;

    /* ★★★ 输出宽高的取值优先级（10-08 修复 2048x1088 误报）：
     *   ① S_FMT 时用户**请求**的宽高（最可信：libavcodec 要的就是这个）
     *   ② 驱动本次 G_FMT 报的 RAW 宽高（驱动真实解码尺寸，宏块对齐）
     * 绝不用 s->w/s->h —— 那是"S_FMT 后驱动回填值"，4K 时被填成 2048x1088
     * （libavcodec 探测阶段的最小值），会导致上层按 2048 宽建帧而越界。 */
    if (s && s->req_valid && smooth_mode) {
        w_out = s->req_w;
        h_out = s->req_h;
    } else {
        w_out = mp ? f->fmt.pix_mp.width : f->fmt.pix.width;
        h_out = mp ? f->fmt.pix_mp.height : f->fmt.pix.height;
    }
    h_buf = raw_h ? raw_h : h_out;
    if (h_buf < h_out)
        h_buf = h_out;

    if (mp) {
        n = (int)f->fmt.pix_mp.num_planes;
        if (n <= 0 || n > 4)
            f->fmt.pix_mp.num_planes = n = 1;
        bpl0 = f->fmt.pix_mp.plane_fmt[0].bytesperline;
        /* ★★★ 关键原则：**只如实汇报驱动给的值，绝不放大**。
         * 历史教训（10-08 SIGSEGV）：曾把 deep(10-bit) 的 bpl/sizeimage 强制放大 2 倍，
         * 但驱动实际只按 8-bit 分配（983040/491520），libavcodec 据此建 AVFrame 后
         * libswscale 按 2 倍 memcpy ⇒ 越界读 ⇒ SIGSEGV（core 栈：__memcpy_generic ←
         * libswscale.so.9 ← libavutil.so.60）。
         * ⇒ 驱动给多少就报多少，宁可走 8-bit 正确路径，也不要"报大"导致崩溃。 */
        if (!bpl0)
            bpl0 = s->bpl ? s->bpl : w_out * bps;
        f->fmt.pix_mp.width = w_out;
        f->fmt.pix_mp.height = h_out;
        for (i = 0; i < n; i++) {
            unsigned bpl = f->fmt.pix_mp.plane_fmt[i].bytesperline;
            unsigned sz = f->fmt.pix_mp.plane_fmt[i].sizeimage;
            if (n == 1) {                       /* 单缓冲 420 */
                if (!bpl) bpl = bpl0;
                if (!sz || sz < bpl * h_buf) sz = bpl * h_buf * 3 / 2;
            } else if (n == 2) {                /* NV12M / NM12：Y + 交错 UV */
                if (!bpl) bpl = (i == 0) ? bpl0 : (bpl0 ? bpl0 : w_out * bps);
                if (i == 0) {
                    if (!sz || sz < bpl * h_buf) sz = bpl * h_buf;
                } else {
                    unsigned uvbpl = bpl0 ? bpl0 : w_out * bps;
                    if (!sz || sz < uvbpl * (h_buf / 2)) sz = uvbpl * (h_buf / 2);
                }
            } else {                            /* YUV420M：Y / U / V */
                unsigned cb = (bpl0 / 2) ? (bpl0 / 2) : 1;
                bpl = (i == 0) ? bpl0 : cb;
                if (!sz) sz = (i == 0) ? bpl0 * h_buf : cb * (h_buf / 2);
            }
            f->fmt.pix_mp.plane_fmt[i].bytesperline = bpl;
            f->fmt.pix_mp.plane_fmt[i].sizeimage = sz;
        }
    } else {
        if (!f->fmt.pix.bytesperline)
            f->fmt.pix.bytesperline = s->bpl ? s->bpl : w_out * bps;
        bpl0 = f->fmt.pix.bytesperline;
        if (!f->fmt.pix.sizeimage || f->fmt.pix.sizeimage < bpl0 * h_buf)
            f->fmt.pix.sizeimage = bpl0 * h_buf * 3 / 2;
        f->fmt.pix.width = w_out;
        f->fmt.pix.height = h_out;
    }
}

/* ======================================================================== */
/*        v5.3 零拷贝：把「刚解码完的帧」以 dma-buf fd 形式交给调用方        */
/* ======================================================================== */
/* 背景：这条链路上最贵的一步是「解码帧从内核缓冲搬到 CPU 内存再上传 GPU」——
 *   4K nv21 一帧 12.4MB，实测上传 3.7ms/帧 + CPU 滤镜链 17ms/帧。
 *   若能把内核里的解码缓冲直接以 dma-buf 交给 GPU/EGL，这段开销就全省了。
 *
 * 可行性（2026-10-15 实测，推翻此前错误判定）：
 *   直接对 /dev/video26 发 VIDIOC_EXPBUF ⇒ errno=**EINVAL(22)** 而非 ENOTTY(25)
 *   ⇒ 本平台解码器 aml-vcodec-dec **确实注册了 vidioc_expbuf**
 *     （走 v4l2_mem2mem 的标准 v4l2_m2m_ioctl_expbuf）。
 *   ⚠ 之前用 grep 搜各模块文本段里的 expbuf 符号来判定是错的：
 *      厂商驱动只是**引用** v4l2_mem2mem 导出的符号，自己文本段里搜不到。
 *   ⚠ 另：绝不要在未走完整初始化序列时对厂商解码器裸调 REQBUFS —— 实测会
 *      在 amvdec_ports 内 Oops（vb2_core_reqbufs → aml_es_input_free+0x2594）。
 *      本实现只在「上层已经成功 REQBUFS 之后」补发 EXPBUF，是安全的。
 *
 * 用法：调用方先取 fd，再用 eglCreateImage(EGL_DMA_BUF) 建 EGLImage。
 *   注意 dma-buf fd 的所有权：**借出读取，不负责关闭**（由本模块在 REQBUFS
 *   归零/会话结束时关闭）。调用方请勿 close 它。 */
static int vdec_expbuf_alloc(struct fd_state *s, int fd, unsigned count)
{
    struct v4l2_exportbuffer exp;
    unsigned i;
    int ok = 0;

    if (!s || count == 0 || count > VDEC_MAX_DMABUF)
        return -1;
    for (i = 0; i < s->n_dmabuf; i++) {
        if (s->dmabuf[i] >= 0) {
            real_close(s->dmabuf[i]);
            s->dmabuf[i] = -1;
        }
    }
    s->n_dmabuf = 0;
    for (i = 0; i < count; i++) {
        memset(&exp, 0, sizeof(exp));
        exp.type  = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        exp.index = i;
        exp.plane = 0;                  /* 第 0 平面 = Y */
        exp.flags = O_RDWR;
        if (real_ioctl(fd, VIDIOC_EXPBUF, &exp) == 0 && exp.fd >= 0) {
            s->dmabuf[i] = exp.fd;
            s->n_dmabuf  = i + 1;
            ok++;
        } else {
            s->dmabuf[i] = -1;
            if (i == 0) {
                dlog("fd=%d EXPBUF idx0/plane0 失败 %s"
                     "（本平台可能不支持 dma-buf）", fd, strerror(errno));
                break;
            }
        }
        /* ★ NV12/NV21 是两平面：第 1 平面 = 交织 UV。
         *   少了它 GPU 侧拼不出完整的 4:2:0 图像，必须一起导出。 */
        s->dmabuf_uv[i] = -1;
        memset(&exp, 0, sizeof(exp));
        exp.type  = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        exp.index = i;
        exp.plane = 1;
        exp.flags = O_RDWR;
        if (real_ioctl(fd, VIDIOC_EXPBUF, &exp) == 0 && exp.fd >= 0)
            s->dmabuf_uv[i] = exp.fd;
    }
    return ok > 0 ? 0 : -1;
}

static void vdec_expbuf_free(struct fd_state *s)
{
    unsigned i;

    if (!s) return;
    for (i = 0; i < s->n_dmabuf; i++) {
        if (s->dmabuf[i] >= 0) {
            real_close(s->dmabuf[i]);
            s->dmabuf[i] = -1;
        }
        if (s->dmabuf_uv[i] >= 0) {
            real_close(s->dmabuf_uv[i]);
            s->dmabuf_uv[i] = -1;
        }
    }
    s->n_dmabuf = 0;
    s->dma_ok = 0;
    s->dma_tried = 0;
}

/* ======================================================================== */
/*   v5.3：dma-buf → GPU 导入自检（★ 默认关闭，仅排障用 OES_VDEC_DMA_EGL=1） */
/* ======================================================================== */
/* 验证「导出到的 dma-buf 能不能真的被 panfrost/EGL 认下来」。
 * EGL 全 dlopen，不给 vdecfix 增加任何链接依赖；失败只是打日志，不影响解码。
 * ★ 参数必须与内核缓冲真实布局一致，否则 EGL 会拒绝：
 *     NV12M/NM12 = Y 平面 + UV 交织平面（two-plane），这里只导第 0 平面做冒烟。 */
#define EGL_LINUX_DMA_BUF_EXT          0x3270
#define EGL_LINUX_DRM_FOURCC_EXT       0x3271
#define EGL_WIDTH                      0x3057
#define EGL_HEIGHT                     0x3058
#define EGL_DMA_BUF_PLANE0_FD_EXT      0x3272
#define EGL_DMA_BUF_PLANE1_FD_EXT      0x3275
#define EGL_DMA_BUF_PLANE1_OFFSET_EXT  0x3276
#define EGL_DMA_BUF_PLANE1_PITCH_EXT   0x3277
#define EGL_DMA_BUF_PLANE2_FD_EXT      0x3278
#define EGL_DMA_BUF_PLANE2_OFFSET_EXT  0x3279
#define EGL_DMA_BUF_PLANE2_PITCH_EXT   0x327A
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT  0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT   0x3274
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT 0x3445
#define EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT 0x3446
#define EGL_NONE2                      0x3038

/* 读 dma-buf fd 的真实字节数（内核 dma_buf_show_fdinfo 会导出 "size:" 行）。
 * ★ 这是唯一的地面真相：比任何 S_FMT 缓存值都可靠，用来核对
 *   我们报给 EGL 的宽高是否与真实缓冲一致。 */
static long dma_fd_size(int fd)
{
    char p[64], line[256];
    long sz = -1;
    FILE *f;

    snprintf(p, sizeof p, "/proc/self/fdinfo/%d", fd);
    if (!(f = fopen(p, "r")))
        return -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "size:", 5)) { sscanf(line + 5, "%ld", &sz); break; }
    fclose(f);
    return sz;
}

static void dma_egl_selftest(int fd, int dmabuf_fd, int dmabuf_uv_fd,
                             unsigned w, unsigned h, unsigned bpl)
{
    void *egl = NULL;
    void *(*gpa)(const char *) = NULL;
    void *(*getPD)(unsigned int, void *, const int *) = NULL;
    int   (*init)(void *, int *, int *) = NULL;
    int   (*bindAPI)(unsigned int) = NULL;
    int   (*qDevs)(int, void **, int *) = NULL;
    const char *(*qDevStr)(void *, int) = NULL;
    void *(*createImg)(void *, void *, unsigned int, void *, const int *) = NULL;
    void *dpy = NULL;
    void *img;
    int attrs[64], n = 0;
    /* ★ 用 G_FMT 取**当下真实**的宽高/跨度。REQBUFS 那一刻的值常常是
     *   ffmpeg 打开流时的猜测值（本例为 2048×1088），与真实 3840×2176
     *   不符 ⇒ Mesa 校验 dma-buf 大小 vs W/H/pitch 失败 ⇒ EGLImage 创建不出来。 */
    {
        struct v4l2_format gf;

        memset(&gf, 0, sizeof(gf));
        gf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (real_ioctl(fd, VIDIOC_G_FMT, &gf) == 0) {
            w   = gf.fmt.pix_mp.width;
            h   = gf.fmt.pix_mp.height;
            bpl = gf.fmt.pix_mp.plane_fmt[0].bytesperline;
            dlog("自检: G_FMT 校正 → %ux%u bytesperline=%u sizeimage=%u/%u",
                 w, h, bpl,
                 gf.fmt.pix_mp.plane_fmt[0].sizeimage,
                 gf.fmt.pix_mp.plane_fmt[1].sizeimage);
        }
    }

    long sz0 = dma_fd_size(dmabuf_fd);
    long sz1 = (dmabuf_uv_fd >= 0) ? dma_fd_size(dmabuf_uv_fd) : -1;
    int maj, min;
    void *devs[16];
    int ndev = 0;

    dlog("自检: dma-buf 实际大小 plane0(Y)=%ld plane1(UV)=%ld", sz0, sz1);
    /* ★ 兜底自校正：若 G_FMT 高仍算不出与缓冲一致的值，按 pitch 反推高度。
     *   （Mesa 要求 W/H/pitch 三者与 fd 实际大小自洽。） */
    if (sz0 > 0 && bpl > 0 && h && (long)bpl * (long)h != sz0) {
        unsigned hh = (unsigned)(sz0 / (long)bpl);
        dlog("自检: 高度不自洽（bpl*h=%ld vs 实际 %ld）→ 按 pitch 反推 h=%u",
             (long)bpl * (long)h, sz0, hh);
        h = hh;
    }

    egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LAZY);
    if (!egl) egl = dlopen("libEGL_mesa.so.0", RTLD_NOW | RTLD_LAZY);
    if (!egl) { dlog("自检: 无法加载 libEGL: %s", dlerror()); return; }
    gpa = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
    if (!gpa) { dlog("自检: eglGetProcAddress 缺失"); dlclose(egl); return; }

    getPD = (void *(*)(unsigned int, void *, const int *))gpa("eglGetPlatformDisplayEXT");
    init  = (int   (*)(void *, int *, int *))gpa("eglInitialize");
    bindAPI = (int (*)(unsigned int))gpa("eglBindAPI");
    qDevs   = (int (*)(int, void **, int *))gpa("eglQueryDevicesEXT");
    qDevStr = (const char *(*)(void *, int))gpa("eglQueryDeviceStringEXT");
    createImg = (void *(*)(void *, void *, unsigned int, void *, const int *))
                gpa("eglCreateImageKHR");
    if (!getPD || !init || !createImg) {
        dlog("自检: EGL 入口不全 getPD=%p init=%p createImg=%p",
             (void *)getPD, (void *)init, (void *)createImg);
        dlclose(egl);
        return;
    }
    /* ★ 与 oes_lut3d_gpu 完全一致的取 display 套路（真机验证过）：
     *   优先 EGL_PLATFORM_DEVICE_EXT + DRM 设备；拿不到才退 surfaceless。 */
    if (qDevs && qDevStr && qDevs(16, devs, &ndev) && ndev > 0) {
        const char *f = qDevStr(devs[0], 0x3233); /* EGL_DRM_DEVICE_FILE_EXT */
        dpy = getPD(0x313Fu /* EGL_PLATFORM_DEVICE_EXT */, devs[0], NULL);
        if (dpy) dlog("自检: 使用 DRM 设备 %s", f ? f : "(未知)");
    }
    if (!dpy)
        dpy = getPD(0x31DDu /* EGL_PLATFORM_SURFACELESS_MESA */, (void *)0, NULL);
    if (!dpy) { dlog("自检: 拿不到 EGLDisplay"); dlclose(egl); return; }
    if (bindAPI) bindAPI(0x30A0u /* EGL_OPENGL_ES_API */);
    {
        int maj, min;
        if (!init(dpy, &maj, &min)) { dlog("自检: eglInitialize 失败"); dlclose(egl); return; }
    }
    /* ⚠ 查询必须在 initialize **之后**——未初始化的 display 返回空串，
     *   会被误读成"不支持 dma_buf"。 */
    {
        const char *(*qs)(void *, int) = (const char *(*)(void *, int))gpa("eglQueryString");

        if (qs) {
            const char *ext = qs(dpy, 0x3055 /* EGL_EXTENSIONS */);
            const char *ven = qs(dpy, 0x3053 /* EGL_VENDOR */);
            dlog("自检: EGL_VENDOR=%s", ven ? ven : "(空)");
            dlog("自检: EGL_EXTENSIONS 含 dma_buf_import=%d / modifiers=%d",
                 ext && strstr(ext, "EGL_EXT_image_dma_buf_import") ? 1 : 0,
                 ext && strstr(ext, "EGL_EXT_image_dma_buf_import_modifiers") ? 1 : 0);
            if (ext) {
                int k;
                for (k = 0; ext[k]; ) {
                    const char *b = ext + k;
                    while (ext[k] && ext[k] != ' ') k++;
                    if (!strncmp(b, "EGL_EXT_image_dma_buf", 21) ||
                        !strncmp(b, "EGL_MESA_image_dma_buf", 22) ||
                        !strncmp(b, "EGL_KHR_image", 13)) {
                        char t[128];
                        int len = (int)(ext + k - b);
                        if (len >= (int)sizeof t) len = sizeof t - 1;
                        memcpy(t, b, len); t[len] = 0;
                        dlog("自检:   扩展 %s", t);
                    }
                    while (ext[k] == ' ') k++;
                }
            }
        }
    }

    /* ★★★ NV12/NV21 必须给**两平面**的 fd，否则 Mesa 拼不出 4:2:0 图像。
     *   plane0 = Y(w×h)，plane1 = 交织 UV(w×h/2)。 */
    n = 0;
    attrs[n++] = EGL_WIDTH;                  attrs[n++] = (int)w;
    attrs[n++] = EGL_HEIGHT;                 attrs[n++] = (int)h;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;   attrs[n++] = 0x3231564E; /* NV12 */
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;  attrs[n++] = dmabuf_fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = 0;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
    if (dmabuf_uv_fd >= 0) {
        attrs[n++] = EGL_DMA_BUF_PLANE1_FD_EXT;    attrs[n++] = dmabuf_uv_fd;
        attrs[n++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
    }
    attrs[n++] = EGL_NONE2;                  attrs[n++] = 0;

    unsigned (*getErr)(void) = (unsigned (*)(void))gpa("eglGetError");

    /* ---- ① 隔离测试：用 Y 的 fd 建 **R8 单通道** 图像 ----
     * 若能成功 ⇒ fd 本身可被 panfrost 导入，问题在多平面/格式；
     * 若也失败 ⇒ 这个 dma-buf 根本进不了 GPU（多半是导出方不是 GEM 对象）。 */
    n = 0;
    attrs[n++] = EGL_WIDTH;                  attrs[n++] = (int)w;
    attrs[n++] = EGL_HEIGHT;                 attrs[n++] = (int)h;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;   attrs[n++] = 0x20203852; /* 'R8  ' */
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;  attrs[n++] = dmabuf_fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = 0;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
    attrs[n++] = EGL_NONE2;                  attrs[n] = 0;
    img = createImg(dpy, (void *)0, EGL_LINUX_DMA_BUF_EXT, (void *)0, attrs);
    dlog("自检① R8 单平面(Y fd): %s  eglGetError=0x%x",
         img ? "★成功" : "失败", getErr ? getErr() : 0);

    /* ---- ② NV12 双平面 + **显式 LINEAR modifier** ----
     * 本 Mesa 支持 _modifiers 扩展；不显式给 modifier 时有的驱动会拒绝，
     * 这里显式声明 DRM_FORMAT_MOD_LINEAR(0) 试一次。 */
    if (dmabuf_uv_fd >= 0) {
        n = 0;
        attrs[n++] = EGL_WIDTH;                  attrs[n++] = (int)w;
        attrs[n++] = EGL_HEIGHT;                 attrs[n++] = (int)h;
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;   attrs[n++] = 0x3231564E; /* NV12 */
        attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;  attrs[n++] = dmabuf_fd;
        attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE1_FD_EXT;   attrs[n++] = dmabuf_uv_fd;
        attrs[n++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
        attrs[n++] = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_NONE2;                  attrs[n] = 0;
        img = createImg(dpy, (void *)0, EGL_LINUX_DMA_BUF_EXT, (void *)0, attrs);
        dlog("自检② NV12 双平面+显式LINEAR: %s  eglGetError=0x%x",
             img ? "★成功（GPU 可直接采样解码帧！）" : "失败",
             getErr ? getErr() : 0);
    }

    /* ---- ③ 无 modifier 的双平面（原始写法） ---- */
    n = 0;
    attrs[n++] = EGL_WIDTH;                  attrs[n++] = (int)w;
    attrs[n++] = EGL_HEIGHT;                 attrs[n++] = (int)h;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;   attrs[n++] = 0x3231564E; /* NV12 */
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;  attrs[n++] = dmabuf_fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = 0;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
    if (dmabuf_uv_fd >= 0) {
        attrs[n++] = EGL_DMA_BUF_PLANE1_FD_EXT;    attrs[n++] = dmabuf_uv_fd;
        attrs[n++] = EGL_DMA_BUF_PLANE1_OFFSET_EXT; attrs[n++] = 0;
        attrs[n++] = EGL_DMA_BUF_PLANE1_PITCH_EXT;  attrs[n++] = (int)(bpl ? bpl : w);
    }
    attrs[n++] = EGL_NONE2;                  attrs[n] = 0;

    img = createImg(dpy, (void *)0, EGL_LINUX_DMA_BUF_EXT, (void *)0, attrs);
    dlog("自检③ NV12 双平面(无modifier): %s  eglGetError=0x%x",
         img ? "★成功（GPU 可直接采样解码帧！）" : "失败",
         getErr ? getErr() : 0);
    dlclose(egl);
}

/* ★ 对外 API：取「刚 DQBUF 回来的那帧」的 dma-buf fd；无则返回 -1。 */
int oes_vdec_fix_frame_dmabuf(int fd)
{
    struct fd_state *s = st_lookup(fd);

    if (!s || !s->dma_ok || s->last_dq_index >= s->n_dmabuf)
        return -1;
    return s->dmabuf[s->last_dq_index];
}

int oes_vdec_fix_dmabuf_enabled(void)
{
    return dma_export;
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    int ret;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (!real_ioctl)
        real_ioctl = (ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
    if (enabled < 0)
        load_env();

    /* ---------- S_FMT(CAPTURE)：8-bit→NV12M / 10-bit→NM12，均双平面 ---------- */
    if (req == VIDIOC_S_FMT && arg && enabled && fix_fmt) {
        struct v4l2_format *f = (struct v4l2_format *)arg;
        if (is_capture_type(f->type)) {
            unsigned pf = V4L2_TYPE_IS_MULTIPLANAR(f->type)
                          ? f->fmt.pix_mp.pixelformat : f->fmt.pix.pixelformat;
            int deep = is_deep_request(pf);
            /* ★ v5.2.0：Main10 硬解 ⇒ NV21M（驱动 8-bit 输出本来就是 NV21 序） */
            unsigned want = deep ? OES_V4L2_PIX_FMT_P010
                          : (main10_want() ? V4L2_PIX_FMT_NV21M
                                           : V4L2_PIX_FMT_NV12M);
            /* ★ 先记住用户请求的宽高（驱动调用后会把 f 回填成宏块对齐值，
             *   那是解码器内部尺寸，不能当作"期望输出尺寸"回填给上层） */
            unsigned rq_w = V4L2_TYPE_IS_MULTIPLANAR(f->type)
                            ? f->fmt.pix_mp.width : f->fmt.pix.width;
            unsigned rq_h = V4L2_TYPE_IS_MULTIPLANAR(f->type)
                            ? f->fmt.pix_mp.height : f->fmt.pix.height;

            if (pf == want &&
                (!V4L2_TYPE_IS_MULTIPLANAR(f->type) ||
                 f->fmt.pix_mp.num_planes == 2)) {
                /* 已经是目标格式，只记状态 */
                struct fd_state *s0 = st_create(fd);
                if (s0) { s0->deep = deep; s0->deep_fmt = want; }
            } else if (is_420_family(pf) || deep) {
                char a[8], b[8];
                fourcc(a, pf);
                fourcc(b, want);
                if (V4L2_TYPE_IS_MULTIPLANAR(f->type)) {
                    f->fmt.pix_mp.pixelformat = want;
                    f->fmt.pix_mp.num_planes = 2;
                } else {
                    f->fmt.pix.pixelformat = want;
                }
                {
                    struct fd_state *s0 = st_create(fd);
                    if (s0) { s0->deep = deep; s0->deep_fmt = want; }
                }
                dlog("fd=%d S_FMT cap rewrite %s -> %s (%s np=2)", fd, a, b,
                     deep ? "10bit/deep"
                          : (main10_want() ? "Main10/NV21M" : "8bit"));
            }

            /* ★ 记录用户请求的宽高（仅在合理范围内才认，避免 0/异常值） */
            {
                struct fd_state *s0 = st_create(fd);
                if (s0 && rq_w && rq_h && rq_w <= 8192 && rq_h <= 8192) {
                    s0->req_w = rq_w; s0->req_h = rq_h; s0->req_valid = 1;
                }
            }

            /* ⛔ 已废弃（10-08 实证无效且有害）：
             *   曾在此把请求的 bytesperline/sizeimage 按 2 字节/像素报给驱动，
             *   期望它据此按 10-bit 布局交付。实测**驱动完全忽略**请求值
             *   （S_FMT 回 1280，DQBUF 仍 used=983040 即 8-bit），
             *   而 G_FMT 若跟着报大就会让 libswscale 越界崩溃（见 sanitize_capture_fmt 注释）。
             *   ⇒ 彻底移除。10-bit 交付由驱动决定，用户态不再伪造尺寸。 */
        }
    }

    /* ---------- 负时间戳归一化：必须在 real_ioctl 之前改写入参 ----------
     * 症状：片源起始 pts 为负（常见于 -ss 切割 / 带 edit list 的 mp4-mov）时，
     *   时间戳经 v4l2 m2m 透传后会被回绕成 ~2^32 µs —— 实测首 pts 变成
     *   54973952 tick（@1/12800 ≈ 4294.84s）。随后 ffmpeg 收到非单调 dts，
     *   强制每帧 +1 tick 保序 => 751 帧的产物时长塌陷到 0.18s，完全无法播放。
     *   实测（2026-10-11）本机片库 8 个样本里有 1 个首包 pts=-2002，
     *   是真实风险面，不是构造用例。
     * 修法：以本条流第一条 OUTPUT 时间戳为基准，若为负则整体抬到 0。
     *   只加常量偏移 => **帧间隔完全不变**（oes-vencd 用帧间隔推帧率，不受影响）；
     *   正常文件 shift=0 => 行为与修复前完全一致，零风险。
     * ⚠ 必须放在 real_ioctl **之前**：之后改的是出参，内核收不到。 */
    if (req == VIDIOC_QBUF && arg) {
        struct v4l2_buffer *b = (struct v4l2_buffer *)arg;
        struct fd_state *s = st_lookup(fd);
        if (s && !V4L2_TYPE_IS_CAPTURE(b->type) && pos_ts) {
            long long us = (long long)b->timestamp.tv_sec * 1000000LL
                           + b->timestamp.tv_usec;
            if (!s->pos_valid) {
                s->pos_shift_us = (us < 0) ? -us : 0;
                s->pos_valid = 1;
                if (s->pos_shift_us)
                    dlog("fd=%d POS-TS 归一化：首 OUTPUT 时间戳 %lldus -> 全局偏移 +%lldus",
                         fd, us, s->pos_shift_us);
            }
            if (s->pos_shift_us) {
                long long nus = us + s->pos_shift_us;
                b->timestamp.tv_sec  = (long)(nus / 1000000LL);
                b->timestamp.tv_usec = (long)(nus % 1000000LL);
            }
        }
    }

    /* ---------- REQBUFS(CAPTURE)：大尺寸下调捕获缓冲数，削 CMA 峰值 ----------
     * ★★★ v4.8.0 ★★★
     *   mediasrv 经 ffmpeg v4l2_m2m 默认申请 64 个 capture buffer。
     *   1080p：3.1MB × 64 ≈ 200MB（没事）；4K：12.4MB × 64 ≈ 795MB（要命，
     *   CmaTotal 才 1.18GB）⇒ 4K 解码 + 缩略图并发时 CmaFree 掉到几 MB。
     *   做法：**只在帧确实很大**（已记录的捕获高 > cap_big_h）且 count 超限时
     *   下调，1080p 及以下完全不变，避免影响既有播放体验。
     *   ⚠ 必须在 real_ioctl **之前**改 r->count，否则内核收不到。
     *   下限保护：不低于 12（v4l2 m2m 解码器普遍 8 个即可跑，12 留余量）。 */
    if (req == VIDIOC_REQBUFS && arg && enabled && cap_buf_max > 0) {
        struct v4l2_requestbuffers *r = (struct v4l2_requestbuffers *)arg;
        if (is_capture_type(r->type) && r->count > (unsigned)cap_buf_max) {
            struct fd_state *s = st_lookup(fd);
            unsigned fh = (s && s->cap_valid) ? s->h : 0;
            if (fh > (unsigned)cap_big_h) {
                unsigned want = (unsigned)cap_buf_max;
                if (want < 12) want = 12;
                if (want < r->count) {
                    unsigned sz = fh && s ? (s->sizeimage[0] + s->sizeimage[1]) : 0;
                    unsigned long long was = (unsigned long long)r->count * sz;
                    unsigned long long now = (unsigned long long)want * sz;
                    dlog("fd=%d REQBUFS cap %ux%u count %u -> %u"
                         "（大尺寸 CMA 保护，省约 %llu MB）",
                         fd, s ? s->w : 0, fh, r->count, want,
                         (was - now) / (1024ULL * 1024ULL));
                    r->count = want;
                }
            }
        }
    }

    {
        long t0 = 0, el;
        int is_dq = (req == VIDIOC_DQBUF);
        if (dbg && is_dq)
            t0 = now_ms();
        ret = real_ioctl(fd, req, arg);
        if (dbg && is_dq) {
            el = now_ms() - t0;
            if (el >= 3)
                dlog("fd=%d DQBUF blocked %ldms in kernel (rc=%d)", fd, el, ret);
        }
    }
    if (!enabled || fd < 0)
        return ret;

    /* ---------- S_FMT 返回：记录 ---------- */
    if (req == VIDIOC_S_FMT && ret == 0 && arg) {
        struct v4l2_format *f = (struct v4l2_format *)arg;
        if (is_capture_type(f->type)) {
            struct fd_state *s = st_create(fd);
            if (s) {
                char c[8];
                record_capture_fmt(s, f);
                fourcc(c, s->pixfmt);
                dlog("fd=%d S_FMT cap -> %ux%u bpl=%u size=%u/%u fmt=%s np=%u",
                     fd, s->w, s->h, s->bpl, s->sizeimage[0], s->sizeimage[1],
                     c, s->nplanes);
            }
        }
        return ret;
    }

    /* ---------- G_FMT：补全 + 回填宽高 ---------- */
    if (req == VIDIOC_G_FMT && ret == 0 && arg) {
        struct v4l2_format *f = (struct v4l2_format *)arg;
        if (is_capture_type(f->type)) {
            struct fd_state *s = st_lookup(fd);
            int mp = V4L2_TYPE_IS_MULTIPLANAR(f->type);
            unsigned raw_w = mp ? f->fmt.pix_mp.width : f->fmt.pix.width;
            unsigned raw_h = mp ? f->fmt.pix_mp.height : f->fmt.pix.height;

            if (dbg) {
                char c[8];
                fourcc(c, mp ? f->fmt.pix_mp.pixelformat : f->fmt.pix.pixelformat);
                dlog("fd=%d G_FMT cap RAW %ux%u np=%u fmt=%s bpl=%u/%u size=%u/%u", fd,
                     raw_w, raw_h, mp ? f->fmt.pix_mp.num_planes : 1, c,
                     mp ? f->fmt.pix_mp.plane_fmt[0].bytesperline : f->fmt.pix.bytesperline,
                     (mp && f->fmt.pix_mp.num_planes > 1)
                         ? f->fmt.pix_mp.plane_fmt[1].bytesperline : 0,
                     mp ? f->fmt.pix_mp.plane_fmt[0].sizeimage : f->fmt.pix.sizeimage,
                     (mp && f->fmt.pix_mp.num_planes > 1)
                         ? f->fmt.pix_mp.plane_fmt[1].sizeimage : 0);
            }
            if (s && s->cap_valid) {
                sanitize_capture_fmt(s, f, raw_h);
                if (dbg)
                    dlog("fd=%d G_FMT cap FIX %ux%u np=%u bpl=%u/%u size=%u/%u", fd,
                         mp ? f->fmt.pix_mp.width : f->fmt.pix.width,
                         mp ? f->fmt.pix_mp.height : f->fmt.pix.height,
                         mp ? f->fmt.pix_mp.num_planes : 1,
                         mp ? f->fmt.pix_mp.plane_fmt[0].bytesperline : f->fmt.pix.bytesperline,
                         (mp && f->fmt.pix_mp.num_planes > 1)
                             ? f->fmt.pix_mp.plane_fmt[1].bytesperline : 0,
                         mp ? f->fmt.pix_mp.plane_fmt[0].sizeimage : f->fmt.pix.sizeimage,
                         (mp && f->fmt.pix_mp.num_planes > 1)
                             ? f->fmt.pix_mp.plane_fmt[1].sizeimage : 0);
            }
        }
        return ret;
    }

    /* ---------- DECODER_CMD ---------- */
    if (req == VIDIOC_DECODER_CMD && ret == 0 && arg) {
        struct v4l2_decoder_cmd *cmd = (struct v4l2_decoder_cmd *)arg;
        struct fd_state *s = st_create(fd);
        dlog("fd=%d DECODER_CMD cmd=%u flags=%u (dq_ok=%d)", fd, cmd->cmd,
             cmd->flags, s ? s->dq_ok : -1);
        if (s && cmd->cmd == V4L2_DEC_CMD_STOP)
            s->stopped = 1;
        return ret;
    }

    if (req == VIDIOC_STREAMON || req == VIDIOC_STREAMOFF) {
        struct fd_state *s = st_lookup(fd);
        unsigned t = arg ? *(unsigned *)arg : 0;
        dlog("fd=%d %s type=%u cap=%d stopped=%d", fd,
             req == VIDIOC_STREAMON ? "STREAMON " : "STREAMOFF", t,
             is_capture_type(t), s ? s->stopped : -1);
        if (s && req == VIDIOC_STREAMOFF && ts_fix)
            ts_reset(s);
        return ret;
    }

    if (req == VIDIOC_REQBUFS && arg) {
        struct v4l2_requestbuffers *r = (struct v4l2_requestbuffers *)arg;
        dlog("fd=%d REQBUFS type=%u req=%u %s count=%u", fd, r->type, r->count,
             ret == 0 ? "ok" : strerror(errno), ret == 0 ? r->count : (unsigned)-1);
        if (ret == 0 && r->count == 0 && ts_fix) {
            struct fd_state *s = st_lookup(fd);
            if (s) ts_reset(s);
        }
        /* ---------- v5.3：捕获队列缓冲归零 ⇒ 释放 dma-buf ---------- */
        if (ret == 0 && r->count == 0 && is_capture_type(r->type)) {
            struct fd_state *s = st_lookup(fd);
            if (s) vdec_expbuf_free(s);
        }
        /* ---------- v5.3：捕获队列缓冲就位 ⇒ 立即导出 dma-buf ----------
         * 这一步让「解码帧」在内核里就能被 GPU 直接引用，避免 12.4MB/帧的
         * CPU 侧搬运。实测本平台 aml-vcodec-dec 支持 EXPBUF（EINVAL≠ENOTTY）。 */
        if (ret == 0 && r->count > 0 && dma_export &&
            is_capture_type(r->type) && real_close) {
            struct fd_state *s = st_lookup(fd);
            if (s && !s->dma_tried) {
                s->dma_tried = 1;
                if (vdec_expbuf_alloc(s, fd, r->count) == 0) {
                    s->dma_ok = 1;
                    dlog("★ fd=%d 解码输出 %u 帧全部导出 dma-buf 成功"
                         "（零拷贝可用，UV 平面 %s）", fd, s->n_dmabuf,
                         s->dmabuf_uv[0] >= 0 ? "已导出" : "不可用");
                    if (dma_egl_selftest_on)
                        dma_egl_selftest(fd, s->dmabuf[0], s->dmabuf_uv[0],
                                         s->w, s->h, s->bpl);
                } else {
                    s->dma_ok = 0;
                    dlog("fd=%d 解码输出 dma-buf 导出失败，走原 CPU 路径", fd);
                }
            }
        }
        return ret;
    }

    /* ---------- DQEVENT ---------- */
    if (req == VIDIOC_DQEVENT && arg) {
        struct v4l2_event *ev = (struct v4l2_event *)arg;
        struct fd_state *s = st_lookup(fd);
        if (ret == 0 && ev) {
            if (s) s->ev_seen++;
            dlog("fd=%d DQEVENT type=%u pending=%u stopped=%d dq_ok=%d", fd,
                 ev->type, ev->pending, s ? s->stopped : -1, s ? s->dq_ok : -1);
            if (ev->type == V4L2_EVENT_SOURCE_CHANGE && s && s->stopped) {
                if (eos_mode) {
                    ev->type = V4L2_EVENT_EOS;
                    memset(&ev->u, 0, sizeof(ev->u));
                    s->ev_faked_eos++;
                    dlog("fd=%d   >> SOURCE_CHANGE -> EOS", fd);
                } else {
                    s->ev_swallowed++;
                    dlog("fd=%d   >> SOURCE_CHANGE swallowed", fd);
                    errno = EAGAIN;
                    return -1;
                }
            }
        } else if (ret < 0) {
            dlog("fd=%d DQEVENT fail %s", fd, strerror(errno));
        }
        return ret;
    }

    /* ---------- QBUF：区分 input(output) 与 capture 回收 ---------- */
    if (req == VIDIOC_QBUF && arg) {
        struct fd_state *s = st_lookup(fd);
        struct v4l2_buffer *b = (struct v4l2_buffer *)arg;
        int is_cap = V4L2_TYPE_IS_CAPTURE(b->type);
        if (s) {
            if (is_cap)
                s->q_cap++;
            else
                s->q_out++;
            if (!s->t_open)
                s->t_open = now_ms() - t_start_ms;
            /* ★ 记录 output buffer 的时间戳，供出帧时回填 */
            if (!is_cap && ts_fix) {
                if (dbg)
                    dlog("fd=%d TS push %lldus", fd,
                         (long long)b->timestamp.tv_sec * 1000000LL
                         + b->timestamp.tv_usec);
                ts_push(s, b->timestamp);
            }
        }
        if (dbg) {
            unsigned used = (V4L2_TYPE_IS_MULTIPLANAR(b->type) && b->m.planes)
                            ? b->m.planes[0].bytesused : b->bytesused;
            dlog("fd=%d QBUF %s idx=%u used=%u %s (qout=%d qcap=%d)", fd,
                 is_cap ? "cap" : "out", b->index, used,
                 ret == 0 ? "ok" : strerror(errno),
                 s ? s->q_out : -1, s ? s->q_cap : -1);
        }
        return ret;
    }

    /* ---------- DQBUF：统计 + 兜底伪造 LAST ---------- */
    if (req == VIDIOC_DQBUF) {
        struct fd_state *s = st_lookup(fd);
        struct v4l2_buffer *b = arg ? (struct v4l2_buffer *)arg : NULL;
        int is_cap = b ? V4L2_TYPE_IS_CAPTURE(b->type) : 0;
        if (s) s->dq_cnt++;

        /* ★ v5.3：记下本帧的 capture index ⇒ 调用方可据此取 dma-buf */
        if (ret == 0 && b && is_cap && s)
            s->last_dq_index = b->index;

        if (ret == 0 && b && is_cap && s) {
            unsigned used = (V4L2_TYPE_IS_MULTIPLANAR(b->type) && b->m.planes)
                            ? b->m.planes[0].bytesused : b->bytesused;
            if (used) {
                long now = now_ms() - t_start_ms;
                long d = s->t_last_ok ? now - s->t_last_ok : -1;
                s->dq_ok++;
                s->t_last_ok = now;
                if (!s->t_first_ok)
                    s->t_first_ok = now;

                /* ★ 回填时间戳：驱动恒返回 0（且 ffmpeg 也没给 output 打 ts），
                 *   导致所有出帧 pts=0 ⇒ ffmpeg 默认 CFR 判"重复帧"全部丢掉。
                 *   合成规则：第 N 帧 = N * 1e6 / fps（严格递增）。fps 来自
                 *   OES_VDEC_FIX_FPS（0=关闭）；FIFO 里若有真实 ts 则优先用真值。 */
                if (ts_fix && ts_fps > 0
                    && b->timestamp.tv_sec == 0 && b->timestamp.tv_usec == 0) {
                    struct timeval tv;
                    long long prev = s->ts_last_us, cur;
                    if (ts_pop(s, &tv) &&
                        (tv.tv_sec || tv.tv_usec)) {
                        /* 真值优先 */
                    } else if (ts_fps > 0) {
                        long long us = (long long)s->ts_fixed * 1000000LL / ts_fps;
                        tv.tv_sec = (long)(us / 1000000LL);
                        tv.tv_usec = (long)(us % 1000000LL);
                    } else {
                        long long us = prev + (s->ts_delta_us > 0 ? s->ts_delta_us : 1000);
                        tv.tv_sec = (long)(us / 1000000LL);
                        tv.tv_usec = (long)(us % 1000000LL);
                    }
                    b->timestamp = tv;
                    s->ts_fixed++;
                    cur = (long long)tv.tv_sec * 1000000LL + tv.tv_usec;
                    if (s->ts_last_valid && cur > prev && cur - prev < 1000000LL)
                        s->ts_delta_us = cur - prev;
                    s->ts_last_us = cur;
                    s->ts_last_valid = 1;
                    if (dbg)
                        dlog("fd=%d TS fix -> %lldus (fixed=%d delta=%lld)",
                             fd, cur, s->ts_fixed, s->ts_delta_us);
                } else if (ts_fix) {
                    long long cur = (long long)b->timestamp.tv_sec * 1000000LL
                                    + b->timestamp.tv_usec;
                    s->ts_last_us = cur;
                    s->ts_last_valid = 1;
                }

                if (dbg)
                    dlog("fd=%d DQBUF idx=%u used=%u flags=0x%x ok=%d "
                         "t=%ldms d=%ldms", fd, b->index, used, b->flags,
                         s->dq_ok, now, d);
            }
        }

        if (ret < 0 && errno == EAGAIN) {
            if (s) s->dq_eagain++;
            if (dbg)
                dlog("fd=%d DQBUF %s EAGAIN (cap=%d stopped=%d cnt=%d ok=%d)",
                     fd, is_cap ? "cap" : "out", is_cap,
                     s ? s->stopped : -1, s ? s->dq_cnt : -1, s ? s->dq_ok : -1);
        }

        if (ret < 0 && errno == EAGAIN && s && s->stopped && b && is_cap) {
            if (V4L2_TYPE_IS_MULTIPLANAR(b->type) && b->m.planes) {
                int p;
                for (p = 0; p < (int)b->length; p++)
                    b->m.planes[p].bytesused = 0;
            } else {
                b->bytesused = 0;
            }
            b->flags |= V4L2_BUF_FLAG_LAST;
            b->index = 0;
            s->fake_last = 1;
            dlog("fd=%d DQBUF EAGAIN -> fake LAST (dq_ok=%d)", fd, s->dq_ok);
            return 0;
        }
        return ret;
    }

    return ret;
}

/*
 * poll()：draining 期间若只有 POLLPRI（假事件）、没有真实数据，就在这里等一等，
 * 让解码器把剩余的帧吐出来；实在等不到就补一个 POLLIN，让上层走到 DQBUF，
 * 由上面的兜底路径伪造空 LAST 缓冲收尾（否则 NULL/EAGAIN 会泄漏并触发断言）。
 */
int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    int ret, i;

    if (!real_poll)
        real_poll = (poll_fn)dlsym(RTLD_NEXT, "poll");
    if (enabled < 0)
        load_env();

    {
        long t0 = dbg ? now_ms() : 0, el;
        ret = real_poll(fds, nfds, timeout);
        if (dbg) {
            el = now_ms() - t0;
            if (el >= 3 && nfds >= 1)
                dlog("fd=%d poll(to=%d) blocked %ldms -> ret=%d rev=0x%x",
                     fds[0].fd, timeout, el, ret, nfds ? fds[0].revents : 0);
        }
    }
    if (!enabled || !fds || ret < 0)
        return ret;

    for (i = 0; i < (int)nfds; i++) {
        struct fd_state *s = st_lookup(fds[i].fd);
        long t0, budget;

        if (!s || !s->stopped)
            continue;
        if (!(fds[i].revents & POLLPRI))
            continue;
        /* 已经有真实数据就不干预 */
        if (fds[i].revents & (POLLIN | POLLRDNORM))
            continue;

        budget = wait_ms > 0 ? wait_ms : 0;
        t0 = now_ms();
        while (now_ms() - t0 < budget) {
            struct pollfd p2;
            int r2;
            p2.fd = fds[i].fd;
            p2.events = POLLIN | POLLRDNORM;
            p2.revents = 0;
            r2 = real_poll(&p2, 1, 20);
            if (r2 > 0 && (p2.revents & (POLLIN | POLLRDNORM))) {
                fds[i].revents |= POLLIN;
                s->poll_waits++;
                dlog("fd=%d poll: waited %ldms -> real data", fds[i].fd,
                     now_ms() - t0);
                return ret > 0 ? ret : 1;
            }
            if (r2 < 0 && errno != EINTR)
                break;
        }
        /* 等不到数据：补 POLLIN，交给 DQBUF 兜底收拾残局 */
        s->poll_waits++;
        fds[i].revents |= POLLIN;
        dlog("fd=%d poll: waited %ldms -> inject POLLIN (drain finish)",
             fds[i].fd, now_ms() - t0);
        if (ret <= 0)
            ret = 1;
    }

    return ret;
}
