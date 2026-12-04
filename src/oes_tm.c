/*
 * oes_tm.c —— OES 自研 NEON HDR10 → SDR 色调映射内核（实现）
 *
 * 算法链路（与标量参考严格一致，实测逐像素零差异）：
 *   Y  : 10bit PQ code --[表 YL]--> 8bit BT.709 code（**limited range**）
 *   UV : 10bit Cb/Cr (PQ 域 NCL)
 *        -> Rp/Gp/Bp (PQ 码域)
 *        -> PQ EOTF (查表 PQL) -> 线性光 R/G/B (BT.2020)
 *        -> 3x3 矩阵 (Q12)    -> 线性光 R/G/B (BT.709)
 *        -> ★ 按 CS 表缩放（tonemap 的亮度压缩必须同步作用于色度）
 *        -> BT.709 Cb/Cr      -> 8bit
 *
 * 表：
 *   YL[1024]   由 ffmpeg 参考链实测烘焙的 hable 传输曲线（含 limited range）
 *   CS[1024]   色度缩放因子 Q12 = L_out_linear / L_in_linear
 *   PQL[2048]  PQ 码 -> 线性光 Q16（带越界余量，容许 rp/bp 溢出索引）
 *
 * ★ v1.3 重要修正（第三方真片源实测反馈驱动）：
 *   1) 传输曲线不再用"按内容峰值归一 + BT.709 OETF"的解析式 —— 它把中间调
 *      压暗约 3 倍（PQ 码 74 仅输出 20，参考链为 63），改用烘焙表。
 *   2) 输出码值改为 **limited range**（16..255 由表直接给出），修掉
 *      "输出 full range 却标注 TV range"被播放器二次压缩的缺陷。
 *   3) 色度按亮度压缩比同步缩放，修掉"亮度降而色度不降"导致的相对饱和暴涨。
 *
 * 编译：gcc -O3 -march=armv8-a+simd -fPIC -c oes_tm.c
 */
#include "oes_tm.h"
#include "oes_tm_curve.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define OES_TM_NEON 1
#endif

/* ------------------------------------------------------------------ 表 */
static uint8_t  g_YL[1024];     /* PQ 10bit -> SDR 8bit（limited range） */
static int32_t  g_CS[1024];     /* PQ 10bit -> 色度缩放因子 Q12 */
static int32_t  g_PQL[2048];    /* PQ 码 -> 线性光 Q16 */
/* --- 8bit（实际链路主力）：8bit 码先线性还原到 10bit 域，再复用上面两表 --- */
static uint8_t  g_YL8[256];     /* 8bit PQ 码 -> SDR 8bit 码（直通输出） */
static uint16_t g_Y810[256];    /* 8bit 码 -> 10bit 码（色度重建用） */
static int32_t  g_CB8[256];     /* 8bit Cb -> (c-512)*1926>>10 */
static int32_t  g_CR8[256];     /* 8bit Cr -> (c-512)*1510>>10 */
static int32_t  g_CS8[256];     /* 8bit PQ 码 -> 色度缩放 Q12 */
static int      g_ready;
static double   g_peak_nits = 1000.0;  /* 内容峰值亮度（nit），归一化基准 */
static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;

/* BT.2020 线性光 -> BT.709 线性光（Q12） */
#define MR0  6801
#define MR1 -2407
#define MR2  -298
#define MG0  -510
#define MG1  4640
#define MG2   -34
#define MB0   -75
#define MB1  -412
#define MB2  4582

static double pq_eotf(double N)
{
    const double m1 = 0.1593017578125, m2 = 78.84375;
    const double c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    double Np, num, den;

    if (N <= 0.0)
        return 0.0;
    Np = pow(N, 1.0 / m2);
    num = Np - c1;
    if (num < 0.0)
        num = 0.0;
    den = c2 - c3 * Np;
    if (den <= 0.0)
        return 0.0;
    return pow(num / den, 1.0 / m1);
}

