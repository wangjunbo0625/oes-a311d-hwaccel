/*
 * oes_cachecopy.so —— 解码 capture buffer 缓存化（LD_PRELOAD 垫片）
 * =====================================================================
 * 背景（4.0.0 第三方实测缺陷 #4，2026-10-11）：
 *   Amlogic VDEC 的 capture buffer 是 non-cached / write-combine 映射，
 *   ffmpeg 的 swscale / tonemap 等 CPU 滤波器直接读非常慢
 *   （720p 转码 CPU ~319%，4K HEVC 10bit→720p 仅 ~9fps）。
 *
 * 方案：
 *   hook mmap64：
 *     - CAPTURE_MPLANE 的 mmap → 返回一块 anon 缓存映射（把真实映射内容拷过来）
 *     - OUTPUT_MPLANE（码流输入，内核要直接读）保持原样，**绝不替换**
 *   hook ioctl(VIDIOC_DQBUF)：
 *     - 对 CAPTURE_MPLANE，按 planes[i].m.mem_offset 找到对应缓存，
 *       把真实映射整帧 memcpy 到缓存（每帧 2 个 plane：Y + UV）
 *
 * 【设备实证（strace + QUERYBUF dump，2026-10-11）】
 *   - 本内核头文件里 V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE = 9
 *                       V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE  = 10
 *     （与 Linux 主线相反！必须用头文件常量，不能写死 9/10）
 *   - CAPTURE mmap offset : 0x40000000 起；Y=base+idx*0x8000，
 *                           UV=Y+0x1000；plane 长 2088960 / 1044480
 *   - OUTPUT  mmap offset : 0 起，步进 32768
 *   - QUERYBUF / DQBUF 都返回 planes[i].m.mem_offset = 真实 mmap offset
 *   - 【重要】绝不能把 OUTPUT 替换掉：内核从真实映射直接读码流，
 *     一旦被换成 anon 缓存 → 解码失败 → SIGSEGV（已实测复现）
 *
 * 【v4.3.0 修正（实测发现 v4.1.0 的 so 从未生效）】
 *   在设备上用 nm -D 查 /usr/trim/bin/mediasrv，其未定义符号为：
 *       U mmap@GLIBC_2.17      ← ★ 主用 32 位 mmap（不是 mmap64！）
 *       U mmap64@GLIBC_2.17
 *       U v4l2_ioctl           ← ★ 走 libv4l2 的封装，不是裸 ioctl！
 *   而 v4.1.0 只 hook 了 mmap64 + ioctl ⇒ 两条都没被调用到 ⇒
 *   stats 恒为 replaced=0 copy=0 skipped=0。**功能等于没开**。
 *   修法：同时 hook `mmap` / `mmap64` / `ioctl` / `v4l2_ioctl`，
 *   全部转发到同一份逻辑（用 off_t 收口，避免 32/64 位签名差异）。
 *
 * 环境变量：
 *   OES_CACHECOPY=0/1            总开关（默认 1）
 *   OES_CACHECOPY_MODE=touch     只按页读（对照用，不拷贝）
 *   OES_CACHECOPY_DEBUG=1        写日志 /tmp/oes_cachecopy.log
 *   OES_CACHECOPY_STATS=<path>   退出时写统计（默认 /tmp/oes_cachecopy.stats）
 *
 * 【★ v4.8.2 新增：首帧取证 + 近黑熔断（与 OES_CACHECOPY 解耦）】
 *   背景：第三方实测 4K HDR(HEVC Main10) 硬解输出"接近全黑、偏蓝、右缘花纹"。
 *   需要一个**不依赖复制模式**的观测点：本 .so 始终在 LD_PRELOAD 里，
 *   是唯一能同时拿到「真实映射地址」与「DQBUF 事件」的组件。
 *   做法：① mmap 登记与"是否替换成缓存"解耦（OES_CACHECOPY=0 时也登记真身）；
 *         ② DQBUF 后只看**前 8 帧**，对 Y 平面抽样统计两个量：
 *              mean（均值） 与 zero_ratio（恰好等于 0 的字节占比）
 *            —— 10bit(P010) 被当成 8bit NV12 解读时，每个 16bit 样点的低字节
 *               恒为 0 ⇒ zero_ratio ≈ 0.5 且 mean 很低，是**很强的指纹**；
 *               正常暗场则 zero_ratio 极小。
 *         ③ 命中（zero_ratio ≥ 0.30 且 mean < 48）→ 追加一行到
 *            /var/log/oes-vdec-black.log（每进程最多 8 行，不会泛滥）。
 *   开关：OES_VDEC_BLACKCHK=0 关闭（默认 1）
 *         OES_VDEC_DUMP=1   额外把首帧 Y 平面原始字节 dump 到
 *                           /tmp/oes-vdec-dump-*.raw（默认 0，取证用）
 *
 * 【★ v4.7.0 修正：touch 模式画面全黑的 mmap bug（第三方点名 ④）】
 *   缺陷：v4.1~4.6 的 touch 模式在 cc_mmap_common() 里**照样把 capture
 *         mmap 替换成匿名缓存 cp**，而
 *         (a) cp 从未被填充（touch 模式的 do_copy 分支只读 rp、不 memcpy），
 *         (b) do_copy 里 touch 分支的守卫是 `!e->rp || !e->cp`，而 touch
 *             模式下 cp 恒为 NULL ⇒ 该分支根本不会执行。
 *   后果：应用拿到的 capture 指针指向**未初始化的匿名内存（全零）**
 *         ⇒ 解码后画面**全黑**（或全绿），且 cpu 不降反升。
 *   修法（语义纠正）：
 *     - touch 模式**不替换映射**：登记 rp 后直接返回真实映射 rp；
 *     - do_copy 的守卫拆开：copy 分支要求 rp && cp，touch 分支只要求 rp。
 *   这样 touch 模式的画面与"不开垫片"完全一致（对照有效），
 *   只多出"按页读一遍"的开销 —— 它本来就是用来量化"不拷贝≈无加速"
 *   这个对照结论的。
 *
 * 编译：gcc -shared -fPIC -O2 -o oes_cachecopy.so oes_cachecopy.c -ldl
 * 用法：LD_PRELOAD=.../oes_vdec_fix.so:.../oes_hdr_fix.so:.../oes_cachecopy.so
 *       （**必须放在原有组件之后**）
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

static void *(*r_mmap64)(void *, size_t, int, int, int, off64_t);
static void *(*r_mmap)(void *, size_t, int, int, int, off_t);
static int   (*r_ioctl)(int, unsigned long, void *);
static int   (*r_v4l2_ioctl)(int, unsigned long, void *);

static int g_on = -1, g_dbg = 0, g_mode_copy = 1;
/* ★ v4.8.2：近黑熔断 / 取证（独立于 g_on，默认开检测、关 dump） */
static int g_chk = -1, g_dump = -1;
static int g_chk_done = 0;              /* 已检测帧数（上限 8） */
static unsigned long st_black;          /* 命中近黑指纹的次数 */
static unsigned long st_rep, st_copy, st_touch, st_skip, st_touch_rep;

