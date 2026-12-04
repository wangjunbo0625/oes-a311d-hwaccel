/*
 * oes_lut3d.c —— OES 3D LUT 色调映射引擎（实现）
 *
 * 链路：
 *   YCbCr(BT.2020, PQ, TV, 8bit)
 *     --[BT.2020 NCL 逆矩阵]--> RGB(BT.2020, PQ 值域, Q16)
 *     --[3D LUT 三线性插值]--> RGB(BT.709, SDR, Q16)
 *     --[BT.709 NCL 矩阵]--> YCbCr(BT.709, TV, 8bit)
 *
 * 定点约定：
 *   - 归一化 0..1 用 Q16（0..65536）
 *   - 矩阵系数已折成"每 8bit 码的 Q16 增量"，避免运行时浮点
 *   - 三线性插值全程整数，右移 16 位
 *
 * 编译：gcc -O3 -march=armv8-a+simd -fPIC -shared -o oes_lut3d.so oes_lut3d.c -lm -lpthread
 */
#include "oes_lut3d.h"
#include "oes_lut3d_table.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>

/* ------------------------------------------------------------------ 状态 */
static int       g_n   = 0;                 /* 网格边长 */
static const unsigned short *g_tab = NULL;  /* n^3*3，Q16 */
static unsigned short *g_dyn = NULL;        /* 动态加载的表（需释放） */
static char      g_src[192];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_nth = 1;                 /* 线程数 */

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ------------------------------- 定点常数 ------------------------------- */
/* BT.2020 NCL / TV range（8bit 码 -> Q16 归一化）
 *   Y' = (y-16)/219, Cb' = (cb-128)/224, Cr' = (cr-128)/224
 *   R  = Y' + 2(1-Kr)Cr' = Y' + 1.4746*Cr'
 *   B  = Y' + 2(1-Kb)Cb' = Y' + 1.8814*Cb'
 *   G  = (Y' - Kr*R - Kb*B)/Kg   （Kr=.2627 Kb=.0593 Kg=.6780）
 */
#define C_Y   299         /* 65536/219        = 299.25 */
#define C_CR  431         /* 65536*1.4746/224 = 431.5  */
#define C_CB  551         /* 65536*1.8814/224 = 550.5  */
/* G 的 Q14 系数：1/Kg*16384, Kr/Kg*16384, Kb/Kg*16384 */
#define G_Y   24165
#define G_R   6350
#define G_B   1434

/* BT.709 NCL（Q16 RGB -> 8bit 码）
 *   Y  = 16  + 219*(0.2126R + 0.7152G + 0.0722B)
 *   Cb = 128 + 224*(-0.1146R - 0.3854G + 0.5B)
 *   Cr = 128 + 224*( 0.5R    - 0.4542G - 0.0458B)
 */
#define O_YR  13933
#define O_YG  46875
#define O_YB  4731
#define O_UR  (-7510)
#define O_UG  (-25260)
#define O_UB  32768
#define O_VR  32768
#define O_VG  (-29767)
#define O_VB  (-3002)