int oes_tm_init(void)
{
    int i, need = 0;
    double pk;

    if (g_ready)
        return 0;
    pthread_mutex_lock(&g_init_lock);
    if (!g_ready) {
        need = 1;
        pk = g_peak_nits > 100.0 ? g_peak_nits : 1000.0;
        for (i = 0; i < 2048; i++) {
            double N = (double)(i > 1023 ? 1023 : i) / 1023.0;

            g_PQL[i] = (int32_t)(pq_eotf(N) * 65536.0 + 0.5);
        }
        /* ★ v1.3：曲线改用「设备上 ffmpeg 参考链实测烘焙」的 hable 表。
         *
         *   旧解析式（按内容峰值归一 + BT.709 OETF）有两个致命缺陷：
         *   ① Lt = Ld * (100/pk) 这个全局系数把**中间调**一起压了 10 倍
         *      （pk=1000 时），实测 PQ 码 74 只输出 20，参考链是 63；
         *   ② c = V*255 是 full range 值，却被 oes_hdr_fix 标成 TV range，
         *      播放器再按 (Y-16)*255/219 展开 ⇒ 暗部压黑、亮部削顶。
         *
         *   烘焙表（OES_TM_YL）直接给出 limited range 的正确码值，
         *   与参考链逐码一致，运行期零计算成本。pk 仅保留接口兼容。 */
        (void)pk;
        for (i = 0; i < 1024; i++) {
            g_YL[i] = OES_TM_YL[i];
            g_CS[i] = OES_TM_CS[i];
        }

        /* ---- 8bit 表：8bit 码 -> (10bit 域) ----
         * 约定：链路里的 8bit 帧是 10bit 数据的重量化（v10 ≈ v8*1023/255），
         * 因此这里按同一比例还原，保证与 10bit 路径一致。 */
        for (i = 0; i < 256; i++) {
            int s10 = (i * 1023 + 127) / 255;

            g_Y810[i] = (uint16_t)s10;
            g_YL8[i]  = g_YL[s10];
            g_CS8[i]  = g_CS[s10];
            g_CB8[i]  = (((int)s10 - 512) * 1926) >> 10;
            g_CR8[i]  = (((int)s10 - 512) * 1510) >> 10;
        }
    }
    pthread_mutex_unlock(&g_init_lock);
    if (need)
        g_ready = 1;
    return 0;
}

int oes_tm_set_peak(int nits)
{
    if (nits < 100)
        nits = 100;
    if (nits > 10000)
        nits = 10000;
    pthread_mutex_lock(&g_init_lock);
    if ((int)g_peak_nits != nits) {
        g_peak_nits = (double)nits;
        g_ready = 0;                 /* 下次 init 重建表 */
    }
    pthread_mutex_unlock(&g_init_lock);
    return nits;
}

void oes_tm_rebuild(void)
{
    pthread_mutex_lock(&g_init_lock);
    g_ready = 0;
    pthread_mutex_unlock(&g_init_lock);
    oes_tm_init();
}

const char *oes_tm_version(void)
{
    return "oes_tm 1.3 (NEON, hable baked LUT + chroma comp, limited range, 8/10bit in)";
}