static void dbg(const char *fmt, ...)
{
    va_list ap; int f;
    if (!g_dbg) return;
    f = open("/tmp/oes_cachecopy.log", O_WRONLY|O_APPEND|O_CREAT, 0644);
    if (f < 0) return;
    va_start(ap, fmt);
    { char b[512]; int n = vsnprintf(b, sizeof(b), fmt, ap);
      if (n > 0) write(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b));
      write(f, "\n", 1); }
    va_end(ap); close(f);
}

static void env_init(void)
{
    const char *e;
    if (g_on >= 0) return;
    e = getenv("OES_CACHECOPY");        g_on  = e ? atoi(e) : 1;
    e = getenv("OES_CACHECOPY_DEBUG");  g_dbg = e ? atoi(e) : 0;
    e = getenv("OES_CACHECOPY_MODE");
    if (e && (!strcmp(e, "touch") || !strcmp(e, "pages"))) g_mode_copy = 0;
    /* ★ v4.8.2：近黑检测默认开（只看前 8 帧，代价可忽略）；dump 默认关 */
    e = getenv("OES_VDEC_BLACKCHK");    g_chk  = e ? atoi(e) : 1;
    e = getenv("OES_VDEC_DUMP");        g_dump = e ? atoi(e) : 0;
}

/* 追加一行到取证日志（只在命中时调用，每进程最多 8 行） */
static void note_black(const char *fmt, ...)
{
    va_list ap; int f;
    f = open("/var/log/oes-vdec-black.log", O_WRONLY|O_APPEND|O_CREAT, 0644);
    if (f < 0) f = open("/tmp/oes-vdec-black.log", O_WRONLY|O_APPEND|O_CREAT, 0644);
    if (f < 0) return;
    va_start(ap, fmt);
    { char b[512]; int n = vsnprintf(b, sizeof(b), fmt, ap);
      if (n > 0) write(f, b, n < (int)sizeof(b) ? n : (int)sizeof(b)); }
    va_end(ap); close(f);
}

