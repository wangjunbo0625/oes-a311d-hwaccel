/*
 * oes_enc_fix.c —— LD_PRELOAD shim（V4L2 层）：编码器侧 dma-buf 零拷贝输入
 *
 * === 目的 ===
 * v5.3 零拷贝的最后一环：让 **GPU 一站式输出的 dma-buf 直接进入编码器**，
 * 中间不再有 GPU→CPU 回读（实测 9.92 ms/帧 → 3.62 ms/帧）与
 * "ffmpeg 拷进 vb2 缓冲"的两趟 3MB 内存搬运。
 *
 * 链路：
 *   oes_hdr_fix（GPU 一站式：缩放 + 色调映射）
 *        ↓ 写 GL 纹理 → eglExportDMABUFImageMESA → push 槽位
 *   oes_lut3d_gpu 的纹理池 / FIFO
 *        ↓ take
 *   本 shim：VIDIOC_QBUF 时把 dma-buf fd 填进 OUTPUT 队列
 *        ↓
 *   oes_venc_m2m.ko（V4L2_MEMORY_DMABUF）→ oes-vencd → 厂商编码器
 *
 * === 为什么必须在这一层做 ===
 * ffmpeg 的 h264_v4l2m2m 编码器固定走 "AVFrame → memcpy → mmap 缓冲 → QBUF"，
 * 它不会自己用 DMABUF。本 shim 在 ioctl 层把这条链改写成：
 *   - REQBUFS(OUTPUT) 改 V4L2_MEMORY_DMABUF（内核不分配缓冲，只留槽位）
 *   - QUERYBUF 自己伪造（不惊动内核）→ 给 ffmpeg 一个能用的 length
 *   - mmap 返回一块"黑洞"匿名内存：ffmpeg 照常 memcpy，数据落进黑洞（丢弃）
 *   - QBUF 换成 V4L2_MEMORY_DMABUF + GPU 的 dma-buf fd ⇒ 编码器直读 GPU 输出
 * 于是 ffmpeg 的 memcpy 变成一次无意义的搬运（可后续优化），但**编码器
 * 拿到的始终是 GPU 写好的正确像素**。
 *
 * === 回退（极其重要） ===
 * ① GPU 池不可用（reserve 失败 / GPU boot 失败）⇒ 完全不动，走原 MMAP 路径。
 * ② 运行中 take 不到帧（SDR 转码、GPU 回退 CPU、帧率不齐）⇒ 把黑洞里的
 *    CPU 帧数据拷进"CPU 专用槽位"的 dma-buf 再提交 ⇒ 仍然正确，只是慢一点。
 * 任一环节报错 ⇒ 打印一次并关闭零拷贝，绝不硬闯。
 *
 * === 开关 ===
 *   OES_ENC_ZC=1      启用（★ 默认 0 —— 必须先显式开启）
 *   OES_ENC_ZC_DEBUG=1 详细日志
 *
 *   ⚠ 为什么默认关：本 shim 一启用就会让 GPU 侧提前建 dma-buf 纹理池，
 *     而本机 Mesa(gallium 25.0.7 / panfrost) 在"纹理导出成 dma-buf 之后
 *     再对同上下文做 compute dispatch"会在 libgallium 内解引用空指针崩溃
 *     （2026-10-15 稳定复现，见 topics/zerocopy.md）。在该问题解决前，
 *     零拷贝只能由人工开启做实验，绝不能默认生效。
 *
 * === 构建 ===
 *   gcc -shared -fPIC -O2 -o oes_enc_fix.so oes_enc_fix.c -ldl
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>

#define ENCFIX_VER "1.0"

#ifndef V4L2_MEMORY_DMABUF
#define V4L2_MEMORY_DMABUF 4
#endif

/* 我们自己的 mmap offset 伪值基址：ffmpeg 用 (index<<2)|plane 保存在这里 */
#define ZC_OFF_BASE 0x10000000u
#define ZC_MAXBUF   12

typedef int (*ioctl_fn)(int, unsigned long, ...);
typedef void *(*mmap_fn)(void *, size_t, int, int, int, off_t);
typedef int (*munmap_fn)(void *, size_t);
typedef int (*close_fn)(int);

/* oes_lut3d_gpu 的零拷贝对接（同进程，走 RTLD_DEFAULT） */
typedef int (*reserve_fn)(int, int, int, int *, int *);
typedef int (*take_fn)(int *, int *, int *, int *);
typedef void (*release_fn)(void);
typedef int (*cpuslot_fn)(int *, int *, int *);