/* --------------------------------------------------------------- 基础核 */
static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 处理 8 个色度点：NEON 主体数学。cba/cra 已是 "减 512 并乘系数" 后的值 */
#ifdef OES_TM_NEON
static inline void tm_chroma8_neon(const int32_t *ypa, const int32_t *cba,
                                   const int32_t *cra,
                                   uint8_t *uo, uint8_t *vo, int interleaved)
{
    int32x4_t ypl, yph, cbl, cbh, crl, crh;
    int32x4_t rpl, rph, gpl, gph, bpl, bph;
    int32x4_t Rl, Rh, Gl, Gh, Bl, Bh, r7l, r7h, g7l, g7h, b7l, b7h;
    int32x4_t csl, csh;      /* ★ v1.3 色度缩放（Q12） */
    int32x4_t vlo = vdupq_n_s32(0), vhi = vdupq_n_s32(1023);
    int16x8_t uo8, vo8;
    int k;

    ypl = vld1q_s32(ypa);
    yph = vld1q_s32(ypa + 4);
    cbl = vld1q_s32(cba);
    cbh = vld1q_s32(cba + 4);
    crl = vld1q_s32(cra);
    crh = vld1q_s32(cra + 4);

    /* ★ v1.3：色度缩放因子按亮度（原始 PQ 码）查表。
     *   tonemap 把 RGB 整体按亮度比例压缩，色度必须同步缩小，
     *   否则"亮度降而色度不降" ⇒ 相对饱和度暴涨（真片源实测 sat 偏大 1.8 倍）。 */
    {
        int32_t csb[8];
        int ci;

        for (ci = 0; ci < 8; ci++) {
            int yi = ypa[ci];

            if (yi < 0)
                yi = 0;
            else if (yi > 1023)
                yi = 1023;
            csb[ci] = g_CS[yi];
        }
        csl = vld1q_s32(csb);
        csh = vld1q_s32(csb + 4);
    }

    rpl = vmaxq_s32(vminq_s32(vaddq_s32(ypl, crl), vhi), vlo);
    rph = vmaxq_s32(vminq_s32(vaddq_s32(yph, crh), vhi), vlo);
    bpl = vmaxq_s32(vminq_s32(vaddq_s32(ypl, cbl), vhi), vlo);
    bph = vmaxq_s32(vminq_s32(vaddq_s32(yph, cbh), vhi), vlo);

    /* 先 clamp R/B 再算 G（与标量语义一致） */
    gpl = vshrq_n_s32(vsubq_s32(
            vmulq_s32(vdupq_n_s32(1510), ypl),
            vaddq_s32(vmulq_s32(vdupq_n_s32(397), rpl),
                      vmulq_s32(vdupq_n_s32(90),  bpl))), 10);
    gph = vshrq_n_s32(vsubq_s32(
            vmulq_s32(vdupq_n_s32(1510), yph),
            vaddq_s32(vmulq_s32(vdupq_n_s32(397), rph),
                      vmulq_s32(vdupq_n_s32(90),  bph))), 10);
    gpl = vmaxq_s32(vminq_s32(gpl, vhi), vlo);
    gph = vmaxq_s32(vminq_s32(gph, vhi), vlo);

    /* 标量查 PQ EOTF 表（8 点） */
    {
        int32_t ra[8], ga[8], ba[8];

        vst1q_s32(ra, rpl); vst1q_s32(ra + 4, rph);
        vst1q_s32(ga, gpl); vst1q_s32(ga + 4, gph);
        vst1q_s32(ba, bpl); vst1q_s32(ba + 4, bph);
        for (k = 0; k < 8; k++) {
            ra[k] = g_PQL[ra[k]];
            ga[k] = g_PQL[ga[k]];
            ba[k] = g_PQL[ba[k]];
        }
        Rl = vld1q_s32(ra); Rh = vld1q_s32(ra + 4);
        Gl = vld1q_s32(ga); Gh = vld1q_s32(ga + 4);
        Bl = vld1q_s32(ba); Bh = vld1q_s32(ba + 4);
    }

    /* 线性 2020 -> 线性 709（Q12） */
    r7l = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MR0), Rl),
                                           vmulq_s32(vdupq_n_s32(MR1), Gl)),
                                vmulq_s32(vdupq_n_s32(MR2), Bl)), 12);
    r7h = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MR0), Rh),
                                           vmulq_s32(vdupq_n_s32(MR1), Gh)),
                                vmulq_s32(vdupq_n_s32(MR2), Bh)), 12);
    g7l = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MG0), Rl),
                                           vmulq_s32(vdupq_n_s32(MG1), Gl)),
                                vmulq_s32(vdupq_n_s32(MG2), Bl)), 12);
    g7h = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MG0), Rh),
                                           vmulq_s32(vdupq_n_s32(MG1), Gh)),
                                vmulq_s32(vdupq_n_s32(MG2), Bh)), 12);
    b7l = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MB0), Rl),
                                           vmulq_s32(vdupq_n_s32(MB1), Gl)),
                                vmulq_s32(vdupq_n_s32(MB2), Bl)), 12);
    b7h = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(MB0), Rh),
                                           vmulq_s32(vdupq_n_s32(MB1), Gh)),
                                vmulq_s32(vdupq_n_s32(MB2), Bh)), 12);

    /* BT.709 色差 + 128 偏置 + clamp */
    {
        int32x4_t c128 = vdupq_n_s32(128), c0 = vdupq_n_s32(0), c255 = vdupq_n_s32(255);
        int32x4_t ul, uh, vl, vh;

        ul = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(-1104), r7l),
                                             vmulq_s32(vdupq_n_s32(-2170), g7l)),
                                  vmulq_s32(vdupq_n_s32(3274), b7l)), 17);
        uh = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(-1104), r7h),
                                             vmulq_s32(vdupq_n_s32(-2170), g7h)),
                                  vmulq_s32(vdupq_n_s32(3274), b7h)), 17);
        vl = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(3274), r7l),
                                             vmulq_s32(vdupq_n_s32(-2749), g7l)),
                                  vmulq_s32(vdupq_n_s32(-525), b7l)), 17);
        vh = vshrq_n_s32(vaddq_s32(vaddq_s32(vmulq_s32(vdupq_n_s32(3274), r7h),
                                             vmulq_s32(vdupq_n_s32(-2749), g7h)),
                                  vmulq_s32(vdupq_n_s32(-525), b7h)), 17);

        /* ★ v1.3：色度随亮度压缩比缩放（Q12），再补 128 中心 */
        ul = vaddq_s32(vshrq_n_s32(vmulq_s32(ul, csl), 12), c128);
        uh = vaddq_s32(vshrq_n_s32(vmulq_s32(uh, csh), 12), c128);
        vl = vaddq_s32(vshrq_n_s32(vmulq_s32(vl, csl), 12), c128);
        vh = vaddq_s32(vshrq_n_s32(vmulq_s32(vh, csh), 12), c128);

        ul = vmaxq_s32(vminq_s32(ul, c255), c0);
        uh = vmaxq_s32(vminq_s32(uh, c255), c0);
        vl = vmaxq_s32(vminq_s32(vl, c255), c0);
        vh = vmaxq_s32(vminq_s32(vh, c255), c0);

        uo8 = vcombine_s16(vmovn_s32(ul), vmovn_s32(uh));
        vo8 = vcombine_s16(vmovn_s32(vl), vmovn_s32(vh));
    }

    if (interleaved) {
        uint8_t ub[8], vb[8];

        vst1_u8(ub, vmovn_u16(vreinterpretq_u16_s16(uo8)));
        vst1_u8(vb, vmovn_u16(vreinterpretq_u16_s16(vo8)));
        for (k = 0; k < 8; k++) {
            uo[k * 2]     = ub[k];
            uo[k * 2 + 1] = vb[k];
        }
    } else {
        vst1_u8(uo, vmovn_u16(vreinterpretq_u16_s16(uo8)));
        vst1_u8(vo, vmovn_u16(vreinterpretq_u16_s16(vo8)));
    }
}
#endif /* OES_TM_NEON */