/* ------------------------------------------------------------------ 初始化 */
int oes_lut3d_init(void)
{
    if (g_n > 0)
        return 0;
    pthread_mutex_lock(&g_lock);
    if (g_n == 0) {
        g_tab = OES_LUT3D_TAB;
        g_n   = OES_LUT3D_N;
        snprintf(g_src, sizeof(g_src), "builtin %d^3", g_n);
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void oes_lut3d_use_builtin(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_dyn) {
        free(g_dyn);
        g_dyn = NULL;
    }
    g_tab = OES_LUT3D_TAB;
    g_n   = OES_LUT3D_N;
    snprintf(g_src, sizeof(g_src), "builtin %d^3", g_n);
    pthread_mutex_unlock(&g_lock);
}

int oes_lut3d_size(void) { return g_n; }

const char *oes_lut3d_source(void) { return g_src; }

/* ★ v2.6：把当前表交给 GPU 后端复用（同一张 Q16 表，不重复存一份）。 */
const unsigned short *oes_lut3d_table(int *n_out)
{
    const unsigned short *t;

    if (g_n <= 0)
        oes_lut3d_init();
    pthread_mutex_lock(&g_lock);
    t = g_tab;
    if (n_out)
        *n_out = g_n;
    pthread_mutex_unlock(&g_lock);
    return t;
}

const char *oes_lut3d_version(void)
{
    return "oes_lut3d 1.2 (tetrahedral 3D LUT, Q14 int32-safe, 8bit in)";
}

int oes_lut3d_set_threads(int n)
{
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    g_nth = n;
    return g_nth;
}

/* ------------------------------------------------------------------ 读表 */
static unsigned short *load_bin(const char *path, int *n_out, char *desc, size_t dl)
{
    FILE *f = fopen(path, "rb");
    unsigned int n;
    unsigned short *tab;
    size_t cnt;

    if (!f)
        return NULL;
    if (fread(&n, 4, 1, f) != 1 || n < 2 || n > 256) {
        fclose(f);
        return NULL;
    }
    cnt = (size_t)n * n * n * 3;
    tab = malloc(cnt * 2);
    if (!tab) {
        fclose(f);
        return NULL;
    }
    if (fread(tab, 2, cnt, f) != cnt) {
        free(tab);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *n_out = (int)n;
    snprintf(desc, dl, "file %s (%u^3)", path, n);
    return tab;
}

static unsigned short *load_cube(const char *path, int *n_out, char *desc, size_t dl)
{
    FILE *f = fopen(path, "rb");
    char line[256];
    int n = 0, got = 0;
    unsigned short *tab = NULL;
    size_t cnt;

    if (!f)
        return NULL;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "LUT_3D_SIZE", 11) == 0) {
            sscanf(line + 11, "%d", &n);
            break;
        }
    }
    if (n < 2 || n > 256) {
        fclose(f);
        return NULL;
    }
    cnt = (size_t)n * n * n * 3;
    tab = malloc(cnt * 2);
    if (!tab) {
        fclose(f);
        return NULL;
    }
    while (got < (int)cnt && fgets(line, sizeof(line), f)) {
        float r, g, b;

        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == 0)
            continue;
        if (sscanf(line, "%f %f %f", &r, &g, &b) != 3)
            continue;
        tab[got++] = (unsigned short)clampi((int)(r * 65535.0f + 0.5f), 0, 65535);
        if (got >= (int)cnt) break;
        if (got + 2 <= (int)cnt) {
            tab[got++] = (unsigned short)clampi((int)(g * 65535.0f + 0.5f), 0, 65535);
            tab[got++] = (unsigned short)clampi((int)(b * 65535.0f + 0.5f), 0, 65535);
        }
    }
    fclose(f);
    if (got != (int)cnt) {
        free(tab);
        return NULL;
    }
    *n_out = n;
    snprintf(desc, dl, "file %s (%d^3 cube)", path, n);
    return tab;
}

/* 校验外部表：相邻节点差必须 < 32768，否则 Q14 定点插值会溢出。
 * 四面体插值用到的三段落差都是"单步差"，故只需查 3 个轴向的单步差。 */
static int tab_is_safe(const unsigned short *t, int n)
{
    int r, g, b, c;

    for (b = 0; b < n; b++)
        for (g = 0; g < n; g++)
            for (r = 0; r < n; r++) {
                const unsigned short *p = t + (((size_t)b * n + g) * n + r) * 3;
                for (c = 0; c < 3; c++) {
                    if (r + 1 < n && abs((int)p[3 + c] - (int)p[c]) >= 32768)
                        return 0;
                    if (g + 1 < n && abs((int)p[n * 3 + c] - (int)p[c]) >= 32768)
                        return 0;
                    if (b + 1 < n && abs((int)p[(size_t)n * n * 3 + c] - (int)p[c]) >= 32768)
                        return 0;
                }
            }
    return 1;
}