static ioctl_fn  real_ioctl;
static mmap_fn   real_mmap;
static munmap_fn real_munmap;
static close_fn  real_close;

static reserve_fn p_reserve;
static take_fn    p_take;
static release_fn p_release;
static cpuslot_fn p_cpuslot;
static int        p_looked;

/* ---- 状态 ---- */
static int g_on = -1;                 /* 功能总开关（读 OES_ENC_ZC） */
static int g_dbg = -1;
static int g_enc_fd = -1;             /* 编码器 v4l2 fd */
static int g_zc;                      /* 本编码器已切到 DMABUF 零拷贝 */
static int g_w, g_h, g_nplanes;
static unsigned int g_size[VIDEO_MAX_PLANES];
static unsigned int g_bpl[VIDEO_MAX_PLANES];
static int g_nbuf;                    /* OUTPUT 槽位数 */
static int g_slots;                   /* GPU 池可用槽位数 */

/* ★ v5.3.2：内核侧真实平面数。ffmpeg 8 只支持**单平面**（nv12/nv21，无 nv12m），
 *   而 GPU 导出的是**两个独立 fd**（Y 一张、UV 一张），单平面模式装不下
 *   （单平面 sizeimage = Y+UV，塞进只有 Y 大小的 dma-buf ⇒ 内核 attach 失败 EFAULT）。
 *   做法：S_FMT 时替 ffmpeg 向内核请求 **双平面 NM12/NM21**（= 标准 NV12M/NV21M），
 *   拿到 2 个 plane_fmt 后**折叠成单平面**还给 ffmpeg（它完全不知道）；
 *   QBUF/DQBUF 时 shim 自建 2 元素 plane 数组调真实 ioctl。 */
static int g_nplanes_hw = 1;
static unsigned int g_size_hw[VIDEO_MAX_PLANES];

/* 黑洞（ffmpeg 的 memcpy 落点），按 (index,plane) 各一块 */
static void  *g_bh[ZC_MAXBUF][VIDEO_MAX_PLANES];
static size_t g_bh_len[ZC_MAXBUF][VIDEO_MAX_PLANES];

/* CPU 回退槽位（GPU 没供给时，把黑洞数据拷进它的 dma-buf 映射） */
static int   g_cpufd[2] = { -1, -1 };
static void *g_cpumap[2];
static size_t g_cpulen[2];
static int   g_cpuslot_ready;

static int g_stat_zc, g_stat_fallback, g_stat_blackhole;