/* 标量版单个色度点（无 NEON 平台 / 余数处理） */
static inline void tm_chroma1_scalar(int yp, int cb, int cr,
                                     uint8_t *uo, uint8_t *vo, int interleaved)
{
    int rp, gp, bp, R, G, B, r7, g7, b7, u8, v8;
    int cs;

    rp = clampi(yp + cr, 0, 1023);
    bp = clampi(yp + cb, 0, 1023);
    gp = clampi((1510 * yp - 397 * rp - 90 * bp) >> 10, 0, 1023);

    R = g_PQL[rp];
    G = g_PQL[gp];
    B = g_PQL[bp];

    r7 = (MR0 * R + MR1 * G + MR2 * B) >> 12;
    g7 = (MG0 * R + MG1 * G + MG2 * B) >> 12;
    b7 = (MB0 * R + MB1 * G + MB2 * B) >> 12;

    /* ★ v1.3：色度随亮度压缩比缩放（与 NEON 路径严格一致） */
    cs = g_CS[clampi(yp, 0, 1023)];
    u8 = clampi(128 + ((((-1104 * r7 - 2170 * g7 + 3274 * b7) >> 17) * cs) >> 12),
                0, 255);
    v8 = clampi(128 + (((( 3274 * r7 - 2749 * g7 -  525 * b7) >> 17) * cs) >> 12),
                0, 255);

    if (interleaved) {
        uo[0] = (uint8_t)u8;
        uo[1] = (uint8_t)v8;
    } else {
        uo[0] = (uint8_t)u8;
        vo[0] = (uint8_t)v8;
    }
}

/* 8 点色度批量提交：NEON 平台走向量核，否则标量回退。
 * 抽成函数是为了让 in8/10bit 两条 gather 路径**各自独立成环**，
 * 不在内层循环里做模式判断（实测模式判断塞内层会让 10bit 路径慢 ~15%）。 */
static inline void tm_chroma8_emit(const int32_t *ypa, const int32_t *cba,
                                   const int32_t *cra,
                                   uint8_t *ou, uint8_t *ov, int interleaved)
{
#ifdef OES_TM_NEON
    tm_chroma8_neon(ypa, cba, cra, ou, ov, interleaved);
#else
    int k;

    for (k = 0; k < 8; k++)
        tm_chroma1_scalar(ypa[k], cba[k], cra[k],
                          interleaved ? (ou + (size_t)k * 2) : (ou + k),
                          interleaved ? NULL : (ov + k),
                          interleaved);
#endif
}

