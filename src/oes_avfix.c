/*
 * oes_avfix.c —— LD_PRELOAD shim（libavcodec 层）：把"硬解不可用"的源改走软解
 *
 * === 目的 ===
 * mediasrv 是单进程直接调 libav* 的，缩略图与影视转码两条链都无条件把解码器
 * 硬解化（avcodec_find_decoder_by_name("hevc_v4l2m2m") → avcodec_open2）。
 * 但 Amlogic aml-vcodec-dec 的 HEVC 硬解在本 BSP 上**只交付 8-bit**，
 * 对 10-bit(Main10) 源会输出错位的内存布局（表现为"接近全黑、偏蓝、
 * 右缘一条花纹"），且不报错、不出帧。mediasrv 自己没有软解回退
 * （media::switch_to_sw_decoder() 是死代码，无任何调用者）。
 *
 * 本 shim 在 avcodec_open2 处拦截，命中以下任一条件即**换成同 codec_id 的
 * 软件解码器**再 open：
 *
 *   (R1) 目标解码器是硬解包装器（默认 *_v4l2m2m / *_rkmpp），
 *        且容器的像素格式位深 > 8（yuv420p10le / p010le …）
 *   (R2) ★ v4.8.2 新增：目标解码器是硬解包装器，且码流本身是
 *        **HEVC Main10**（10-bit）—— 因为实测本驱动会把 10-bit **协商成
 *        8-bit nv21**（AVCodecContext.pix_fmt = yuv420p），R1 的深度检查
 *        会被绕过，必须直接读 extradata/SPS 的 profile 才能识别。
 *
 * === 判定（R2）实现要点 ===
 * avcodec_open2 **返回之前没有任何码流**，唯一可用信息在 AVCodecContext 里。
 * 这里不猜 AVCodecContext 的字段偏移，而是调用公开 API
 *     avcodec_parameters_alloc() / avcodec_parameters_from_context()
 * 把参数**导出**到 AVCodecParameters —— 那是跨大版本稳定的公开结构：
 *     extradata      @ +16
 *     extradata_size @ +24
 *     format         @ +44
 *     profile        @ +64
 * 然后按两种封装解析：
 *   a) hvcC（mp4 / mkv CodecPrivate，ISO/IEC 14496-15）
 *        [0] configurationVersion(=1)
 *        [1] profile_space(2)|tier(1)|profile_idc(5)      Main10 ⇒ 2
 *        [17] bitDepthLumaMinus8(低 3 位)                10bit ⇒ 2
 *   b) Annex-B（start code 分隔，多见于 TS）
 *        扫 NAL 找 SPS(33)，读 profile_tier_level 首字节的 profile_idc
 *
 * 无法判定时**一律按 8-bit 放行**（保守：宁可漏判，不可误伤 8-bit 硬解）。
 *
 * === 为什么不用 ffmpeg 头文件 ===
 * 本机（设备）无 ffmpeg dev 包，全部符号走 dlsym(RTLD_NEXT)。
 *
 * === 开关（环境变量）===
 *   OES_AVFIX=0            整体禁用（默认启用）
 *   OES_AVFIX_DEBUG=1      打印每次判定与切换
 *   OES_AVFIX_DEPTH=8      R1：允许硬解的最大位深（默认 8；>8 就回退软解）
 *   OES_AVFIX_HDR10=0      R2：关闭 "HEVC Main10 强制软解"（默认 1 = 启用）
 *   OES_AVFIX_NAMES        逗号分隔，限定只对这些硬解器生效
 *                          （默认: *_v4l2m2m, *_rkmpp）
 *
 * === 构建 ===
 *   gcc -shared -fPIC -O2 -o oes_avfix.so oes_avfix.c -ldl
 *
 * === 版本 ===
 *   v1.0  2026-10-10  初版：R1（pix_fmt 位深 >8 回退软解）
 *   v1.1  2026-10-13  ★ 4.8.2：
 *     ① 新增 R2（HEVC Main10 extradata/SPS 剖析）—— 修 4K HDR 硬解坏帧；
 *     ② 修 R1 的坑：不再直接读 AVCodecContext 的魔数偏移取 pix_fmt，
 *        改用 avcodec_parameters_from_context() 导出的 AVCodecParameters；
 *     ③ 新增编码器守卫（av_codec_is_encoder）—— 绝不把软解器塞进编码器 open；
 *     ④ 软解器优先按"剥掉 _v4l2m2m 后缀"的裸名查找，更准。
 *     ⑤ ★ 同时修了一个"装了但从没加载"的历史问题：本 .so 从未出现在
 *        mediasrv 的 LD_PRELOAD 里（README 却声明它生效），
 *        4.8.2 起由 mediasrv-vdecfix.conf 正式挂载。
 *     ⑥ ★★ 换 codec 必须解决 libavcodec 62 的"分配时绑定 codec"守卫：
 *        avcodec_alloc_context3(codec) 会把 codec 记进 ctx，avcodec_open2 收到
 *        不同 codec 直接 -EINVAL。**正确做法不是改写 ctx->codec（那会堆损坏），
 *        而是让 ctx 从一开始就不绑 codec** —— 见 avcodec_alloc_context3()。
 *   v1.2  2026-10-13  第二版（本版）：把"改写 ctx->codec"换成"分配不绑
 *        codec 的 ctx"。设备实测依据：
 *          alloc(NULL)+open(hw)=0   alloc(NULL)+open(sw)=0
 *          alloc(sw)+open(hw)=-22   （守卫对称，只有 NULL 放行）
 *          alloc(hw)+改写/置空+open(sw)=SIGABRT（priv_data 尺寸不匹配）
 *     ⑦ 新增诊断开关 OES_AVFIX_LOG=1：拦下 mediasrv 的 av_log_set_callback /
 *        av_log_set_level，把 ffmpeg 原生日志放出来（排障用，默认关）。
 *   v1.3  2026-10-15  v5.2.0：★★ R2 默认关闭（OES_AVFIX_HDR10 默认 0）——
 *        设备实测推翻"Main10 数据错"判定：驱动 Main10 硬解数据完全正确
 *        （Y 53.9 dB / U 54.8 / V 55.6 dB 按 NV21 平面序），当年"近黑偏蓝"
 *        实为 NV21 被按 NV12 误读。放行硬解并通过
 *        oes_vdec_fix_set_main10()（dlsym RTLD_DEFAULT，同进程）通知
 *        vdecfix 把 CAPTURE 改写为 NV21M 修正色彩。OES_AVFIX_HDR10=1
 *        保留为回滚开关（回到 Main10 一律软解的旧行为）。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <stdint.h>

/* ---------- 日志 ---------- */
static int dbg = -1;
static void L(const char *fmt, ...)
{
    va_list ap;
    if (dbg < 0) {
        const char *e = getenv("OES_AVFIX_DEBUG");
        dbg = (e && !strcmp(e, "1")) ? 1 : 0;
    }
    if (!dbg)
        return;
    fputs("[oes-avfix] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ---------- 真实符号 ---------- */
typedef const void *(*fn_find_decoder)(int);
typedef const void *(*fn_find_decoder_by_name)(const char *);
typedef int (*fn_open2)(void *, const void *, void *);
typedef const void *(*fn_desc)(int);
typedef const char *(*fn_pix_name)(int);
typedef int (*fn_is_encoder)(const void *);
/* AVCodecParameters 生命周期（公开 API，跨大版本稳定） */
typedef void *(*fn_par_alloc)(void);
typedef int (*fn_par_from_ctx)(void *, const void *);
typedef void (*fn_par_free)(void **);
/* ★ 4.8.2 第二版：让 ctx 不绑 codec，见下方长注释 */
typedef void *(*fn_alloc_ctx3)(const void *);
typedef void  (*fn_free_ctx)(void **);
typedef void  (*fn_av_free)(void *);
/* ★ v4.9.0：给回退后的软解器设线程数（av_opt_set_int(ctx,"threads",N,0)） */
typedef int   (*fn_opt_int)(void *, const char *, long long, int);
typedef int   (*fn_opt_get_int)(const void *, const char *, int, long long *);

static fn_find_decoder         real_find_decoder;
static fn_find_decoder_by_name real_find_by_name;
static fn_open2                real_open2;
static fn_opt_int              real_opt_int;
static fn_opt_get_int          real_opt_get_int;
static fn_desc                 real_desc;
static fn_pix_name             real_pix_name;
static fn_is_encoder           real_is_encoder;
static fn_par_alloc            real_par_alloc;
static fn_par_from_ctx         real_par_from_ctx;
static fn_par_free             real_par_free;
static fn_alloc_ctx3           real_alloc_ctx3;
static fn_free_ctx             real_free_ctx;
static fn_av_free              real_av_free;

/* ---------- 配置 ---------- */
static int  cfg_on    = -1;
static int  cfg_depth = -1;
static int  cfg_hdr10 = -1;
static int  cfg_trace = -1;
static int  cfg_threads = -1;   /* ★ v4.9.0：软解回退后的解码线程数 */
static char cfg_names[256];

static void load_cfg(void)
{
    const char *e;
    if (cfg_on >= 0)
        return;
    e = getenv("OES_AVFIX");
    cfg_on = (e && !strcmp(e, "0")) ? 0 : 1;
    e = getenv("OES_AVFIX_DEPTH");
    cfg_depth = (e && *e) ? atoi(e) : 8;
    e = getenv("OES_AVFIX_HDR10");
    /* ★★ v5.2.0（2026-10-15）：默认 0 = 放行 Main10 硬解 ★★
     *   设备实测推翻了 v4.8.2 的"Main10 数据错"判定：驱动对 Main10 解码
     *   完全正确（Y 平面 PSNR 53.9 dB；U/V 按 NV21 平面序解读后
     *   54.8/55.6 dB），"近黑/偏蓝/花纹"实为 NV21 数据被按 NV12 误读。
     *   色彩由 vdecfix 在 Main10 时把 capture 改写为 NV21M 修正
     *   （本文件 open2 里通过 oes_vdec_fix_set_main10() 通知）。
     *   置 1 = 回到旧行为（Main10 一律回退软解），作为回滚开关保留。 */
    cfg_hdr10 = (e && *e) ? atoi(e) : 0;
    /* ★★ v4.9.0（2026-10-14）：软解回退后的**解码线程数** ★★
     *   第三方 4.8.2 实测：《钢铁侠3》4K HEVC Main10 被回退到 CPU 软解后
     *   只有 5~8 fps（片源 24 fps）⇒ 播放每 10 秒卡几秒，完全没法看。
     *   4K 10bit 帧级多线程是唯一能显著缓解的手段（帧数越多越接近线性）。
     *   默认 4（A311D = 4×A73 + 2×A53，大核 4 路最划算）。
     *   置 0 = 不干预（沿用 ffmpeg 默认 auto）。
     *   ⚠ 内存：4K p010le 单帧约 24 MB，帧线程数 N 会带来约 N+DPB 帧的驻留，
     *     默认 4 的额外驻留约 200~300 MB（设备 3.7 GB / 余量约 1~2 GB，够用）。 */
    e = getenv("OES_AVFIX_THREADS");
    cfg_threads = (e && *e) ? atoi(e) : 4;
    e = getenv("OES_AVFIX_TRACE");
    cfg_trace = (e && *e) ? atoi(e) : 0;     /* 每次 open2 都打印入参与返回码 */
    e = getenv("OES_AVFIX_NAMES");
    snprintf(cfg_names, sizeof(cfg_names), "%s",
             (e && *e) ? e : "_v4l2m2m,_rkmpp");
    L("loaded on=%d max_depth=%d hdr10=%d threads=%d trace=%d names=%s",
      cfg_on, cfg_depth, cfg_hdr10, cfg_threads, cfg_trace, cfg_names);
}

__attribute__((constructor))
static void oes_avfix_init(void) { load_cfg(); }

/* ---------- ★ 诊断用：放开 ffmpeg 自身的 av_log ----------
 * mediasrv 会调 av_log_set_callback()/av_log_set_level() 把 ffmpeg 的日志
 * 吞掉 —— 于是"为什么 open 失败"永远看不到（只能看到它自己打的一句
 * "avcodec_open2 for video decoder error"，没有原因）。
 *
 * OES_AVFIX_LOG=1 时：① 拒绝安装它的回调（保持默认回调）；
 * ② 把级别强制拉到 DEBUG。仅用于排障，默认关闭。 */
typedef void (*fn_log_set_cb)(void (*cb)(void *, int, const char *, va_list));
typedef void (*fn_log_set_lvl)(int);
static fn_log_set_cb  real_log_set_cb;
static fn_log_set_lvl real_log_set_lvl;
static int cfg_log = -1;

#define AV_LOG_DEBUG_LEVEL 48

static void log_cfg(void)
{
    if (cfg_log < 0) {
        const char *e = getenv("OES_AVFIX_LOG");
        cfg_log = (e && !strcmp(e, "1")) ? 1 : 0;
    }
}

static void force_debug(void)
{
    if (cfg_log != 1)
        return;
    if (!real_log_set_lvl)
        real_log_set_lvl = (fn_log_set_lvl)dlsym(RTLD_NEXT, "av_log_set_level");
    if (real_log_set_lvl)
        real_log_set_lvl(AV_LOG_DEBUG_LEVEL);
}

void av_log_set_callback(void (*cb)(void *, int, const char *, va_list))
{
    log_cfg();
    if (cfg_log == 1) {
        fputs("[oes-avfix] 拦下 mediasrv 的 av_log_set_callback（保持默认回调）\n",
              stderr);
        fflush(stderr);
        return;
    }
    if (!real_log_set_cb)
        real_log_set_cb = (fn_log_set_cb)dlsym(RTLD_NEXT, "av_log_set_callback");
    if (real_log_set_cb)
        real_log_set_cb(cb);
}

void av_log_set_level(int level)
{
    log_cfg();
    if (!real_log_set_lvl)
        real_log_set_lvl = (fn_log_set_lvl)dlsym(RTLD_NEXT, "av_log_set_level");
    if (cfg_log == 1) {
        fputs("[oes-avfix] 拦下 mediasrv 的 av_log_set_level ⇒ 强制 DEBUG\n",
              stderr);
        fflush(stderr);
        if (real_log_set_lvl)
            real_log_set_lvl(AV_LOG_DEBUG_LEVEL);
        return;
    }
    if (real_log_set_lvl)
        real_log_set_lvl(level);
}

/* ---------- 结构体只读访问 ---------- */
#define CODEC_NAME(c)  (*(const char *const *)(c))
#define CODEC_ID(c)    (*(const int *)((const char *)(c) + 20))

/* AVCodecParameters（公开稳定布局；ffmpeg 6.0 起 coded_side_data 插在
 * extradata_size 之后，故 format 落在 +44 —— 与本项目历史实测一致） */
#define PAR_OFF_EXTRADATA   16
#define PAR_OFF_EXTRADATA_S 24
#define PAR_OFF_FORMAT      44
#define PAR_OFF_PROFILE     64

/* AV_CODEC_ID_HEVC = 0xAD = 173 */
#define OES_AV_CODEC_ID_HEVC 173

static int is_hw_wrapper(const char *name)
{
    char buf[256], *p, *save;
    if (!name)
        return 0;
    snprintf(buf, sizeof(buf), "%s", cfg_names);
    for (p = strtok_r(buf, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        /* 去掉前后空白 */
        while (*p == ' ' || *p == '\t') p++;
        char *q = p + strlen(p);
        while (q > p && (q[-1] == ' ' || q[-1] == '\t')) *--q = 0;
        if (!*p)
            continue;
        /* 支持前缀 "*" 通配（默认值即 "*" 形式） */
        if (p[0] == '*') {
            if (strstr(name, p + 1))
                return 1;
        } else if (strstr(name, p)) {
            return 1;
        }
    }
    return 0;
}

/* 由像素格式号判断位深；> 8 视为高比特 */
static int pix_depth_by_id(int pix)
{
    if (pix < 0)
        return 8;
    if (!real_desc)
        real_desc = (fn_desc)dlsym(RTLD_NEXT, "av_pix_fmt_desc_get");
    const char *nm = NULL;
    if (real_desc) {
        const void *d = real_desc(pix);
        if (d)
            nm = *(const char *const *)d;
    }
    if (!nm) {
        if (!real_pix_name)
            real_pix_name = (fn_pix_name)dlsym(RTLD_NEXT, "av_get_pix_fmt_name");
        nm = real_pix_name ? real_pix_name(pix) : NULL;
    }
    if (!nm)
        return 8;
    /* FFmpeg 像素格式名对高比特有稳定标记： p9 / p10 / p12 / p14 / p16
     * 例：yuv420p10le, yuv422p12be, gbrp16le, gray10le, p010le, p012le … */
    static const char *marks[] = { "p9", "p10", "p12", "p14", "p16",
                                   "9le", "9be", "10le", "10be",
                                   "12le", "12be", "14le", "14be",
                                   "16le", "16be", NULL };
    for (int i = 0; marks[i]; i++)
        if (strstr(nm, marks[i]))
            return 10;   /* 只要 >8 即可，返回值仅作粗判 */
    return 8;
}

/* ---------- HEVC 10bit 判定 ---------- */

/* hvcC：ISO/IEC 14496-15 HEVCDecoderConfigurationRecord */
static int hevc_hvcc_is_10bit(const unsigned char *p, int n)
{
    if (n < 23 || p[0] != 1)
        return 0;
    if ((p[1] & 0x1f) == 2)          /* general_profile_idc = 2 ⇒ Main 10 */
        return 1;
    if ((p[17] & 0x07) >= 2)         /* bitDepthLumaMinus8 ≥ 2 ⇒ 10/12/14/16 bit */
        return 1;
    return 0;
}

/* Annex-B：扫 NAL 找 SPS(33)，读 profile_tier_level 的 profile_idc
 *   NAL: 00 00 01 | 2 字节 NAL 头 | 负载
 *   负载[0] = vps_id(4) max_sub_layers_minus1(3) temporal_id_nesting(1)
 *   负载[1] = general_profile_space(2) tier(1) profile_idc(5)  ← 目标 */
static int hevc_annexb_is_10bit(const unsigned char *p, int n)
{
    int i = 0;
    while (i + 5 < n) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            unsigned t = (p[i + 3] >> 1) & 0x3f;
            if (t == 33) {                        /* SPS */
                const unsigned char *s = p + i + 5;
                if (n - (i + 5) >= 2 && (s[1] & 0x1f) == 2)
                    return 1;
                return 0;
            }
            i += 3;
        } else {
            i++;
        }
    }
    return 0;
}

static int hevc_extradata_is_10bit(const unsigned char *p, int n)
{
    if (hevc_hvcc_is_10bit(p, n))
        return 1;
    return hevc_annexb_is_10bit(p, n);
}

/* 把 ctx 参数导出到 AVCodecParameters，判断源是否 10bit(Main10)。
 * 判定不了 ⇒ 返回 0（放行硬解，保守） */
static int src_is_main10(void *ctx)
{
    unsigned char *par;
    int rc, r = 0;

    if (!real_par_alloc)
        real_par_alloc = (fn_par_alloc)dlsym(RTLD_NEXT, "avcodec_parameters_alloc");
    if (!real_par_from_ctx)
        real_par_from_ctx = (fn_par_from_ctx)dlsym(RTLD_NEXT,
                                                   "avcodec_parameters_from_context");
    if (!real_par_free)
        real_par_free = (fn_par_free)dlsym(RTLD_NEXT, "avcodec_parameters_free");
    if (!real_par_alloc || !real_par_from_ctx)
        return 0;

    par = (unsigned char *)real_par_alloc();
    if (!par)
        return 0;

    rc = real_par_from_ctx(par, ctx);
    if (rc >= 0) {
        int profile = *(int *)(par + PAR_OFF_PROFILE);
        int format  = *(int *)(par + PAR_OFF_FORMAT);
        unsigned char *ex = *(unsigned char **)(par + PAR_OFF_EXTRADATA);
        int exn = *(int *)(par + PAR_OFF_EXTRADATA_S);

        if (profile == 2) {
            r = 1;
            L("源参数 profile=%d(Main10) fmt=%d ⇒ 判为 10bit", profile, format);
        } else if (ex && exn > 1 && exn < (1 << 20)) {
            r = hevc_extradata_is_10bit(ex, exn);
            L("extradata %d 字节 profile=%d fmt=%d ⇒ 10bit=%d",
              exn, profile, format, r);
        } else {
            L("无 extradata（profile=%d fmt=%d）⇒ 不判 10bit", profile, format);
        }
    } else {
        L("avcodec_parameters_from_context rc=%d ⇒ 不判 10bit", rc);
    }

    if (real_par_free)
        real_par_free((void **)&par);
    return r;
}

/* 由导出的 AVCodecParameters 取位深（比直接读 AVCodecContext 偏移更稳） */
static int src_pix_depth(void *ctx, int *out_fmt)
{
    unsigned char *par;
    int rc, dep = 8, fmt = -1;

    if (out_fmt)
        *out_fmt = -1;
    if (!real_par_alloc)
        real_par_alloc = (fn_par_alloc)dlsym(RTLD_NEXT, "avcodec_parameters_alloc");
    if (!real_par_from_ctx)
        real_par_from_ctx = (fn_par_from_ctx)dlsym(RTLD_NEXT,
                                                   "avcodec_parameters_from_context");
    if (!real_par_free)
        real_par_free = (fn_par_free)dlsym(RTLD_NEXT, "avcodec_parameters_free");
    if (!real_par_alloc || !real_par_from_ctx)
        return 8;

    par = (unsigned char *)real_par_alloc();
    if (!par)
        return 8;
    rc = real_par_from_ctx(par, ctx);
    if (rc >= 0) {
        fmt = *(int *)(par + PAR_OFF_FORMAT);
        if (fmt >= 0 && fmt < 512)
            dep = pix_depth_by_id(fmt);
        else
            fmt = -1;
    }
    if (real_par_free)
        real_par_free((void **)&par);
    if (out_fmt)
        *out_fmt = fmt;
    return dep;
}

/* ==========================================================================
 * ★★★ 4.8.2 核心机制（第二版）：把"绑定 codec 的上下文"换成"不绑定的上下文"
 * ==========================================================================
 *
 * 【问题】
 * libavcodec 62（ffmpeg 8）新增守卫 —— avcodec_alloc_context3(codec) 会把
 * codec 指针记进 AVCodecContext，avcodec_open2() 收到**不同**的 codec 直接
 * 失败：
 *
 *     [hevc_v4l2m2m] This AVCodecContext was allocated for hevc_v4l2m2m,
 *                    but hevc passed to avcodec_open2()
 *     ⇒ rc = -22 (-EINVAL)
 *
 * 于是"把硬解器换成软解器"这一步永远被挡回来，整个转码任务 -22 失败。
 *
 * 【第一版为什么错，且为什么它必崩】
 * 第一版在 open2 里直接把 avctx->codec 改写成软解器（运行时扫描 +16 槽位）。
 * 设备实测（2026-10-13，最小复现程序）证明这条路**必然堆损坏**：
 *
 *     alloc(hw) + 改写 codec + open(sw)   ⇒  free(): invalid pointer  (SIGABRT)
 *
 * 根因：priv_data 是在 **alloc 时**按 `codec->priv_data_size` +
 * `codec->priv_class` 分配好的。hevc_v4l2m2m 的私有结构很小，软件 hevc 的
 * HEVCContext 大得多；open2 里"复用已有 priv_data" ⇒ 软解器当场写越界。
 * 即使只把 avctx->codec 置 NULL 再 open(sw)，一样崩（实测 SIGABRT）。
 *
 * 【第三版（本版）做法：分配照原样，只把 avctx->codec 解绑；换 codec 时把
 *   priv_data 一并放掉】
 * 设备实测的完整判定表（最小复现程序，ffmpeg 8.1.1-mediasrv）：
 *
 *     alloc(NULL) + open(hw)                     = 0
 *     alloc(NULL) + open(sw)                     = 0
 *     alloc(sw)   + open(hw)                     = -22   （守卫是对称的）
 *     alloc(hw)   + 改写/置空 codec + open(sw)   = SIGABRT（priv_data 越界）
 *     alloc(hw)   + 解绑 + **放掉 priv_data** + open(sw) = 0   ✅ 本版采用
 *     alloc(hw)   + 解绑 + 保留 priv_data + open(sw)     = SIGABRT
 *
 * 于是：
 *   ① hook avcodec_alloc_context3(codec)：分配**完全照原样**
 *      （real_alloc(codec)，priv_data / codec_type / codec_id 全对，mediasrv 在
 *       open 前设的 codec 私有选项也照旧可用），只把 avctx->codec 置 NULL
 *      并记进 ctx→codec 映射表；
 *   ② hook avcodec_open2()：进入时先解绑（守卫静默）；实参为 NULL 时用映射表
 *      补回原 codec；需要回退软解时，**先 av_free(priv_data) 并置 NULL**，
 *      再把软解器传给 open2（priv_data 会按软解器尺寸重建）；返回前把
 *      avctx->codec 重绑成**实际打开的那个** codec，保证 close/free 走对；
 *   ③ hook avcodec_free_context()：清表。
 *
 * 这样硬解（8-bit 内容）与软解（Main10）各走各的 codec，priv_data 尺寸永远
 * 正确，守卫不再触发，close/free 语义也与原版一致。 */
/* 设备实测（ffmpeg 8.1.1-mediasrv / libavcodec 62，最小复现程序打印）：
 *   +0 av_class  +8 log_level_offset  +12 codec_type
 *   +16 avctx->codec   +24 codec_id   +32 priv_data   +40 internal */
#define AVCTX_OFF_CODEC  16
#define AVCTX_OFF_PRIV   32

#define CTX_MAP_MAX 256
static struct { void *ctx; const void *codec; } g_cmap[CTX_MAP_MAX];
static int g_cmap_n;

static void cmap_put(void *ctx, const void *codec)
{
    int i;
    if (!ctx)
        return;
    for (i = 0; i < g_cmap_n; i++)
        if (g_cmap[i].ctx == ctx) { g_cmap[i].codec = codec; return; }
    if (g_cmap_n < CTX_MAP_MAX) {
        g_cmap[g_cmap_n].ctx = ctx;
        g_cmap[g_cmap_n].codec = codec;
        g_cmap_n++;
    } else {                        /* 表满：丢弃最老一条（环形） */
        memmove(&g_cmap[0], &g_cmap[1], sizeof(g_cmap[0]) * (CTX_MAP_MAX - 1));
        g_cmap[CTX_MAP_MAX - 1].ctx = ctx;
        g_cmap[CTX_MAP_MAX - 1].codec = codec;
    }
}

static const void *cmap_get(void *ctx)
{
    int i;
    for (i = 0; i < g_cmap_n; i++)
        if (g_cmap[i].ctx == ctx)
            return g_cmap[i].codec;
    return NULL;
}

static void cmap_del(void *ctx)
{
    int i;
    for (i = 0; i < g_cmap_n; i++)
        if (g_cmap[i].ctx == ctx) {
            g_cmap[i] = g_cmap[--g_cmap_n];
            return;
        }
}

/* ---------- ★ hook：分配时记录 codec ----------
 * ★ v5.2.0（2026-10-15）重大修改：**不再把 avctx->codec 置 NULL**！
 *   旧版在分配后就把 avctx->codec 解绑成 NULL 以静默"分配时绑定"守卫。
 *   但 ffmpeg 8 的新 API avcodec_get_supported_config(avctx, NULL, ...) 在
 *   codec 实参为 NULL 时会回读 avctx->codec 并解引用 codec+184 ——
 *   CLI（fftools）正是这么调的 ⇒ 段错误（libavcodec+0x1cf0cc，
 *   si_addr=0xb8）。mediasrv 不调它所以从未暴露。
 *   新语义：分配时照常绑定（同 codec open 本来就不触发守卫）；
 *   只有 open2 里**真正换解码器**（实参与绑定不同）时才临时解绑。 */
void *avcodec_alloc_context3(const void *codec)
{
    void *ctx;

    if (!real_alloc_ctx3)
        real_alloc_ctx3 = (fn_alloc_ctx3)dlsym(RTLD_NEXT, "avcodec_alloc_context3");
    if (!real_alloc_ctx3)
        return NULL;
    load_cfg();

    ctx = real_alloc_ctx3(codec);
    if (ctx && cfg_on && codec) {
        cmap_put(ctx, codec);
        if (cfg_trace)
            L("alloc_context3(%s) ⇒ ctx=%p（保留绑定，open2 按需解绑）",
              CODEC_NAME(codec), ctx);
    }
    return ctx;
}

/* ---------- ★ hook：释放时清表 ---------- */
void avcodec_free_context(void **pctx)
{
    if (!real_free_ctx)
        real_free_ctx = (fn_free_ctx)dlsym(RTLD_NEXT, "avcodec_free_context");
    if (pctx && *pctx) {
        cmap_del(*pctx);
        if (cfg_trace)
            L("free_context ctx=%p（已从映射表移除）", *pctx);
    }
    if (real_free_ctx)
        real_free_ctx(pctx);
}

/* ---------- 找同 codec_id 的纯软解器 ---------- */
static const void *find_sw_decoder(const char *hw_name, int id)
{
    const void *c = NULL;

    /* ① 优先：剥掉 _v4l2m2m / _rkmpp 后缀按裸名找（hevc_v4l2m2m → hevc） */
    if (hw_name && !real_find_by_name)
        real_find_by_name = (fn_find_decoder_by_name)dlsym(RTLD_NEXT,
                                                           "avcodec_find_decoder_by_name");
    if (hw_name && real_find_by_name) {
        static const char *suf[] = { "_v4l2m2m", "_rkmpp", NULL };
        for (int i = 0; suf[i]; i++) {
            size_t l = strlen(suf[i]), n = strlen(hw_name);
            if (n > l && !strcmp(hw_name + n - l, suf[i])) {
                char base[64];
                size_t cl = n - l;
                if (cl >= sizeof(base))
                    cl = sizeof(base) - 1;
                memcpy(base, hw_name, cl);
                base[cl] = 0;
                c = real_find_by_name(base);
                if (c && !is_hw_wrapper(CODEC_NAME(c)))
                    return c;
                c = NULL;
                break;
            }
        }
    }

    /* ② 兜底：该 codec_id 的默认解码器（非硬解包装器才认） */
    if (!real_find_decoder)
        real_find_decoder = (fn_find_decoder)dlsym(RTLD_NEXT, "avcodec_find_decoder");
    if (real_find_decoder && id != 0) {
        c = real_find_decoder(id);
        if (c && is_hw_wrapper(CODEC_NAME(c)))
            c = NULL;
    }
    return c;
}

/* ---------- 拦截点 ---------- */

/* ★ v5.2.0：通知 vdecfix（同进程 LD_PRELOAD）当前解码器是 Main10 硬解。
 *   vdecfix 据此把 CAPTURE 格式改写为 NV21M（驱动 Main10 的 8-bit 输出
 *   本来就是 NV21 平面序）。vdecfix 不在场时 dlsym 找不到，静默跳过。 */
static int g_notify_last = -1;
static void notify_main10(int v)
{
    void *vf;
    int nv = v ? 1 : 0;

    if (g_notify_last == nv)
        return;
    vf = dlsym(RTLD_DEFAULT, "oes_vdec_fix_set_main10");
    if (vf) {
        ((void (*)(int))vf)(nv);
        g_notify_last = nv;
    }
    /* 找不到 vdecfix 时不缓存（后续或许会加载） */
}

int avcodec_open2(void *ctx, const void *codec, void *opts)
{
    int rc;
    int sw_switched = 0;                /* ★ v4.9.0：本次是否换成了软解器 */
    const void *to_open = codec;

    if (!real_open2)
        real_open2 = (fn_open2)dlsym(RTLD_NEXT, "avcodec_open2");
    load_cfg();
    log_cfg();
    force_debug();

    if (cfg_on && ctx) {
        /* ② 实参为 NULL（想沿用 avctx->codec）时，用映射表里记的原 codec 补上 */
        if (!to_open) {
            const void *rec = cmap_get(ctx);
            if (rec) {
                to_open = rec;
                if (cfg_trace)
                    L("open2 收到 NULL codec ⇒ 用记录的原 codec %s", CODEC_NAME(rec));
            }
        }
        /* ① 解绑判定移到 real_open2 之前（见下方 ①'：须在换解码决策之后） */

        if (to_open) {
            const char *nm = CODEC_NAME(to_open);
            int is_enc;

            if (!real_is_encoder)
                real_is_encoder = (fn_is_encoder)dlsym(RTLD_NEXT,
                                                       "av_codec_is_encoder");
            is_enc = (real_is_encoder && real_is_encoder(to_open)) ? 1 : 0;

            if (cfg_trace)
                L("%s open2 ENTRY ctx=%p codec=%s id=%d", is_enc ? "encoder" : "decoder",
                  ctx, nm ? nm : "(null)", CODEC_ID(to_open));

            /* 编码器守卫：绝不把解码器替换进编码器 open */
            if (!is_enc && is_hw_wrapper(nm)) {
                int id = CODEC_ID(to_open);
                const char *why = NULL;

                /* R2：HEVC Main10 ⇒ 本驱动 H.265 硬解只交付 8-bit，必坏 */
                if (cfg_hdr10 && id == OES_AV_CODEC_ID_HEVC &&
                    src_is_main10(ctx)) {
                    why = "HEVC Main10(10bit)";
                } else {
                    /* R1：容器声明的像素格式位深 > 8
                     * ★ v5.2.0：HEVC Main10 且未开回滚（cfg_hdr10=0）⇒ 放行硬解。
                     *   设备实测（10-15）：驱动 Main10 解码数据完全正确，
                     *   libavcodec 把驱动的 NM21 输出正确映射为 AV_PIX_FMT_NV21，
                     *   硬解帧对软解参考 Y 53.9 / U 54.8 / V 55.5 dB。
                     *   OES_AVFIX_HDR10=1 可整体回滚到旧"一律软解"行为。 */
                    int fmt = -1;
                    int dep = src_pix_depth(ctx, &fmt);
                    if (dep > cfg_depth &&
                        !(cfg_hdr10 == 0 && id == OES_AV_CODEC_ID_HEVC &&
                          src_is_main10(ctx)))
                        why = "pix_fmt 位深 >8";
                    else
                        L("allow hw %s (codec_id=%d fmt=%d depth=%d)",
                          nm, id, fmt, dep);
                }

                /* ★ v5.2.0：放行硬解时，若是 Main10 就通知 vdecfix 改 NV21M；
                 *   非 Main10 则确保通知撤销（同进程后续 8-bit 解码不受污染） */
                if (!why && id == OES_AV_CODEC_ID_HEVC)
                    notify_main10(src_is_main10(ctx));

                if (why) {
                    /* ★ v5.2.0：回退软解时撤销 Main10 通知（避免影响同进程
                     *   后续打开的 8-bit 解码器） */
                    if (cfg_hdr10 && id == OES_AV_CODEC_ID_HEVC)
                        notify_main10(0);
                    const void *sw = find_sw_decoder(nm, id);
                    if (sw) {
                        /* ★★ 关键：priv_data 是按**硬解器**的尺寸/私有类分配的
                         *    （alloc 时就建好了，mediasrv 还会往里设选项）。
                         *    换软解器必须先把它放掉、置 NULL，open2 才会按软解器
                         *    尺寸重建。否则实测当场 free(): invalid pointer。 */
                        void *pd = *(void **)((char *)ctx + AVCTX_OFF_PRIV);
                        if (pd) {
                            if (!real_av_free)
                                real_av_free = (fn_av_free)dlsym(RTLD_NEXT, "av_free");
                            if (real_av_free) {
                                real_av_free(pd);
                                *(void **)((char *)ctx + AVCTX_OFF_PRIV) = NULL;
                            }
                        }
                        L("BLOCK hw %s (codec_id=%d, 原因：%s) -> software %s"
                          "（已释放硬解 priv_data，交 open2 按软解器重建）",
                          nm, id, why, CODEC_NAME(sw));
                        to_open = sw;
                        sw_switched = 1;
                    } else {
                        L("WARN hw %s 需回退软解（%s）但找不到同 id 软解器（id=%d）"
                          "⇒ 放行硬解", nm, why, id);
                    }
                }
            }
        }
    }

    /* ★★ v4.9.0（2026-10-14）：软解回退后设置解码线程数 ★★
     *   实测 4K HEVC Main10 软解仅 5~8 fps（片源 24 fps）⇒ 播放卡死。
     *   帧级多线程可近乎线性摊薄 4K 的解码耗时，必须在 real_open2 **之前** 设置。
     *   ★ 安全策略：**只在当前值 ≤1（真的单线程）时才提升**。若 mediasrv 已经
     *     让 ffmpeg 走 auto（= 逻辑核数 6），我们不去"降低"它 —— 只堵单线程
     *     这个确定性短板，绝不在更优配置上帮倒忙。 */
    if (sw_switched && cfg_threads > 0) {
        long long cur = -1;

        if (!real_opt_get_int)
            real_opt_get_int = (fn_opt_get_int)dlsym(RTLD_NEXT, "av_opt_get_int");
        if (!real_opt_int)
            real_opt_int = (fn_opt_int)dlsym(RTLD_NEXT, "av_opt_set_int");
        if (real_opt_get_int)
            real_opt_get_int(ctx, "threads", 0, &cur);
        if (real_opt_int && (cur <= 1)) {
            real_opt_int(ctx, "threads", (long long)cfg_threads, 0);
            L("软解回退：threads %lld -> %d（OES_AVFIX_THREADS 可调，0=不干预）",
              cur, cfg_threads);
        } else {
            L("软解回退：threads 现值=%lld，≥2 ⇒ 保持不动（避免把 auto 多线程改小）",
              cur);
        }
    }

    /* ①' ★ v5.2.0：解绑判定放在**换解码决策之后**（用最终 to_open 比较）。
     *    绑定与实参一致 ⇒ 不动；不同（要换软解器）⇒ 临时解绑静默守卫。 */
    if (cfg_on && ctx && to_open) {
        const void *cur = *(const void **)((char *)ctx + AVCTX_OFF_CODEC);
        if (cur && cur != to_open) {
            *(const void **)((char *)ctx + AVCTX_OFF_CODEC) = NULL;
            if (cfg_trace)
                L("open2 换解码器 ⇒ 临时解绑 %s", CODEC_NAME(cur));
        }
    }

    rc = real_open2(ctx, to_open, opts);

    /* ③ 重绑：把 avctx->codec 设回**实际打开的那个** codec，
     *    使后续 avcodec_close / avcodec_free_context 能正确调用它的 close()。 */
    if (cfg_on && ctx && to_open)
        *(const void **)((char *)ctx + AVCTX_OFF_CODEC) = to_open;

    if (cfg_trace)
        L("open2 返回 rc=%d（codec=%s）", rc,
          (to_open && CODEC_NAME(to_open)) ? CODEC_NAME(to_open) : "(null)");
    return rc;
}