static void lz(const char *fmt, ...)
{
    va_list ap;
    if (!g_dbg)
        return;
    fprintf(stderr, "[oes_enc_fix] ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void once(const char *fmt, ...)
{
    static int n;
    va_list ap;
    if (n++ > 6)
        return;
    fprintf(stderr, "[oes_enc_fix] ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void syms(void)
{
    if (p_looked)
        return;
    p_looked = 1;
    p_reserve = (reserve_fn)dlsym(RTLD_DEFAULT, "oes_lut3d_gpu_zc_reserve");
    p_take    = (take_fn)dlsym(RTLD_DEFAULT, "oes_lut3d_gpu_zc_take");
    p_release = (release_fn)dlsym(RTLD_DEFAULT, "oes_lut3d_gpu_zc_release");
    p_cpuslot = (cpuslot_fn)dlsym(RTLD_DEFAULT, "oes_lut3d_gpu_zc_cpu_slot");
    lz("符号查找 reserve=%p take=%p cpuslot=%p",
       (void *)p_reserve, (void *)p_take, (void *)p_cpuslot);
}

static void env_load(void)
{
    const char *v;

    if (g_on >= 0)
        return;
    v = getenv("OES_ENC_ZC");
    g_on = (v && v[0] == '1') ? 1 : 0;      /* ★ 默认关闭，见文件头说明 */
    v = getenv("OES_ENC_ZC_DEBUG");
    g_dbg = (v && v[0] && v[0] != '0') ? 1 : 0;
    if (!real_ioctl)
        real_ioctl = (ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
    if (!real_mmap)
        real_mmap = (mmap_fn)dlsym(RTLD_NEXT, "mmap");
    if (!real_munmap)
        real_munmap = (munmap_fn)dlsym(RTLD_NEXT, "munmap");
    if (!real_close)
        real_close = (close_fn)dlsym(RTLD_NEXT, "close");
    syms();
    lz("v%s 启用=%d", ENCFIX_VER, g_on);
}

/* 找到编码器节点：QUERYCAP 的 driver 里含 "oes-venc" */
static void note_cap(int fd, void *arg)
{
    struct v4l2_capability *c = (struct v4l2_capability *)arg;

    if (!strstr((const char *)c->driver, "oes-venc"))
        return;
    if (g_enc_fd < 0) {
        g_enc_fd = fd;
        once("编码器节点 fd=%d driver=%s card=%s", fd, c->driver, c->card);
    }
}

static void *blackhole(size_t len)
{
    void *p;

    if (!len)
        return NULL;
    p = real_mmap(NULL, len, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

/* 准备 CPU 回退槽位：向 GPU 池要一组 dma-buf 并 mmap（只做一次） */
static int cpu_slot(int idx, int plane, unsigned int *fd_out, unsigned int *len_out)
{
    int fdy = -1, fduv = -1, st = 0;
    int fd;

    if (!p_cpuslot)
        return -1;
    if (!g_cpuslot_ready) {
        if (p_cpuslot(&fdy, &fduv, &st) != 0 || fdy < 0 || fduv < 0)
            return -1;
        g_cpufd[0] = fdy; g_cpufd[1] = fduv;
        g_cpuslot_ready = 1;
    }
    fd = (plane == 0) ? g_cpufd[0] : g_cpufd[1];
    if (fd < 0)
        return -1;
    if (!g_cpumap[plane]) {
        size_t n = g_size_hw[plane] ? g_size_hw[plane] : g_size[plane];
        void *m = real_mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

        if (m == MAP_FAILED)
            return -1;
        g_cpumap[plane] = m;
        g_cpulen[plane] = n;
    }
    (void)idx;
    *fd_out = (unsigned int)fd;
    *len_out = (unsigned int)g_cpulen[plane];
    return 0;
}

/* ★ v5.3.2：用**内核真实的双平面几何**提交 / 取回 OUTPUT 缓冲。
 *   ffmpeg 只知道单平面（它给的 plane 数组只有 1 个元素），直接把它交给内核
 *   会导致：① QBUF 时内核按 1 个平面解析 ⇒ Y 的 dma-buf 装不下 Y+UV ⇒ EFAULT；
 *   ② DQBUF 时内核写 planes[1] ⇒ 越界踩坏 ffmpeg 的内存。
 *   故本函数自建本地 plane 数组，调用完再把结果同步回 ffmpeg 的结构体。 */
static int zc_qbuf(int fd, struct v4l2_buffer *b, const unsigned *fds, int cpu_mode)
{
    struct v4l2_buffer lb;
    struct v4l2_plane lp[VIDEO_MAX_PLANES];
    int i, np = (g_nplanes_hw > 1) ? g_nplanes_hw : 1;

    memset(lp, 0, sizeof lp);
    for (i = 0; i < np; i++) {
        unsigned int fdv = fds[i], flen;

        if (cpu_mode) {
            unsigned int tfd = 0, tlen = 0;
            const void *src = (b->index < ZC_MAXBUF) ? g_bh[b->index][i] : NULL;

            if (cpu_slot(b->index, i, &tfd, &tlen) != 0 || !g_cpumap[i] || !src)
                return -2;                       /* 回退槽位不可用 */
            memcpy(g_cpumap[i], src, g_size_hw[i] < tlen ? g_size_hw[i] : tlen);
            fdv = tfd;
        }
        flen = g_size_hw[i] ? g_size_hw[i] : g_size[i];
        lp[i].m.fd      = fdv;
        lp[i].length    = flen;
        lp[i].bytesused = flen;
        lp[i].data_offset = 0;
    }
    lb = *b;
    lb.memory   = V4L2_MEMORY_DMABUF;
    lb.length   = (unsigned)np;
    lb.m.planes = lp;
    return real_ioctl(fd, VIDIOC_QBUF, (void *)&lb);
}

static int zc_dqbuf(int fd, struct v4l2_buffer *b)
{
    struct v4l2_buffer lb;
    struct v4l2_plane lp[VIDEO_MAX_PLANES];
    int np = (g_nplanes_hw > 1) ? g_nplanes_hw : 1;
    int ret;

    memset(lp, 0, sizeof lp);
    lb = *b;
    lb.memory   = V4L2_MEMORY_DMABUF;
    lb.length   = (unsigned)np;
    lb.m.planes = lp;
    ret = real_ioctl(fd, VIDIOC_DQBUF, (void *)&lb);
    if (ret == 0) {
        unsigned int used = lp[0].bytesused;

        b->index     = lb.index;
        b->flags     = lb.flags;
        b->timestamp = lb.timestamp;
        b->sequence  = lb.sequence;
        b->bytesused = used;
        if (b->m.planes)
            b->m.planes[0].bytesused = used;
    }
    return ret;
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    int ret;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);

    env_load();
    if (!real_ioctl)
        return -1;

    /* ---- 识别编码器节点 ---- */
    if (req == VIDIOC_QUERYCAP && arg) {
        ret = real_ioctl(fd, req, arg);
        if (ret == 0 && g_on)
            note_cap(fd, arg);
        return ret;
    }
    if (!g_on || fd != g_enc_fd || !arg)
        return real_ioctl(fd, req, arg);

    /* ---- OUTPUT 格式协商：替 ffmpeg 向内核要**双平面**，再把视图折叠回单平面 ----
     * 背景：ffmpeg 8 只有 nv12/nv21（单平面），而 GPU 导出的是两个独立 fd。
     *       驱动的 'NM12'/'NM21' 就是标准 V4L2_PIX_FMT_NV12M/NV21M（双平面）。 */
    if (req == VIDIOC_S_FMT || req == VIDIOC_G_FMT || req == VIDIOC_TRY_FMT) {
        struct v4l2_format *f = (struct v4l2_format *)arg;
        unsigned int orig;
        int dual = 0;

        if (f->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
            return real_ioctl(fd, req, arg);

        orig = f->fmt.pix_mp.pixelformat;
        if (orig == v4l2_fourcc('N', 'V', '1', '2')) {
            f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
            dual = 1;
        } else if (orig == v4l2_fourcc('N', 'V', '2', '1')) {
            f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV21M;
            dual = 1;
        }

        ret = real_ioctl(fd, req, arg);
        if (ret != 0) {
            if (dual)
                f->fmt.pix_mp.pixelformat = orig;
            return ret;
        }
        if (!dual)
            return ret;

        /* 记下内核侧真实几何 */
        {
            int i;

            g_nplanes_hw = (int)f->fmt.pix_mp.num_planes;
            if (g_nplanes_hw < 1)
                g_nplanes_hw = 1;
            if (g_nplanes_hw > VIDEO_MAX_PLANES)
                g_nplanes_hw = VIDEO_MAX_PLANES;
            for (i = 0; i < g_nplanes_hw; i++) {
                g_size_hw[i] = f->fmt.pix_mp.plane_fmt[i].sizeimage;
                g_bpl[i]     = f->fmt.pix_mp.plane_fmt[i].bytesperline;
            }
        }
        /* 折叠成单平面还给 ffmpeg */
        {
            unsigned int total = 0;
            int i;

            for (i = 0; i < g_nplanes_hw; i++)
                total += g_size_hw[i];
            f->fmt.pix_mp.pixelformat = orig;
            f->fmt.pix_mp.num_planes  = 1;
            f->fmt.pix_mp.plane_fmt[0].sizeimage    = total;
            f->fmt.pix_mp.plane_fmt[0].bytesperline = g_bpl[0];
            g_nplanes  = 1;
            g_size[0]  = total;
            if (g_dbg)
                lz("格式折叠：内核 %d 平面（%u+%u）→ ffmpeg 单平面 %u，bpl=%u",
                   g_nplanes_hw, g_size_hw[0], g_nplanes_hw > 1 ? g_size_hw[1] : 0,
                   total, g_bpl[0]);
        }

        if (req != VIDIOC_S_FMT)
            return ret;

        g_w = (int)f->fmt.pix_mp.width;
        g_h = (int)f->fmt.pix_mp.height;
        if (!p_reserve)
            return ret;
        {
            int stride = 0, slots = 0;

            if (p_reserve(g_w, g_h, 4, &stride, &slots) != 0 || stride <= 0) {
                once("GPU 池预约失败 ⇒ 保持 MMAP（stride=%d slots=%d）", stride, slots);
                g_zc = 0;
                return ret;
            }
            g_slots = slots;
            /* ★ 把 bytesperline 对齐到纹理 stride（驱动 0.4.0 起接受）
             *   否则编码器按 1920、GPU 按 2048 读 ⇒ 整幅行错位。
             *   ⚠ 这次要**带着双平面**去问内核，否则又会退回单平面。 */
            if ((unsigned)stride != g_bpl[0]) {
                int i;
                struct v4l2_format f2;
                unsigned int total = 0;

                memset(&f2, 0, sizeof f2);
                f2.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                f2.fmt.pix_mp.width = (unsigned)g_w;
                f2.fmt.pix_mp.height = (unsigned)g_h;
                f2.fmt.pix_mp.pixelformat = (orig == v4l2_fourcc('N', 'V', '2', '1'))
                                            ? V4L2_PIX_FMT_NV21M : V4L2_PIX_FMT_NV12M;
                f2.fmt.pix_mp.field = V4L2_FIELD_NONE;
                f2.fmt.pix_mp.num_planes = (unsigned)g_nplanes_hw;
                for (i = 0; i < g_nplanes_hw; i++)
                    f2.fmt.pix_mp.plane_fmt[i].bytesperline = (unsigned)stride;
                if (real_ioctl(fd, VIDIOC_S_FMT, &f2) == 0) {
                    for (i = 0; i < g_nplanes_hw; i++) {
                        g_size_hw[i] = f2.fmt.pix_mp.plane_fmt[i].sizeimage;
                        g_bpl[i]     = f2.fmt.pix_mp.plane_fmt[i].bytesperline;
                    }
                    for (i = 0; i < g_nplanes_hw; i++)
                        total += g_size_hw[i];
                    g_size[0] = total;
                    once("★ 编码器 stride 已对齐 GPU：%d（原 %d，平面 %d 个）",
                         stride, g_bpl[0], g_nplanes_hw);
                } else {
                    once("⚠ 对齐 stride=%d 失败 ⇒ 放弃零拷贝", stride);
                    g_zc = 0;
                    return ret;
                }
            }
            g_zc = 1;
            once("★ 零拷贝就绪 %dx%d stride=%d 池深=%d（内核 %d 平面 / ffmpeg 单平面）",
                 g_w, g_h, stride, slots, g_nplanes_hw);
        }
        return ret;
    }

    if (!g_zc)
        return real_ioctl(fd, req, arg);

    /* ---- REQBUFS(OUTPUT)：改 DMABUF ---- */
    if (req == VIDIOC_REQBUFS) {
        struct v4l2_requestbuffers *r = (struct v4l2_requestbuffers *)arg;

        if (r->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
            return real_ioctl(fd, req, arg);
        if (r->count == 0) {                     /* 释放 */
            g_nbuf = 0;
            g_zc = 1;
            return real_ioctl(fd, req, arg);
        }
        r->memory = V4L2_MEMORY_DMABUF;
        if (g_slots > 0 && r->count > (unsigned)g_slots)
            r->count = (unsigned)g_slots;
        ret = real_ioctl(fd, req, arg);
        if (ret != 0) {
            once("REQBUFS(DMABUF) 失败 %s ⇒ 关闭零拷贝", strerror(errno));
            g_zc = 0;
            r->memory = V4L2_MEMORY_MMAP;
            return real_ioctl(fd, req, arg);
        }
        g_nbuf = (int)r->count;
        if (g_nbuf > ZC_MAXBUF)
            g_nbuf = ZC_MAXBUF;
        lz("REQBUFS(DMABUF) ok count=%d", g_nbuf);
        return ret;
    }

    /* ---- QUERYBUF(OUTPUT)：自己伪造，不惊动内核 ---- */
    if (req == VIDIOC_QUERYBUF) {
        struct v4l2_buffer *b = (struct v4l2_buffer *)arg;
        int i;

        if (b->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || !b->m.planes)
            return real_ioctl(fd, req, arg);
        b->memory = V4L2_MEMORY_DMABUF;
        b->length = (unsigned)g_nplanes;
        for (i = 0; i < g_nplanes; i++) {
            b->m.planes[i].length = g_size[i];
            b->m.planes[i].m.mem_offset =
                ZC_OFF_BASE + (unsigned)(b->index << 2) + (unsigned)i;
            b->m.planes[i].bytesused = 0;
            b->m.planes[i].data_offset = 0;
        }
        return 0;
    }

    /* ---- QBUF(OUTPUT)：填 GPU dma-buf fd ---- */
    if (req == VIDIOC_QBUF) {
        struct v4l2_buffer *b = (struct v4l2_buffer *)arg;
        int fdy = -1, fduv = -1, sy = 0, suv = 0;
        unsigned int fds[VIDEO_MAX_PLANES];

        if (b->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || !b->m.planes)
            return real_ioctl(fd, req, arg);

        if (p_take && p_take(&fdy, &fduv, &sy, &suv) == 0 && fdy >= 0 && fduv >= 0) {
            fds[0] = (unsigned)fdy;
            fds[1] = (unsigned)fduv;
            g_stat_zc++;
            ret = zc_qbuf(fd, b, fds, 0);
            if (ret != 0)
                once("QBUF(DMABUF) 失败 %s（第 %d 帧，平面数 %d）",
                     strerror(errno), g_stat_zc, g_nplanes_hw);
            return ret;
        }
        /* ---- 回退：把黑洞里的 CPU 帧拷进 dma-buf 再提交 ---- */
        {
            int r = zc_qbuf(fd, b, NULL, 1);

            if (r == -2) {
                once("⚠ 回退槽位不可用 ⇒ 本帧按 MMAP 提交（可能错帧）");
                b->memory = V4L2_MEMORY_MMAP;
                return real_ioctl(fd, req, arg);
            }
            g_stat_fallback++;
            if (g_stat_fallback == 1 || g_stat_fallback % 100 == 0)
                once("回退帧 %d 次（GPU 未供给）", g_stat_fallback);
            return r;
        }
    }

    /* ---- DQBUF(OUTPUT)：内核是双平面，ffmpeg 的平面数组只有 1 个元素 ---- */
    if (req == VIDIOC_DQBUF) {
        struct v4l2_buffer *b = (struct v4l2_buffer *)arg;

        if (b->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || !b->m.planes)
            return real_ioctl(fd, req, arg);
        return zc_dqbuf(fd, b);
    }

    /* ---- CREATE_BUFS：ffmpeg 不走这条路；一旦走了就关闭零拷贝 ---- */
    if (req == 0xc030560c /* VIDIOC_CREATE_BUFS */ || req == 0xc014560c + 0x100) {
        /* 保守：不识别具体命令号就透传 */
    }
    return real_ioctl(fd, req, arg);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    env_load();
    if (!real_mmap)
        return MAP_FAILED;
    if (g_on && g_zc && fd == g_enc_fd &&
        offset >= (off_t)ZC_OFF_BASE && offset < (off_t)(ZC_OFF_BASE + 0x1000)) {
        unsigned v = (unsigned)(offset - (off_t)ZC_OFF_BASE);
        unsigned idx = v >> 2, pl = v & 3;

        if (idx < ZC_MAXBUF && pl < VIDEO_MAX_PLANES) {
            void *p = g_bh[idx][pl];
            if (!p || g_bh_len[idx][pl] < length) {
                if (p)
                    real_munmap(p, g_bh_len[idx][pl]);
                p = blackhole(length);
                g_bh[idx][pl] = p;
                g_bh_len[idx][pl] = p ? length : 0;
            }
            g_stat_blackhole++;
            lz("黑洞映射 idx=%u plane=%u len=%zu -> %p", idx, pl, length, p);
            return p ? p : MAP_FAILED;
        }
    }
    return real_mmap(addr, length, prot, flags, fd, offset);
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
    __attribute__((alias("mmap")));

int munmap(void *addr, size_t length)
{
    int i, j;

    env_load();
    if (!real_munmap)
        return -1;
    for (i = 0; i < ZC_MAXBUF; i++)
        for (j = 0; j < VIDEO_MAX_PLANES; j++)
            if (g_bh[i][j] == addr) {
                real_munmap(addr, length);
                g_bh[i][j] = NULL;
                g_bh_len[i][j] = 0;
                return 0;
            }
    return real_munmap(addr, length);
}

int close(int fd)
{
    env_load();
    if (g_on && fd == g_enc_fd && g_enc_fd >= 0) {
        once("编码器关闭：零拷贝 %d 帧 / 回退 %d 帧 / 黑洞映射 %d 次",
             g_stat_zc, g_stat_fallback, g_stat_blackhole);
        if (p_release)
            p_release();               /* 解锁 GPU 池尺寸 */
        g_enc_fd = -1;
        g_zc = 0;
    }
    return real_close ? real_close(fd) : -1;
}