/* --------------------------------------------------------------- 行处理 */
/* 取第 y 行第 x 列的 Y（10bit，16bit 存储） */
static inline int y_at(const uint8_t *yp, int x)
{
    return (int)(*(const uint16_t *)(yp + (size_t)x * 2)) & 1023;
}

/* 输入模式：把公开的 in_fmt 收敛成 5 种取样方式 */
enum {
    IM_10P = 0,   /* yuv420p10le：Y/U/V 三平面，每样本 16bit */
    IM_10I,       /* p010le：Y 16bit；UV 交织 16bit 于同一平面 */
    IM_8P,        /* yuv420p：Y/U/V 三平面，每样本 8bit */
    IM_8I_UV,     /* nv12：Y 8bit；UV 交织 8bit（U 在前） */
    IM_8I_VU      /* nv21：Y 8bit；UV 交织 8bit（V 在前） */
};

static int tm_mode(int in_fmt)
{
    switch (in_fmt) {
    case OES_TM_IN_P010LE:    return IM_10I;
    case OES_TM_IN_NV12_8:    return IM_8I_UV;
    case OES_TM_IN_NV21_8:    return IM_8I_VU;
    case OES_TM_IN_YUV420P_8: return IM_8P;
    case OES_TM_IN_YUV420P10LE:
    default:                  return IM_10P;
    }
}

/*
 * 处理 [y0,y1) 的亮度行（含对应的色度行 [y0/2, y1/2)）。
 * 坐标系与 stride 全部按字节。
 */