static void stats_dump(void)
{
    const char *p = getenv("OES_CACHECOPY_STATS");
    int f = open(p ? p : "/tmp/oes_cachecopy.stats",
                 O_WRONLY|O_CREAT|O_TRUNC, 0644);
    char b[256]; int n;
    if (f < 0) return;
    n = snprintf(b, sizeof(b),
                 "replaced=%lu touch_keep=%lu copy=%lu touch=%lu skipped=%lu "
                 "black=%lu checked=%d mode=%s\n",
                 st_rep, st_touch_rep, st_copy, st_touch, st_skip,
                 st_black, g_chk_done, g_mode_copy ? "copy" : "touch");
    if (n > 0) write(f, b, n);
    close(f);
}
__attribute__((constructor)) static void cc_init(void) { atexit(stats_dump); }

/* (fd, offset) -> {real, cache} 表；offset 来自 QUERYBUF 的 mem_offset */
#define MAXMAP 256
struct mp { int used; int fd; off_t off; size_t len; void *rp; void *cp; };
static struct mp M[MAXMAP];
static int n_used;

static struct mp *slot_get(int fd, off_t off)
{
    int i, s = -1;
    for (i = 0; i < MAXMAP; i++) {
        if (M[i].used && M[i].fd == fd && M[i].off == off) return &M[i];
        if (!M[i].used && s < 0) s = i;
    }
    if (s < 0) return NULL;
    memset(&M[s], 0, sizeof(M[s]));
    M[s].used = 1; M[s].fd = fd; M[s].off = off;
    n_used++;
    return &M[s];
}
static struct mp *slot_find(int fd, off_t off)
{
    int i;
    for (i = 0; i < MAXMAP; i++)
        if (M[i].used && M[i].fd == fd && M[i].off == off) return &M[i];
    return NULL;
}

/* ── mmap 公共逻辑：真实映射 + 缓存替换 ──
 * 由 mmap / mmap64 两个入口共用；off 统一用 off_t 收口
 * （arm64 上 off_t == 64 位，两种入口语义一致）。 */