int oes_lut3d_load(const char *path)
{
    int n = 0;
    char desc[192];
    unsigned short *tab = NULL;
    const char *dot;

    if (!path || !path[0])
        return -1;
    dot = strrchr(path, '.');
    if (dot && strcmp(dot, ".cube") == 0)
        tab = load_cube(path, &n, desc, sizeof(desc));
    else
        tab = load_bin(path, &n, desc, sizeof(desc));
    if (!tab)
        return -1;
    if (!tab_is_safe(tab, n)) {          /* 落差过大 ⇒ 拒绝，保留原表 */
        free(tab);
        return -1;
    }

    pthread_mutex_lock(&g_lock);
    if (g_dyn)
        free(g_dyn);
    g_dyn = tab;
    g_tab = tab;
    g_n   = n;
    snprintf(g_src, sizeof(g_src), "%s", desc);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* --------------------------------------------------------------- 单像素核 */
/* 四面体插值（tetrahedral）——3D LUT 的行业标准做法：
 *   只用 4 个角点、9 次乘法（三线性要 8 角点 / 21 次乘法），
 *   且对平滑 LUT 的精度反而更好（无三线性的"色块对角伪影"）。
 *
 * 权重用 Q14（0..16384）：|相邻节点差| · 权重 ≤ 65535·16384 = 1.07e9 < INT32_MAX，
 * 全程 int32 无溢出（外部 .cube 加载时会校验相邻节点差 < 32768）。
 */
static inline void lut3d_sample(int Rq, int Gq, int Bq, int *out)
{
    const int n = g_n, m = n - 1;
    const unsigned short *tab = g_tab;
    int xr, xg, xb, fr, fg, fb, t;
    const unsigned short *q[8];
    const unsigned short *c1, *c2;
    int c, w1, w2, w3;

    t = (Rq * m) >> 16;
    if (t >= m) { xr = m - 1; fr = 16384; }
    else        { xr = t; fr = (Rq * m - (xr << 16)) >> 2; }
    t = (Gq * m) >> 16;
    if (t >= m) { xg = m - 1; fg = 16384; }
    else        { xg = t; fg = (Gq * m - (xg << 16)) >> 2; }
    t = (Bq * m) >> 16;
    if (t >= m) { xb = m - 1; fb = 16384; }
    else        { xb = t; fb = (Bq * m - (xb << 16)) >> 2; }

    {
        const int r0 = xr, r1 = xr + 1;
        const int g0 = xg, g1 = xg + 1;
        const int b0 = xb, b1 = xb + 1;
        size_t base;

        base = ((size_t)b0 * n + g0) * n;
        q[0] = tab + (base + r0) * 3;           /* (0,0,0) 原点 */
        q[1] = tab + (base + r1) * 3;           /* (1,0,0) */
        base = ((size_t)b0 * n + g1) * n;
        q[2] = tab + (base + r0) * 3;           /* (0,1,0) */
        q[3] = tab + (base + r1) * 3;           /* (1,1,0) */
        base = ((size_t)b1 * n + g0) * n;
        q[4] = tab + (base + r0) * 3;           /* (0,0,1) */
        q[5] = tab + (base + r1) * 3;           /* (1,0,1) */
        base = ((size_t)b1 * n + g1) * n;
        q[6] = tab + (base + r0) * 3;           /* (0,1,1) */
        q[7] = tab + (base + r1) * 3;           /* (1,1,1) */
    }

    /* 按 fr/fg/fb 的排序选定 4 个角点：out = q0 + w1*(c1-q0) + w2*(c2-c1) + w3*(q7-c2) */
    if (fr > fg) {
        if (fg > fb)      { c1 = q[1]; c2 = q[3]; w1 = fr; w2 = fg; w3 = fb; } /* r>g>b */
        else if (fr > fb) { c1 = q[1]; c2 = q[5]; w1 = fr; w2 = fb; w3 = fg; } /* r>b>g */
        else              { c1 = q[4]; c2 = q[5]; w1 = fb; w2 = fr; w3 = fg; } /* b>r>g */
    } else {
        if (fb > fg)      { c1 = q[4]; c2 = q[6]; w1 = fb; w2 = fg; w3 = fr; } /* b>g>r */
        else if (fb > fr) { c1 = q[2]; c2 = q[6]; w1 = fg; w2 = fb; w3 = fr; } /* g>b>r */
        else              { c1 = q[2]; c2 = q[3]; w1 = fg; w2 = fr; w3 = fb; } /* g>r>b */
    }

    for (c = 0; c < 3; c++) {
        out[c] = q[0][c] + (((c1[c] - q[0][c]) * w1 + 8192) >> 14)
                         + (((c2[c] - c1[c]) * w2 + 8192) >> 14)
                         + (((q[7][c] - c2[c]) * w3 + 8192) >> 14);
    }
}

/* 一个像素：8bit Y/Cb/Cr -> 8bit Y/Cb/Cr */
static inline void lut3d_px(int y8, int cb8, int cr8,
                            int *oY, int *oCb, int *oCr)
{
    int Ypq, Rq, Gq, Bq, rgba[3];
    int Yn, Cbn, Crn;

    /* 1) YCbCr(2020,PQ,TV) -> RGB(2020,PQ) Q16 */
    Ypq = (y8 - 16) * C_Y;
    Rq  = Ypq + (cr8 - 128) * C_CR;
    Bq  = Ypq + (cb8 - 128) * C_CB;
    Gq  = (G_Y * Ypq - G_R * Rq - G_B * Bq) >> 14;
    Rq = clampi(Rq, 0, 65536);
    Gq = clampi(Gq, 0, 65536);
    Bq = clampi(Bq, 0, 65536);

    /* 2) 3D LUT */
    lut3d_sample(Rq, Gq, Bq, rgba);

    /* 3) RGB(709,SDR) Q16 -> YCbCr(709,TV,8bit)
     *
     * ★★ 必须用 64 位中间量（4.6.0 修复的致命 bug）★★
     *   Y 的三个系数和 = 13933+46875+4731 = 65539 ≈ 2^16，因此
     *       Σ coeff·RGB ≈ 2^16 · RGB
     *   在 32 位下只要 RGB > 32767（即 SDR 亮度超过 ~50%）就会越过 INT32_MAX，
     *   回绕成负数 ⇒ Y 被钳到 0 ⇒ 画面中高亮整片变黑，而 Cb/Cr（系数和 ≈ −1，
     *   不溢出）完全正常 —— 这正是"色度对、亮度全黑"反常现象的根因。
     */
    {
        int64_t s;

        s   = ((int64_t)O_YR * rgba[0] + (int64_t)O_YG * rgba[1]
             + (int64_t)O_YB * rgba[2]) >> 16;
        Yn  = (int)s;
        s   = ((int64_t)O_UR * rgba[0] + (int64_t)O_UG * rgba[1]
             + (int64_t)O_UB * rgba[2]) >> 16;
        Cbn = (int)s;
        s   = ((int64_t)O_VR * rgba[0] + (int64_t)O_VG * rgba[1]
             + (int64_t)O_VB * rgba[2]) >> 16;
        Crn = (int)s;
    }

    *oY  = clampi(16 + ((219 * Yn) >> 16), 0, 255);
    *oCb = clampi(128 + ((224 * Cbn) >> 16), 0, 255);
    *oCr = clampi(128 + ((224 * Crn) >> 16), 0, 255);
}

/* ------------------------------------------------------------------ 行处理 */
static void lut3d_rows(int in_fmt, int out_fmt,
                       const uint8_t *y,  int ys,
                       const uint8_t *u,  int us,
                       const uint8_t *v,  int vs,
                       int w, int h, int y0, int y1,
                       uint8_t *oy,  int oys,
                       uint8_t *ouv, int ouvs)
{
    const int interleaved_in  = (in_fmt == OES_TM_IN_NV12_8 || in_fmt == OES_TM_IN_NV21_8);
    const int vu_order        = (in_fmt == OES_TM_IN_NV21_8);
    const int interleaved_out = (out_fmt == OES_TM_OUT_NV12);
    uint8_t  *ov_plane        = interleaved_out ? NULL : (ouv + (size_t)ouvs * (h / 2));
    int ry;

    for (ry = y0; ry < y1; ry += 2) {
        const int      has1  = (ry + 1 < h);
        const uint8_t *yp0   = y  + (size_t)ry * ys;
        const uint8_t *yp1   = has1 ? (y + (size_t)(ry + 1) * ys) : yp0;
        uint8_t       *op0   = oy + (size_t)ry * oys;
        uint8_t       *op1   = has1 ? (oy + (size_t)(ry + 1) * oys) : NULL;
        const size_t   crow  = (size_t)(ry / 2);
        const uint8_t *cp    = interleaved_in ? (u + crow * us) : NULL;
        const uint8_t *up    = interleaved_in ? NULL : (u + crow * us);
        const uint8_t *vp    = interleaved_in ? NULL : (v + crow * vs);
        uint8_t       *our   = ouv + crow * ouvs;
        uint8_t       *ovr   = interleaved_out ? NULL : (ov_plane + crow * ouvs);
        int cx;

        for (cx = 0; cx < w; cx += 2) {
            int cb8, cr8;
            int oY, oCb, oCr, sCb = 0, sCr = 0;

            if (interleaved_in) {
                if (vu_order) { cr8 = cp[cx]; cb8 = cp[cx + 1]; }
                else          { cb8 = cp[cx]; cr8 = cp[cx + 1]; }
            } else {
                cb8 = up[cx >> 1];
                cr8 = vp[cx >> 1];
            }

            /* 2x2 亮度像素：逐个查表，色度累加后做 420 下采样 */
            lut3d_px(yp0[cx], cb8, cr8, &oY, &oCb, &oCr);
            op0[cx] = (uint8_t)oY;
            sCb += oCb; sCr += oCr;

            lut3d_px(yp0[cx + 1], cb8, cr8, &oY, &oCb, &oCr);
            op0[cx + 1] = (uint8_t)oY;
            sCb += oCb; sCr += oCr;

            if (has1) {
                lut3d_px(yp1[cx], cb8, cr8, &oY, &oCb, &oCr);
                op1[cx] = (uint8_t)oY;
                sCb += oCb; sCr += oCr;

                lut3d_px(yp1[cx + 1], cb8, cr8, &oY, &oCb, &oCr);
                op1[cx + 1] = (uint8_t)oY;
                sCb += oCb; sCr += oCr;

                oCb = (sCb + 2) >> 2;
                oCr = (sCr + 2) >> 2;
            } else {
                oCb = (sCb + 1) >> 1;       /* 末行只有一行像素 */
                oCr = (sCr + 1) >> 1;
            }

            /* 输出色度 */
            if (interleaved_out) {
                our[cx]     = (uint8_t)oCb;
                our[cx + 1] = (uint8_t)oCr;
            } else {
                our[cx >> 1] = (uint8_t)oCb;
                ovr[cx >> 1] = (uint8_t)oCr;
            }
        }
    }
}

/* ------------------------------------------------------------------ 多线程 */
typedef struct {
    int in_fmt, out_fmt, w, h, y0, y1, ys, us, vs, oys, ouvs;
    const uint8_t *y, *u, *v;
    uint8_t *oy, *ouv;
} rowjob_t;

static void *row_worker(void *arg)
{
    rowjob_t *j = (rowjob_t *)arg;

    lut3d_rows(j->in_fmt, j->out_fmt, j->y, j->ys, j->u, j->us, j->v, j->vs,
               j->w, j->h, j->y0, j->y1, j->oy, j->oys, j->ouv, j->ouvs);
    return NULL;
}

void oes_lut3d_frame_mt(int in_fmt, int out_fmt,
                        const uint8_t *y,  int ys,
                        const uint8_t *u,  int us,
                        const uint8_t *v,  int vs,
                        int w, int h,
                        uint8_t *oy,  int oys,
                        uint8_t *ouv, int ouvs)
{
    int nth = g_nth;
    pthread_t th[8];
    rowjob_t jobs[8];
    int i, made = 0;
    int band, y0;

    if (nth > 8) nth = 8;
    if (nth <= 1 || h < 16 * nth) {
        lut3d_rows(in_fmt, out_fmt, y, ys, u, us, v, vs, w, h, 0, h, oy, oys, ouv, ouvs);
        return;
    }
    band = ((h / nth) + 1) & ~1;            /* 每片行数，取偶数 */

    for (i = 0; i < nth; i++) {
        y0 = i * band;
        if (y0 >= h)
            break;
        jobs[i].in_fmt = in_fmt; jobs[i].out_fmt = out_fmt;
        jobs[i].w = w; jobs[i].h = h;
        jobs[i].y0 = y0;
        jobs[i].y1 = (y0 + band > h) ? h : (y0 + band);
        jobs[i].y = y; jobs[i].u = u; jobs[i].v = v;
        jobs[i].ys = ys; jobs[i].us = us; jobs[i].vs = vs;
        jobs[i].oy = oy; jobs[i].oys = oys;
        jobs[i].ouv = ouv; jobs[i].ouvs = ouvs;
        if (pthread_create(&th[i], NULL, row_worker, &jobs[i]) != 0) {
            /* 创建失败则本片由主线程做 */
            row_worker(&jobs[i]);
            continue;
        }
        made++;
    }
    for (i = 0; i < nth && i < made; i++)
        pthread_join(th[i], NULL);
}

void oes_lut3d_frame(int in_fmt, int out_fmt,
                     const uint8_t *y,  int ys,
                     const uint8_t *u,  int us,
                     const uint8_t *v,  int vs,
                     int w, int h,
                     uint8_t *oy,  int oys,
                     uint8_t *ouv, int ouvs)
{
    if (g_n <= 0)
        oes_lut3d_init();
    lut3d_rows(in_fmt, out_fmt, y, ys, u, us, v, vs, w, h, 0, h, oy, oys, ouv, ouvs);
}