static void tm_rows(int in_fmt, int out_fmt,
                    const uint8_t *y, int ys,
                    const uint8_t *u, int us,
                    const uint8_t *v, int vs,
                    int w, int h, int y0, int y1,
                    uint8_t *oy, int oys,
                    uint8_t *ouv, int ouvs)
{
    const int cw = w / 2;
    int i, ry;
    const int mode = tm_mode(in_fmt);
    const int in8  = (mode == IM_8P || mode == IM_8I_UV || mode == IM_8I_VU);
    const int interleaved_out = (out_fmt == OES_TM_OUT_NV12);
    /* 交织输出时：ouv 是 UV 交织平面；平面输出时 ov 紧随 ou 之后 */
    uint8_t *ov_base = interleaved_out ? ouv : (ouv + (size_t)ouvs * (h / 2));

    /* ---- 亮度 ---- */
    for (ry = y0; ry < y1; ry++) {
        const uint8_t *yp_row = y + (size_t)ry * ys;
        uint8_t       *op_row = oy + (size_t)ry * oys;

        if (in8) {
            /* 8bit：单次字节查表即得 SDR 码（最快路径，8bit 加载天然无 gather 问题） */
            for (i = 0; i < w; i++)
                op_row[i] = g_YL8[yp_row[i]];
            continue;
        }

        i = 0;
#ifdef OES_TM_NEON
        /* 每 32 像素一批：标量 gather + NEON 存储 */
        for (; i + 32 <= w; i += 32) {
            uint8_t t[32];
            int k;

            for (k = 0; k < 32; k++) {
                uint16_t s;

                memcpy(&s, yp_row + (size_t)(i + k) * 2, 2);
                t[k] = g_YL[s & 1023];
            }
            vst1q_u8(op_row + i,      vld1q_u8(t));
            vst1q_u8(op_row + i + 16, vld1q_u8(t + 16));
        }
#endif
        for (; i < w; i++) {
            uint16_t s;

            memcpy(&s, yp_row + (size_t)i * 2, 2);
            op_row[i] = g_YL[s & 1023];
        }
    }

    /* ---- 色度 ---- */
    for (ry = y0; ry < y1; ry += 2) {
        const uint8_t *yp_row = y + (size_t)ry * ys;            /* 取偶数行的 Y */
        const size_t   urow   = (size_t)(ry / 2);
        uint8_t       *ou_row = ouv + urow * ouvs;
        uint8_t       *ov_row = ov_base + urow * ouvs;
        const uint8_t *cp_row = u ? (u + urow * us) : NULL;     /* 交织输入的 UV 行基址 */
        const uint8_t *up_row = u ? (u + urow * us) : NULL;     /* 平面输入的 U 行基址 */
        const uint8_t *vp_row = v ? (v + urow * vs) : NULL;
        int ci = 0;

        if (in8) {
            /* ===== 8bit 输入（当前真实链路）===== */
            for (; ci + 8 <= cw; ci += 8) {
                int32_t ypa[8], cba[8], cra[8];
                int k;

                for (k = 0; k < 8; k++) {
                    int cc = ci + k;
                    int uu, vv;

                    ypa[k] = (int)g_Y810[yp_row[(size_t)cc * 2]];
                    if (mode == IM_8I_UV) {
                        uu = cp_row[(size_t)cc * 2];
                        vv = cp_row[(size_t)cc * 2 + 1];
                    } else if (mode == IM_8I_VU) {
                        vv = cp_row[(size_t)cc * 2];
                        uu = cp_row[(size_t)cc * 2 + 1];
                    } else {                     /* IM_8P */
                        uu = up_row[cc];
                        vv = vp_row[cc];
                    }
                    cba[k] = g_CB8[uu];
                    cra[k] = g_CR8[vv];
                }
                tm_chroma8_emit(ypa, cba, cra,
                                interleaved_out ? (ou_row + (size_t)ci * 2)
                                                : (ou_row + ci),
                                interleaved_out ? NULL : (ov_row + ci),
                                interleaved_out);
            }
            for (; ci < cw; ci++) {          /* 余数（cw 非 8 倍数） */
                int cc = ci;
                int uu, vv, yp, cb, cr;

                yp = (int)g_Y810[yp_row[(size_t)cc * 2]];
                if (mode == IM_8I_UV) {
                    uu = cp_row[(size_t)cc * 2];
                    vv = cp_row[(size_t)cc * 2 + 1];
                } else if (mode == IM_8I_VU) {
                    vv = cp_row[(size_t)cc * 2];
                    uu = cp_row[(size_t)cc * 2 + 1];
                } else {
                    uu = up_row[cc];
                    vv = vp_row[cc];
                }
                cb = g_CB8[uu];
                cr = g_CR8[vv];
                tm_chroma1_scalar(yp, cb, cr,
                                  interleaved_out ? (ou_row + (size_t)cc * 2)
                                                  : (ou_row + cc),
                                  interleaved_out ? NULL : (ov_row + cc),
                                  interleaved_out);
            }
            continue;
        }

        /* ===== 10bit 输入 ===== */
        for (; ci + 8 <= cw; ci += 8) {
            int32_t ypa[8], cba[8], cra[8];
            int k;

            for (k = 0; k < 8; k++) {
                int cc = ci + k;
                uint16_t uu, vv;

                ypa[k] = y_at(yp_row, cc * 2);
                if (mode == IM_10I) {
                    /* P010：UV 交织在同一平面，每样本 16bit */
                    memcpy(&uu, u + ((size_t)cc * 2) * 2, 2);
                    memcpy(&vv, u + ((size_t)cc * 2 + 1) * 2, 2);
                } else {
                    memcpy(&uu, u + urow * us + (size_t)cc * 2, 2);
                    memcpy(&vv, v + urow * vs + (size_t)cc * 2, 2);
                }
                cba[k] = (((int)(uu & 1023) - 512) * 1926) >> 10;
                cra[k] = (((int)(vv & 1023) - 512) * 1510) >> 10;
            }
            tm_chroma8_emit(ypa, cba, cra,
                            interleaved_out ? (ou_row + (size_t)ci * 2)
                                            : (ou_row + ci),
                            interleaved_out ? NULL : (ov_row + ci),
                            interleaved_out);
        }
        for (; ci < cw; ci++) {
            int      cc = ci;
            uint16_t uu, vv;
            int      yp, cb, cr;

            yp = y_at(yp_row, cc * 2);
            if (mode == IM_10I) {
                memcpy(&uu, u + ((size_t)cc * 2) * 2, 2);
                memcpy(&vv, u + ((size_t)cc * 2 + 1) * 2, 2);
            } else {
                memcpy(&uu, u + urow * us + (size_t)cc * 2, 2);
                memcpy(&vv, v + urow * vs + (size_t)cc * 2, 2);
            }
            cb = (((int)(uu & 1023) - 512) * 1926) >> 10;
            cr = (((int)(vv & 1023) - 512) * 1510) >> 10;
            tm_chroma1_scalar(yp, cb, cr,
                              interleaved_out ? (ou_row + (size_t)cc * 2)
                                              : (ou_row + cc),
                              interleaved_out ? NULL : (ov_row + cc),
                              interleaved_out);
        }
    }
}