static void *cc_mmap_common(void *addr, size_t len, int prot, int flags,
                            int fd, off_t off, int is64)
{
    void *rp, *cp;
    struct mp *e;

    if (is64) {
        if (!r_mmap64) r_mmap64 = dlsym(RTLD_NEXT, "mmap64");
        if (!r_mmap64) { errno = ENOSYS; return MAP_FAILED; }
        rp = r_mmap64(addr, len, prot, flags, fd, (off64_t)off);
    } else {
        if (!r_mmap) r_mmap = dlsym(RTLD_NEXT, "mmap");
        if (!r_mmap) { errno = ENOSYS; return MAP_FAILED; }
        rp = r_mmap(addr, len, prot, flags, fd, off);
    }

    env_init();
    /* ★ v4.8.2：即使 OES_CACHECOPY=0，只要近黑检测开着也要登记真身映射 */
    if (rp == MAP_FAILED || fd < 0 || len < 4096)
        return rp;
    if (!g_on && !g_chk)
        return rp;

    e = slot_find(fd, off);
    if (!e) { st_skip++; return rp; }        /* 不是 capture buffer */

    /* 已登记过：copy 模式返回缓存，touch 模式返回真实映射（幂等） */
    if (e->rp) return e->cp ? e->cp : rp;

    e->rp = rp;
    e->len = len;

    /*
     * ★ v4.7.0：touch 模式**不替换映射**（第三方点名 ④ 的修复）。
     *   旧版在此处照样分配并返回匿名缓存 cp，但 touch 模式的 do_copy
     *   只读 rp、从不 memcpy 进 cp ⇒ 应用读到全零 ⇒ 画面全黑。
     *   touch 的正确语义是"不拷贝、只把页读进 cache"，故必须返回真身。
     * ★ v4.8.2：OES_CACHECOPY=0（仅做取证）时同理，必须返回真身。
     */
    if (!g_mode_copy || !g_on) {
        st_touch_rep++;
        dbg("[mmap%s] capture fd=%d off=%#llx len=%zu -> 真实映射（%s）",
            is64 ? "64" : "", fd, (unsigned long long)off, len,
            g_on ? "touch 模式不替换" : "仅取证不替换");
        return rp;
    }

    cp = r_mmap64 ? r_mmap64(NULL, len, PROT_READ|PROT_WRITE,
                             MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
                  : mmap(NULL, len, PROT_READ|PROT_WRITE,
                         MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (cp == MAP_FAILED) return rp;

    e->cp = cp;
    st_rep++;
    dbg("[mmap%s] capture fd=%d off=%#llx len=%zu -> cache %p (#%lu)",
        is64 ? "64" : "", fd, (unsigned long long)off, len, cp, st_rep);
    return cp;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off)
{
    return cc_mmap_common(addr, len, prot, flags, fd, (off_t)off, 1);
}

/* ★ v4.3.0：mediasrv 实际走 32 位 mmap（nm -D 证据），必须补 hook */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    return cc_mmap_common(addr, len, prot, flags, fd, off, 0);
}

static void do_copy(int fd, struct v4l2_buffer *b)
{
    unsigned i, np = b->length;   /* mplane: length = plane 数 */
    int done = 0;

    if (!V4L2_TYPE_IS_MULTIPLANAR(b->type) || !b->m.planes) {
        struct mp *e = slot_find(fd, (off_t)b->m.offset);
        if (e && e->rp) {
            size_t n = b->bytesused ? b->bytesused : e->len;
            if (n > e->len) n = e->len;
            if (g_mode_copy) {
                if (!e->cp) return;              /* 未替换则无从拷贝 */
                memcpy(e->cp, e->rp, n); st_copy++;
            } else {
                volatile unsigned char *p = e->rp; size_t k;
                for (k = 0; k < n; k += 64) (void)p[k];
                st_touch++;
            }
        }
        return;
    }
    if (np > 8) np = 8;
    for (i = 0; i < np; i++) {
        off_t  o    = (off_t)b->m.planes[i].m.mem_offset;
        size_t want = b->m.planes[i].length;
        struct mp *e = slot_find(fd, o);
        /* ★ v4.7.0：守卫拆开 —— copy 需要 rp+cp，touch 只需 rp */
        if (!e || !e->rp) continue;
        if (!want || want > e->len) want = e->len;
        if (g_mode_copy) {
            if (!e->cp) continue;
            memcpy(e->cp, e->rp, want); st_copy++;
        } else {
            volatile unsigned char *p = e->rp; size_t k;
            for (k = 0; k < want; k += 64) (void)p[k];
            st_touch++;
        }
        done++;
    }
    if (done && (st_copy + st_touch) <= 40)
        dbg("[DQBUF] idx=%u planes=%u copied=%d n=%lu",
            b->index, np, done, st_copy + st_touch);
}

/* ── 首帧取证 / 近黑熔断（★ v4.8.2）──
 * 只看前 8 帧（代价可忽略）；对 Y 平面（plane 0）抽样统计 mean 与 zero_ratio。
 * 原理：10bit 源若被按 8bit NV12 解读，每个 16bit 样点的**低字节恒为 0**
 *       ⇒ zero_ratio ≈ 50% 且 mean 很低；正常暗场的 zero_ratio 极小。
 *
 * ★★ v4.8.2 修正（2026-10-13 实测踩坑）：必须先把**编码器**排除掉。
 *   同一进程里编码器的 capture 端是压缩码流（H264/HEVC/MJPG），它天然
 *   零字节 ~99%、均值 ~1 —— 直接套"近黑"判据必然假警（实测：
 *   `近黑指纹命中 fd=7 idx=3 Y均值=1/255 零字节=99% len=1447936`，
 *   而那次转码的解码其实是跑在 CPU 软解上的，根本没碰硬解器）。
 *   所以按 fd 记住 capture 端 fourcc，压缩格式一律不判。 */

/* V4L2 fourcc（自算，避免依赖设备上可能过旧的 videodev2.h） */
#define OES_FCC(a, b, c, d) \
    ((unsigned int)(a) | ((unsigned int)(b) << 8) | \
     ((unsigned int)(c) << 16) | ((unsigned int)(d) << 24))

static int is_compressed_fmt(unsigned int f)
{
    switch (f) {
    case OES_FCC('H','2','6','4'): case OES_FCC('H','2','6','5'):
    case OES_FCC('H','E','V','C'): case OES_FCC('H','2','6','3'):
    case OES_FCC('H','2','6','1'): case OES_FCC('M','J','P','G'):
    case OES_FCC('J','P','E','G'): case OES_FCC('M','P','G','1'):
    case OES_FCC('M','P','G','2'): case OES_FCC('M','P','G','4'):
    case OES_FCC('V','P','8','0'): case OES_FCC('V','P','9','0'):
    case OES_FCC('X','V','I','D'): case OES_FCC('A','V','C','1'):
    case OES_FCC('S','2','6','4'): case OES_FCC('V','C','1','G'):
    case OES_FCC('d','v','c',' '): case OES_FCC('d','v','h','1'):
        return 1;
    default:
        return 0;
    }
}

/* ★ v4.8.2：按 fd 记住 capture 端的像素格式 fourcc */
#define MAXFDFMT 32
static struct { int fd; unsigned int fourcc; } FMT[MAXFDFMT];
static int n_fmt;

static void fmt_put(int fd, unsigned int fourcc)
{
    int i;
    if (!fourcc || fd < 0)
        return;
    for (i = 0; i < n_fmt; i++)
        if (FMT[i].fd == fd) { FMT[i].fourcc = fourcc; return; }
    if (n_fmt < MAXFDFMT) {
        FMT[n_fmt].fd = fd;
        FMT[n_fmt].fourcc = fourcc;
        n_fmt++;
    }
}

static unsigned int fmt_get(int fd)
{
    int i;
    for (i = 0; i < n_fmt; i++)
        if (FMT[i].fd == fd)
            return FMT[i].fourcc;
    return 0;
}

static void do_check(int fd, struct v4l2_buffer *b)
{
    struct mp *e;
    const unsigned char *p;
    off_t o;
    size_t want, k, step;
    unsigned long long sum = 0, zero = 0, cnt = 0, mean, zr;
    unsigned int f4;

    if (g_chk_done >= 8)
        return;
    if (!b->m.planes)
        return;

    /* ★ 压缩格式（编码器的 capture 端）不判 —— 见函数头注释 */
    f4 = fmt_get(fd);
    if (is_compressed_fmt(f4)) {
        dbg("[CHECK] fd=%d 跳过：capture fourcc=%c%c%c%c 是压缩码流",
            fd, (char)(f4), (char)(f4 >> 8), (char)(f4 >> 16), (char)(f4 >> 24));
        return;
    }

    o    = (off_t)b->m.planes[0].m.mem_offset;
    want = b->m.planes[0].length;
    e = slot_find(fd, o);
    if (!e || !e->rp)
        return;
    if (!want || want > e->len)
        want = e->len;

    p = (const unsigned char *)e->rp;
    step = want / 8192;
    if (step < 1)
        step = 1;
    for (k = 0; k < want; k += step) {
        unsigned char v = p[k];
        sum += v;
        if (!v)
            zero++;
        cnt++;
    }
    if (!cnt)
        return;

    g_chk_done++;
    mean = sum / cnt;
    zr   = zero * 100 / cnt;            /* 百分比 */

    dbg("[CHECK] fd=%d idx=%u fourcc=%c%c%c%c Y mean=%llu zero=%llu%% len=%zu",
        fd, b->index, (char)(f4), (char)(f4 >> 8), (char)(f4 >> 16),
        (char)(f4 >> 24), mean, zr, want);

    if (zr >= 30 && mean < 48) {
        st_black++;
        note_black("[oes-vdec-black] 近黑指纹命中 fd=%d idx=%u fourcc=%c%c%c%c "
                   "Y均值=%llu/255 零字节=%llu%% len=%zu ⇒ "
                   "疑似 10bit 源被按 8bit 解读（硬解坏帧）\n",
                   fd, b->index, (char)(f4), (char)(f4 >> 8), (char)(f4 >> 16),
                   (char)(f4 >> 24), mean, zr, want);
    }

    /* 取证 dump：仅首帧、仅显式开启（默认关，防占满 /tmp） */
    if (g_dump && g_chk_done == 1) {
        char path[96];
        int f;
        snprintf(path, sizeof(path), "/tmp/oes-vdec-dump-fd%d-idx%u-Y.raw",
                 fd, b->index);
        f = open(path, O_WRONLY|O_CREAT|O_TRUNC, 0644);
        if (f >= 0) {
            size_t off2 = 0;
            while (off2 < want) {
                ssize_t w = write(f, p + off2, want - off2);
                if (w <= 0) break;
                off2 += (size_t)w;
            }
            close(f);
            note_black("[oes-vdec-black] 已 dump 首帧 Y 平面 %zu 字节 -> %s\n",
                       want, path);
        }
    }
}

/* ── ioctl 返回值后处理：QUERYBUF 登记 / DQBUF 拷贝 ──
 * 由 ioctl / v4l2_ioctl 两个入口共用。 */
static void cc_ioctl_after(int fd, unsigned long req, void *arg, int ret)
{
    env_init();

    /* ★ v4.8.2：记住 capture 端的像素格式（区分"解码帧"与"编码码流"） */
    if (ret == 0 && arg && (req == VIDIOC_G_FMT || req == VIDIOC_S_FMT)) {
        struct v4l2_format *f = arg;
        if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
            fmt_put(fd, f->fmt.pix_mp.pixelformat);
        else if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE)
            fmt_put(fd, f->fmt.pix.pixelformat);
    }

    if (ret == 0 && arg && req == VIDIOC_QUERYBUF) {
        struct v4l2_buffer *b = arg;
        if (b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            if (V4L2_TYPE_IS_MULTIPLANAR(b->type) && b->m.planes) {
                unsigned k, np = b->length; if (np > 8) np = 8;
                for (k = 0; k < np; k++) {
                    struct mp *e = slot_get(fd, (off_t)b->m.planes[k].m.mem_offset);
                    if (e) e->len = b->m.planes[k].length;
                    dbg("[QUERYBUF] cap fd=%d idx=%u p%u off=%#llx len=%u",
                        fd, b->index, k,
                        (unsigned long long)b->m.planes[k].m.mem_offset,
                        b->m.planes[k].length);
                }
            } else {
                struct mp *e = slot_get(fd, (off_t)b->m.offset);
                if (e) e->len = b->length;
            }
        }
    } else if (ret == 0 && arg && req == VIDIOC_DQBUF &&
               ((struct v4l2_buffer *)arg)->type ==
                   V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        if (g_on)
            do_copy(fd, (struct v4l2_buffer *)arg);
        /* ★ v4.8.2：近黑检测/取证与复制模式解耦，始终可用 */
        if (g_chk || g_dump)
            do_check(fd, (struct v4l2_buffer *)arg);
    }
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap; void *arg; int ret;

    if (!r_ioctl) r_ioctl = dlsym(RTLD_NEXT, "ioctl");
    if (!r_ioctl) { errno = ENOSYS; return -1; }

    va_start(ap, req); arg = va_arg(ap, void *); va_end(ap);
    ret = r_ioctl(fd, req, arg);
    cc_ioctl_after(fd, req, arg, ret);
    return ret;
}

/* ★ v4.3.0：mediasrv 走 libv4l2 的 v4l2_ioctl（nm -D 证据），
 *   必须一并 hook，否则 DQBUF 拷贝永不触发。 */
int v4l2_ioctl(int fd, unsigned long req, void *arg)
{
    int ret;

    if (!r_v4l2_ioctl) r_v4l2_ioctl = dlsym(RTLD_NEXT, "v4l2_ioctl");
    if (!r_v4l2_ioctl) { errno = ENOSYS; return -1; }

    ret = r_v4l2_ioctl(fd, req, arg);
    cc_ioctl_after(fd, req, arg, ret);
    return ret;
}