/* --------------------------------------------------------------- 线程池 */
#define OES_TM_MAXT 8
/* 实测（A311D，混合 4xA73+2xA53）：多线程受调度/内存带宽影响，收益不稳定，
 * 单线程 1080p 已达 ~92fps，故默认单线程；多线程接口保留备用。 */
static int             g_nth = 1;
static pthread_mutex_t g_th_lock = PTHREAD_MUTEX_INITIALIZER;

struct tm_job {
    int in_fmt, out_fmt;
    const uint8_t *y, *u, *v;
    int ys, us, vs;
    int w, h, y0, y1;
    uint8_t *oy, *ouv;
    int oys, ouvs;
};

static void *tm_thread(void *arg)
{
    struct tm_job *j = (struct tm_job *)arg;

    tm_rows(j->in_fmt, j->out_fmt,
            j->y, j->ys, j->u, j->us, j->v, j->vs,
            j->w, j->h, j->y0, j->y1,
            j->oy, j->oys, j->ouv, j->ouvs);
    return NULL;
}

int oes_tm_set_threads(int n)
{
    int r;

    pthread_mutex_lock(&g_th_lock);
    if (n < 1) n = 1;
    if (n > OES_TM_MAXT) n = OES_TM_MAXT;
    g_nth = n;
    r = g_nth;
    pthread_mutex_unlock(&g_th_lock);
    return r;
}

void oes_tm_frame(int in_fmt, int out_fmt,
                  const uint8_t *y,  int ys,
                  const uint8_t *u,  int us,
                  const uint8_t *v,  int vs,
                  int w, int h,
                  uint8_t *oy,  int oys,
                  uint8_t *ouv, int ouvs)
{
    if (!g_ready)
        oes_tm_init();
    if (w <= 0 || h <= 0 || !y || !oy || !ouv)
        return;
    tm_rows(in_fmt, out_fmt, y, ys, u, us, v, vs, w, h, 0, h, oy, oys, ouv, ouvs);
}

void oes_tm_frame_mt(int in_fmt, int out_fmt,
                     const uint8_t *y,  int ys,
                     const uint8_t *u,  int us,
                     const uint8_t *v,  int vs,
                     int w, int h,
                     uint8_t *oy,  int oys,
                     uint8_t *ouv, int ouvs)
{
    struct tm_job jobs[OES_TM_MAXT];
    pthread_t tids[OES_TM_MAXT];
    int nth, i, started = 0;
    /* 分片粒度：至少每片 16 行且为偶数（色度行对齐） */
    int slice;

    if (!g_ready)
        oes_tm_init();
    if (w <= 0 || h <= 0 || !y || !oy || !ouv)
        return;

    pthread_mutex_lock(&g_th_lock);
    nth = g_nth;
    pthread_mutex_unlock(&g_th_lock);

    if (nth <= 1 || h < 32) {
        tm_rows(in_fmt, out_fmt, y, ys, u, us, v, vs, w, h, 0, h,
                oy, oys, ouv, ouvs);
        return;
    }
    slice = (h + nth - 1) / nth;
    slice = (slice + 1) & ~1;            /* 偶数 */
    if (slice < 16)
        slice = 16;

    for (i = 0; i < nth; i++) {
        int y0 = i * slice;
        int y1 = y0 + slice;

        if (y0 >= h)
            break;
        if (y1 > h)
            y1 = h;
        jobs[i].in_fmt = in_fmt; jobs[i].out_fmt = out_fmt;
        jobs[i].y = y; jobs[i].u = u; jobs[i].v = v;
        jobs[i].ys = ys; jobs[i].us = us; jobs[i].vs = vs;
        jobs[i].w = w; jobs[i].h = h; jobs[i].y0 = y0; jobs[i].y1 = y1;
        jobs[i].oy = oy; jobs[i].oys = oys;
        jobs[i].ouv = ouv; jobs[i].ouvs = ouvs;
        if (i == 0) {
            tm_thread(&jobs[0]);         /* 主线程也干一片 */
        } else if (pthread_create(&tids[i], NULL, tm_thread, &jobs[i]) == 0) {
            started |= (1 << i);
        } else {
            tm_thread(&jobs[i]);         /* 起不来就本线程干 */
        }
    }
    for (i = 1; i < nth; i++)
        if (started & (1 << i))
            pthread_join(tids[i], NULL);
}
