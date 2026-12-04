/*
 * oes_lut3d_gpu.c —— OES 3D LUT 色调映射的 GPU（GLES 3.1 compute）后端
 *
 * 与 CPU 版（oes_lut3d.c）的关系：
 *   数学**逐项相同**（BT.2020 NCL 逆矩阵 → 3D LUT → BT.709 NCL），
 *   差别只有 LUT 插值方式：
 *     CPU   ：Q16 整数表 + 手工四面体插值（逐位可复现，但每像素 24 次随机访存）
 *     GPU   ：同一张表降采样后装进 RGBA16F 3D 纹理 + **硬件三线性**
 *   实测（A311D / Mali-G52 / panfrost，1080p 逐帧语义 = 上传+计算+同步+回读）：
 *     CPU 单线程 156 ms/帧、双线程 ~77 ms/帧  →  GPU **9.0 ms/帧**（17^3 纹理 LUT）。
 *   ★ 前提是把 devfreq 的 min_freq 钉到 800MHz：逐帧语义下 simple_ondemand
 *     永远停在 125MHz（实测 22.1 ms/帧）；本文件在 GPU 就绪后自动钉、
 *     图释放时恢复（oes_lut3d_gpu_idle），不留给用户手工维护。
 *   注意：「160 fps」那类数字是**流水线吞吐**（多帧连续排入、共用一次同步），
 *     逐帧管线里真正要看的是延迟，两者在这颗 GPU 上差 4~6 倍，本文件按延迟优化。
 *
 * 本文件是从 oes_gpu_compute.c（v5.0.2 已真机验证的 GL 核心）移植而来，
 * 刻意保持**自包含**（不与被验证过的工具共享编译单元），避免互相牵连。
 *
 * 安全设计（这是要注入 mediasrv 长期驻留进程的代码）：
 *   - 绝不用 exit()，任何失败都返回非 0 让调用方回退 CPU；
 *   - 连续失败 4 次后永久禁用（避免反复尝试拖慢转码、刷日志）；
 *   - 全局互斥 + 每帧 makeCurrent/release，天然线程安全；
 *   - 环境变量 OES_HDR_GPU=0 可一键关闭。
 */
#define _GNU_SOURCE
#include "oes_lut3d_gpu.h"
#include "oes_lut3d.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>        /* v5.3 零拷贝：close() dma-buf fd */
#include <fcntl.h>         /* v5.3：F_DUPFD 把 dma-buf fd 抬到 3 以上 */

/* ======================================================================== */
/*                    最小 EGL / GLES 声明（dlopen 用）                      */
/* ======================================================================== */
typedef void *EDisp, *ECtx, *EConf, *ESurf, *EDev;
typedef unsigned int Eenum;
typedef int Eint;
typedef unsigned int Ebool;

#define EGL_DEFAULT_DISPLAY           ((void *)0)
#define EGL_NO_CONTEXT                ((void *)0)
#define EGL_NO_SURFACE                ((void *)0)
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DDu
#define EGL_PLATFORM_DEVICE_EXT       0x313Fu
#define EGL_OPENGL_ES_API             0x30A0u
#define EGL_OPENGL_ES3_BIT            0x00000040
#define EGL_CONTEXT_CLIENT_VERSION    0x3098u
#define EGL_RENDERABLE_TYPE           0x3040u
#define EGL_SURFACE_TYPE              0x3033u
#define EGL_NONE                      0x3038u

#define GL_VENDOR     0x1F00
#define GL_RENDERER   0x1F01
#define GL_VERSION    0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_COMPUTE_SHADER                0x91B9
#define GL_SHADER_STORAGE_BUFFER         0x90D2
#define GL_COPY_READ_BUFFER              0x8F36
#define GL_STREAM_DRAW                   0x88E0
#define GL_STATIC_DRAW                   0x88E4
#define GL_DYNAMIC_READ                  0x88E9
#define GL_MAP_READ_BIT                  0x0001
#define GL_MAP_UNSYNCHRONIZED_BIT        0x0020
#define GL_SHADER_STORAGE_BARRIER_BIT    0x2000
#define GL_COMPILE_STATUS                0x8B81
#define GL_LINK_STATUS                   0x8B82
#define GL_INFO_LOG_LENGTH               0x8B84

#define GL_TEXTURE_3D          0x806F
#define GL_TEXTURE0            0x84C0
#define GL_RGBA                0x1908
#define GL_RGBA16F             0x881A
#define GL_HALF_FLOAT          0x140B
#define GL_TEXTURE_MIN_FILTER  0x2801
#define GL_TEXTURE_MAG_FILTER  0x2800
#define GL_TEXTURE_WRAP_S      0x2802
#define GL_TEXTURE_WRAP_T      0x2803
#define GL_TEXTURE_WRAP_R      0x8072
#define GL_TEXTURE_BASE_LEVEL  0x813C
#define GL_TEXTURE_MAX_LEVEL   0x813D
#define GL_LINEAR              0x2601
#define GL_CLAMP_TO_EDGE       0x812F

/* ---- v5.3 零拷贝：输出纹理 + EGL dma-buf 导出 ---- */
#define GL_TEXTURE_2D          0x0DE1
#define GL_RGBA8               0x8058
#define GL_UNSIGNED_BYTE       0x1401
#define GL_NEAREST             0x2600
#define GL_TEXTURE_IMAGE_BARRIER_BIT 0x00000008
#define GL_SHADER_IMAGE_ACCESS_BARRIER_BIT_EXT 0x00000020
#define GL_WRITE_ONLY              0x88B9
#define EGL_GL_TEXTURE_2D_KHR  0x30B1
#define EGL_GL_TEXTURE_LEVEL_KHR 0x30BC
#define EGL_IMAGE_PRESERVED_KHR  0x30D2

typedef void *(*PFN_CreateImageKHR)(EDisp, void *, unsigned int, void *, const int *);
typedef Ebool (*PFN_ExportDMABUF)(EDisp, void *, int *, int *, int *);

typedef Ebool (*PFN_Initialize)(EDisp, Eint *, Eint *);
typedef Ebool (*PFN_BindAPI)(Eenum);
typedef Ebool (*PFN_ChooseConfig)(EDisp, const Eint *, EConf *, Eint, Eint *);
typedef ECtx  (*PFN_CreateContext)(EDisp, EConf, ECtx, const Eint *);
typedef Ebool (*PFN_MakeCurrent)(EDisp, ESurf, ESurf, ECtx);
typedef void *(*PFN_GetProcAddress)(const char *);
typedef EDisp (*PFN_getPlatformDisplayEXT)(Eenum, void *, const Eint *);
typedef Ebool (*PFN_QueryDevicesEXT)(Eint, EDev *, Eint *);
typedef const char *(*PFN_QueryDeviceStringEXT)(EDev, Eint);

static void *g_egl, *g_gles;
static PFN_GetProcAddress g_gpa;

static void *gp(const char *n)
{
    void *p = g_gpa ? g_gpa(n) : NULL;

    if (!p && g_gles) p = dlsym(g_gles, n);
    if (!p && g_egl)  p = dlsym(g_egl, n);
    return p;
}

/* GLES 入口 */
static const char *(*glGetString)(unsigned int);
static unsigned int (*glGetError)(void);
static unsigned int (*glCreateShader)(unsigned int);
static void (*glShaderSource)(unsigned int, int, const char *const *, const int *);
static void (*glCompileShader)(unsigned int);
static void (*glGetShaderiv)(unsigned int, unsigned int, int *);
static void (*glGetShaderInfoLog)(unsigned int, int, int *, char *);
static unsigned int (*glCreateProgram)(void);
static void (*glAttachShader)(unsigned int, unsigned int);
static void (*glLinkProgram)(unsigned int);
static void (*glGetProgramiv)(unsigned int, unsigned int, int *);
static void (*glGetProgramInfoLog)(unsigned int, int, int *, char *);
static void (*glUseProgram)(unsigned int);
static int  (*glGetUniformLocation)(unsigned int, const char *);
static void (*glUniform1i)(int, int);
static void (*glUniform1f)(int, float);
static void (*glGenBuffers)(int, unsigned int *);
static void (*glBindBuffer)(unsigned int, unsigned int);
static void (*glBufferData)(unsigned int, long, const void *, unsigned int);
static void (*glBufferSubData)(unsigned int, long, long, const void *);
static void (*glBindBufferBase)(unsigned int, unsigned int, unsigned int);
static void (*glDispatchCompute)(unsigned int, unsigned int, unsigned int);
static void (*glMemoryBarrier)(unsigned int);
static void (*glFinish)(void);
static void *(*glMapBufferRange)(unsigned int, long, long, unsigned int);
static unsigned char (*glUnmapBuffer)(unsigned int);
static void (*glGenTextures)(int, unsigned int *);
static void (*glBindTexture)(unsigned int, unsigned int);
static void (*glTexImage3D)(unsigned int, int, int, int, int, int, int, unsigned int, unsigned int, const void *);
static void (*glTexParameteri)(unsigned int, unsigned int, int);
static void (*glActiveTexture)(unsigned int);
/* v5.3 零拷贝 */
static void (*glTexImage2D)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *);
static void (*glBindImageTexture)(unsigned int, unsigned int, int, unsigned char, int, unsigned int, unsigned int);
/* ★ v5.3.1：zc 纹理必须用 immutable storage（glTexStorage2D）建，
 *   否则 glBindImageTexture 恒返回 GL_INVALID_OPERATION(0x502)：
 *   image unit 实际没绑上 ⇒ dispatch 时 panfrost 解引用空资源 ⇒ 段错误。
 *   实测：glTexImage2D → 0x502；glTexStorage2D → 0x0，且 export 同样可用。 */
static void (*glTexStorage2D)(unsigned int, int, unsigned int, int, int);
static void (*glDeleteTextures)(int, const unsigned int *);
static PFN_CreateImageKHR  eglCreateImageKHR_p;
static PFN_ExportDMABUF    eglExportDMABUFImageMESA_p;

/* ======================================================================== */
/*                                 着色器                                    */
/* ======================================================================== */
/* 与 oes_gpu_compute.c 的 SH_TONEMAP_TEX 同源：
 *   4 列 x 2 行/线程（= 2 个 2x2 块），色度按块内 4 像素求平均后写 1 个 UV 字，
 *   与 CPU 版 lut3d_rows() 的行为逐条对应（含 (s+n/2)/n 的舍入）。
 *   u_vu 区分 NV12（Cb 在前）/ NV21（Cr 在前），一个程序覆盖两种输入。 */
static const char *SH_TONEMAP_TEX =
"#version 310 es\n"
"precision highp int;\n"
"precision highp float;\n"
"layout(local_size_x = 16, local_size_y = 8) in;\n"
"layout(std430, binding = 0) readonly buffer InY  { uint iy[]; };\n"
"layout(std430, binding = 1) readonly buffer InUV { uint iuv[]; };\n"
"layout(std430, binding = 2) writeonly buffer OutY  { uint oy[]; };\n"
"layout(std430, binding = 3) writeonly buffer OutUV { uint ouv[]; };\n"
"uniform int u_w, u_h, u_ys, u_uvs, u_oys, u_ouvs, u_vu;\n"
"uniform int u_n;\n"
"uniform highp sampler3D u_lut;\n"
"uniform float u_texscale;\n"
"uniform float u_texbias;\n"
"ivec3 lut3dSample(int Rq, int Gq, int Bq) {\n"
"    vec3 tc = (vec3(float(Rq), float(Gq), float(Bq)) * (1.0 / 65536.0)) * u_texscale + u_texbias;\n"
"    vec4 s = textureLod(u_lut, tc, 0.0);\n"
"    return ivec3(floor(s.rgb * 65536.0 + 0.5));\n"
"}\n"
"void tonePixel(int y8, int cb8, int cr8, out int oY, out int oCb, out int oCr) {\n"
"    int Ypq = (y8 - 16) * 299;\n"
"    int Rq  = Ypq + (cr8 - 128) * 431;\n"
"    int Bq  = Ypq + (cb8 - 128) * 551;\n"
"    int Gq  = (24165 * Ypq - 6350 * Rq - 1434 * Bq) >> 14;\n"
"    Rq = clamp(Rq, 0, 65536);\n"
"    Gq = clamp(Gq, 0, 65536);\n"
"    Bq = clamp(Bq, 0, 65536);\n"
"    ivec3 s = lut3dSample(Rq, Gq, Bq);\n"
"    float fR = float(s[0]), fG = float(s[1]), fB = float(s[2]);\n"
"    float Yn  = ( 13933.0 * fR + 46875.0 * fG +  4731.0 * fB) / 65536.0;\n"
"    float Cbn = ( -7510.0 * fR - 25260.0 * fG + 32768.0 * fB) / 65536.0;\n"
"    float Crn = ( 32768.0 * fR - 29767.0 * fG -  3002.0 * fB) / 65536.0;\n"
"    oY  = clamp(16  + int(floor((219.0 * Yn ) / 65536.0)), 0, 255);\n"
"    oCb = clamp(128 + int(floor((224.0 * Cbn) / 65536.0)), 0, 255);\n"
"    oCr = clamp(128 + int(floor((224.0 * Crn) / 65536.0)), 0, 255);\n"
"}\n"
"uint rd8Y(uint off)  { return (iy[off  >> 2u] >> ((off  & 3u) << 3u)) & 0xFFu; }\n"
"uint rd8UV(uint off) { return (iuv[off >> 2u] >> ((off & 3u) << 3u)) & 0xFFu; }\n"
"void main() {\n"
"    int x0 = int(gl_GlobalInvocationID.x) * 4;\n"
"    int y0 = int(gl_GlobalInvocationID.y) * 2;\n"
"    if (x0 >= u_w || y0 >= u_h) return;\n"
"    uint uvoff = uint((y0 / 2) * u_uvs + x0);\n"
"    uint w0 = iuv[uvoff >> 2u];\n"
"    int cb[2], cr[2];\n"
"    if (u_vu == 0) {\n"
"        cb[0] = int( w0        & 0xFFu); cr[0] = int((w0 >> 8u)  & 0xFFu);\n"
"        cb[1] = int((w0 >> 16u) & 0xFFu); cr[1] = int((w0 >> 24u) & 0xFFu);\n"
"    } else {\n"
"        cr[0] = int( w0        & 0xFFu); cb[0] = int((w0 >> 8u)  & 0xFFu);\n"
"        cr[1] = int((w0 >> 16u) & 0xFFu); cb[1] = int((w0 >> 24u) & 0xFFu);\n"
"    }\n"
"    int sCb[2], sCr[2], nBLK[2];\n"
"    sCb[0] = sCb[1] = 0; sCr[0] = sCr[1] = 0; nBLK[0] = nBLK[1] = 0;\n"
"    for (int r = 0; r < 2; r++) {\n"
"        int row = y0 + r;\n"
"        if (row >= u_h) break;\n"
"        uint yb = uint(row * u_ys + x0);\n"
"        uint pk = 0u;\n"
"        for (int c = 0; c < 4; c++) {\n"
"            int blk = (c < 2) ? 0 : 1;\n"
"            int oY, oCb, oCr;\n"
"            tonePixel(int(rd8Y(yb + uint(c))), cb[blk], cr[blk], oY, oCb, oCr);\n"
"            pk |= uint(oY) << (uint(c) * 8u);\n"
"            sCb[blk] += oCb; sCr[blk] += oCr; nBLK[blk]++;\n"
"        }\n"
"        oy[uint(row * u_oys + x0) >> 2u] = pk;\n"
"    }\n"
"    int cbL = (sCb[0] + nBLK[0] / 2) / nBLK[0];\n"
"    int crL = (sCr[0] + nBLK[0] / 2) / nBLK[0];\n"
"    int cbR = (sCb[1] + nBLK[1] / 2) / nBLK[1];\n"
"    int crR = (sCr[1] + nBLK[1] / 2) / nBLK[1];\n"
"    uint ouvo = uint((y0 / 2) * u_ouvs + x0);\n"
"    ouv[ouvo >> 2u] = uint(cbL & 0xFF) | (uint(crL & 0xFF) << 8u) |\n"
"                      (uint(cbR & 0xFF) << 16u) | (uint(crR & 0xFF) << 24u);\n"
"}\n";

/* ======================================================================== */
/*                        ★ v5.3 一站式融合着色器                            */
/* ======================================================================== */
/* 背景（v5.3 现场实测，500 帧 4K HDR→1080p）：
 *   每帧 41.5ms = 等图 25.3ms（解码 7.2 + **CPU 滤镜链 17ms**）+ 色调映射 5.5ms + 下游 10ms。
 *   CPU 滤镜链（nv21 4K → format=yuv420p → zscale 4K→1080p → nv12）实测 8.5~9s/片，
 *   是整链最大可回收项。本着色器把它和色调映射合成**一趟**：
 *     输入：解码器直出的 nv21/nv12 4K（Y + 交织 UV，SSBO）
 *     处理：按**输出像素的源足迹**做 2-tap 足迹重采样（4:2:0 语义正确，
 *           对 2:1 降采样等价于 [1,2,1]/4 低通，抑制混叠）→ 逐像素 YUV→RGB
 *           → 3D LUT 三线性色调映射 → RGB→SDR YUV
 *     输出：目标尺寸（如 1920×1080）nv12
 *   ⇒ 省掉整条 CPU 滤镜链 + 中间的 CPU 侧全帧搬运。
 * 采样语义：与 SH_TONEMAP_TEX **完全一致**（同一条 tonePixel+lut3dSample、
 *   同样按 2×2 输出块求色度均值），只在"取源像素"处换成足迹重采样。 */
static const char *SH_TONEMAP_SCALE =
"#version 310 es\n"
"precision highp int;\n"
"precision highp float;\n"
"layout(local_size_x = 16, local_size_y = 8) in;\n"
"layout(std430, binding = 0) readonly buffer InY  { uint iy[]; };\n"
"layout(std430, binding = 1) readonly buffer InUV { uint iuv[]; };\n"
"layout(std430, binding = 2) writeonly buffer OutY  { uint oy[]; };\n"
"layout(std430, binding = 3) writeonly buffer OutUV { uint ouv[]; };\n"
/* ★ v5.3 零拷贝：输出直接写纹理（随后 EGL export 成 dma-buf 给编码器）。
 *   ⚠ GLES 3.1 **没有单通道 r8 的 image 格式**（那是桌面 GL 才有），最小是 rgba8ui。
 *   故用「一纹素打包 4 像素」的办法同时满足两边的布局：
 *     Y  纹理 = ow/4 × oh   ，每纹素 4 字节 = Y0,Y1,Y2,Y3
 *     UV 纹理 = ow/4 × oh/2 ，每纹素 4 字节 = U0,V0,U1,V1
 *   ⇒ 两张纹理的 stride 都 = (ow/4)*4 = ow，**与编码器 NM12 的字节布局完全一致**。
 *   u_texout=1 走纹理；=0 走原 SSBO（回退/对照用）。 */
"layout(rgba8, binding = 4) writeonly uniform highp image2D oYtex;\n"
"layout(rgba8, binding = 5) writeonly uniform highp image2D oUVtex;\n"
"uniform int u_texout;\n"
"uniform int u_iw, u_ih, u_ow, u_oh, u_ys, u_uvs, u_oys, u_ouvs, u_vu;\n"
"uniform int u_n;\n"
"uniform highp sampler3D u_lut;\n"
"uniform float u_texscale;\n"
"uniform float u_texbias;\n"
"ivec3 lut3dSample(int Rq, int Gq, int Bq) {\n"
"    vec3 tc = (vec3(float(Rq), float(Gq), float(Bq)) * (1.0 / 65536.0)) * u_texscale + u_texbias;\n"
"    vec4 s = textureLod(u_lut, tc, 0.0);\n"
"    return ivec3(floor(s.rgb * 65536.0 + 0.5));\n"
"}\n"
"void tonePixel(int y8, int cb8, int cr8, out int oY, out int oCb, out int oCr) {\n"
"    int Ypq = (y8 - 16) * 299;\n"
"    int Rq  = Ypq + (cr8 - 128) * 431;\n"
"    int Bq  = Ypq + (cb8 - 128) * 551;\n"
"    int Gq  = (24165 * Ypq - 6350 * Rq - 1434 * Bq) >> 14;\n"
"    Rq = clamp(Rq, 0, 65536);\n"
"    Gq = clamp(Gq, 0, 65536);\n"
"    Bq = clamp(Bq, 0, 65536);\n"
"    ivec3 s = lut3dSample(Rq, Gq, Bq);\n"
"    float fR = float(s[0]), fG = float(s[1]), fB = float(s[2]);\n"
"    float Yn  = ( 13933.0 * fR + 46875.0 * fG +  4731.0 * fB) / 65536.0;\n"
"    float Cbn = ( -7510.0 * fR - 25260.0 * fG + 32768.0 * fB) / 65536.0;\n"
"    float Crn = ( 32768.0 * fR - 29767.0 * fG -  3002.0 * fB) / 65536.0;\n"
"    oY  = clamp(16  + int(floor((219.0 * Yn ) / 65536.0)), 0, 255);\n"
"    oCb = clamp(128 + int(floor((224.0 * Cbn) / 65536.0)), 0, 255);\n"
"    oCr = clamp(128 + int(floor((224.0 * Crn) / 65536.0)), 0, 255);\n"
"}\n"
"float rdY(int x, int y) {\n"
"    x = clamp(x, 0, u_iw - 1);\n"
"    y = clamp(y, 0, u_ih - 1);\n"
"    uint off = uint(y * u_ys + x);\n"
"    return float((iy[off >> 2u] >> ((off & 3u) << 3u)) & 0xFFu);\n"
"}\n"
"float rdC(int cx, int cy, int wb) {\n"
"    cx = clamp(cx, 0, (u_iw >> 1) - 1);\n"
"    cy = clamp(cy, 0, (u_ih >> 1) - 1);\n"
"    uint off = uint(cy * u_uvs + cx * 2 + wb);\n"
"    return float((iuv[off >> 2u] >> ((off & 3u) << 3u)) & 0xFFu);\n"
"}\n"
/* 足迹重采样：区间 [x0,x1)×[y0,y1) 内取 4 个抽样点（各 1/4 权重）+ 水平插值。
 * 足迹 = 2 时退化为 [1,2,1]/4 两点低通（相位对齐，抑制 2:1 混叠）；
 * 足迹 = 1 时退化为像素内插值。 */
"float tapY(float x0, float x1, float y0, float y1) {\n"
"    float xa = x0 + (x1 - x0) * 0.25;\n"
"    float xb = x0 + (x1 - x0) * 0.75;\n"
"    float ya = y0 + (y1 - y0) * 0.25;\n"
"    float yb = y0 + (y1 - y0) * 0.75;\n"
"    int ix0 = int(floor(xa)); int ix1 = int(floor(xb));\n"
"    int iy0 = int(floor(ya)); int iy1 = int(floor(yb));\n"
"    float fa = xa - float(ix0); float fb = xb - float(ix1);\n"
"    float ga = ya - float(iy0); float gb = yb - float(iy1);\n"
"    float rA0 = mix(rdY(ix0, iy0), rdY(ix0 + 1, iy0), fa);\n"
"    float rA1 = mix(rdY(ix1, iy0), rdY(ix1 + 1, iy0), fb);\n"
"    float rB0 = mix(rdY(ix0, iy1), rdY(ix0 + 1, iy1), fa);\n"
"    float rB1 = mix(rdY(ix1, iy1), rdY(ix1 + 1, iy1), fb);\n"
"    return mix(rA0, rB0, ga) * 0.5 + mix(rA1, rB1, gb) * 0.5;\n"
"}\n"
"float tapC(float x0, float x1, float y0, float y1, int wb) {\n"
"    float xa = x0 + (x1 - x0) * 0.25;\n"
"    float xb = x0 + (x1 - x0) * 0.75;\n"
"    float ya = y0 + (y1 - y0) * 0.25;\n"
"    float yb = y0 + (y1 - y0) * 0.75;\n"
"    int ix0 = int(floor(xa)); int ix1 = int(floor(xb));\n"
"    int iy0 = int(floor(ya)); int iy1 = int(floor(yb));\n"
"    float fa = xa - float(ix0); float fb = xb - float(ix1);\n"
"    float ga = ya - float(iy0); float gb = yb - float(iy1);\n"
"    float rA0 = mix(rdC(ix0, iy0, wb), rdC(ix0 + 1, iy0, wb), fa);\n"
"    float rA1 = mix(rdC(ix1, iy0, wb), rdC(ix1 + 1, iy0, wb), fb);\n"
"    float rB0 = mix(rdC(ix0, iy1, wb), rdC(ix0 + 1, iy1, wb), fa);\n"
"    float rB1 = mix(rdC(ix1, iy1, wb), rdC(ix1 + 1, iy1, wb), fb);\n"
"    return mix(rA0, rB0, ga) * 0.5 + mix(rA1, rB1, gb) * 0.5;\n"
"}\n"
"void main() {\n"
"    int ox0 = int(gl_GlobalInvocationID.x) * 4;\n"
"    int oy0 = int(gl_GlobalInvocationID.y) * 2;\n"
"    if (ox0 >= u_ow || oy0 >= u_oh) return;\n"
"    float sxr = float(u_iw) / float(u_ow);\n"
"    float syr = float(u_ih) / float(u_oh);\n"
"    int wcb = (u_vu == 0) ? 0 : 1;\n"
"    int wcr = (u_vu == 0) ? 1 : 0;\n"
/* 色度：整线程算一次（覆盖输出行 0-1 的两行 ⇒ 一个 4:2:0 色度行） */
"    int cb[2], cr[2];\n"
"    for (int b = 0; b < 2; b++) {\n"
"        float cx0 = float(ox0 + b * 2)     * sxr * 0.5;\n"
"        float cx1 = float(ox0 + b * 2 + 2) * sxr * 0.5;\n"
"        float cy0 = float(oy0)             * syr * 0.5;\n"
"        float cy1 = float(oy0 + 2)         * syr * 0.5;\n"
"        cb[b] = int(tapC(cx0, cx1, cy0, cy1, wcb) + 0.5);\n"
"        cr[b] = int(tapC(cx0, cx1, cy0, cy1, wcr) + 0.5);\n"
"    }\n"
"    int sCb[2], sCr[2], nBLK[2];\n"
"    sCb[0] = sCb[1] = 0; sCr[0] = sCr[1] = 0; nBLK[0] = nBLK[1] = 0;\n"
"    for (int r = 0; r < 2; r++) {\n"
"        int orow = oy0 + r;\n"
"        if (orow >= u_oh) break;\n"
"        float y0f = float(orow)     * syr;\n"
"        float y1f = float(orow + 1) * syr;\n"
"        uint pk = 0u;\n"
"        for (int c = 0; c < 4; c++) {\n"
"            int ocol = ox0 + c;\n"
"            if (ocol >= u_ow) break;\n"
"            float yv = tapY(float(ocol) * sxr, float(ocol + 1) * sxr, y0f, y1f);\n"
"            int blk = (c < 2) ? 0 : 1;\n"
"            int oY, oCb, oCr;\n"
"            tonePixel(int(yv + 0.5), cb[blk], cr[blk], oY, oCb, oCr);\n"
"            pk |= uint(oY) << (uint(c) * 8u);\n"
"            sCb[blk] += oCb; sCr[blk] += oCr; nBLK[blk]++;\n"
"        }\n"
/* ★ 纹理输出：一个纹素打包本行 4 个 Y（与 SSBO 的 pk 完全同序） */
"        if (u_texout != 0)\n"
"            imageStore(oYtex, ivec2(ox0 / 4, orow),\n"
"                       vec4(float(pk & 0xFFu), float((pk >> 8u) & 0xFFu),\n"
"                            float((pk >> 16u) & 0xFFu), float((pk >> 24u) & 0xFFu))\n"
"                       * (1.0 / 255.0));\n"
"        oy[uint(orow * u_oys + ox0) >> 2u] = pk;\n"
"    }\n"
"    int cbL = (sCb[0] + nBLK[0] / 2) / nBLK[0];\n"
"    int crL = (sCr[0] + nBLK[0] / 2) / nBLK[0];\n"
"    int cbR = (sCb[1] + nBLK[1] / 2) / nBLK[1];\n"
"    int crR = (sCr[1] + nBLK[1] / 2) / nBLK[1];\n"
"    uint ouvo = uint((oy0 / 2) * u_ouvs + ox0);\n"
"    ouv[ouvo >> 2u] = uint(cbL & 0xFF) | (uint(crL & 0xFF) << 8u) |\n"
"                      (uint(cbR & 0xFF) << 16u) | (uint(crR & 0xFF) << 24u);\n"
/* ★ 纹理输出：一个纹素打包 4 字节交错 UV（U0,V0,U1,V1），
 *   与 SSBO 里 ouv 的字序一致 ⇒ 字节布局等价于 NV12 的 UV 平面。 */
"    if (u_texout != 0)\n"
"        imageStore(oUVtex, ivec2(ox0 / 4, oy0 / 2),\n"
"                   vec4(float(cbL & 0xFF), float(crL & 0xFF),\n"
"                        float(cbR & 0xFF), float(crR & 0xFF)) * (1.0 / 255.0));\n"
"}\n";

/* ======================================================================== */
/*                                  状态                                     */
/* ======================================================================== */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int  g_state;                 /* 0=未尝试 1=就绪 -1=放弃 */
static int  g_fail_run;              /* 连续失败次数 */
static EDisp g_dpy;
static ECtx  g_ctx;
static unsigned int g_prog, g_luttex;
static unsigned int g_prog_sc;       /* ★ v5.3：一站式（重采样+色调映射）程序，0=不可用 */
static int  g_lut_n;                 /* 纹理模式用的 LUT 边长 */
static int  g_dbg;
static int  g_use_finish = -1;       /* 是否在 dispatch 后 glFinish（默认否） */

/* ---- v5.3 零拷贝输出：纹理池 + 其 EGLImage + 导出的 dma-buf ----
 * ★ 必须是**池**而非单组：编码器会同时持有多个 OUTPUT 缓冲做流水线，
 *   若所有缓冲都指向同一组 dma-buf，编码器读上一帧时 GPU 已在写下一帧 ⇒ 撕裂。
 *   按帧序轮转槽位即可同时保证正确性与流水。
 * 纹理按编码器 NM12 的布局建：Y=ow/4×oh、UV=ow/4×oh/2（一纹素装 4 字节），
 *   实测驱动会按 512 纹素对齐 ⇒ stride 通常为 2048。 */
#define ZC_SLOTS 5
struct zc_slot {
    unsigned int texY, texUV;
    void *imgY, *imgUV;
    int fdY, fdUV;
    int strY, strUV;
};
static struct zc_slot g_zc[ZC_SLOTS];
static unsigned int g_zc_next;       /* 下一个要用的槽位 */
static int  g_zc_w, g_zc_h;
static int  g_zc_ready;
static int  g_zc_fail;               /* 零拷贝曾失败 ⇒ 不再尝试 */
static int  g_zc_locked;             /* ★ 编码器已预约 ⇒ 尺寸锁定，禁止重建（防多会话抢池） */

/* ---- ★ v5.3 零拷贝 FIFO：GPU 写完的槽位交给编码器（oes_enc_fix）取用 ----
 * 语义：oes_lut3d_gpu_frame_scale_dmabuf() 每成功一帧就 push 槽位号；
 *       oes_enc_fix 在 VIDIOC_QBUF 时 take 一个槽位并把它作为 dma-buf 提交。
 * 两者 1:1 消费，FIFO 深度 = 编码器实际持有（未 DQBUF）的帧数。
 * 满则丢弃**最旧**的一条（宁可丢一帧，不可让槽位被 GPU 覆写造成撕裂）。
 * 若 GPU 侧根本没跑（SDR 转码 / GPU 回退 CPU），FIFO 恒空 ⇒ 编码器 shim
 * 自动回退到「把 CPU 帧拷进 dma-buf」的兼容路径。 */
#define ZC_FIFO 12
static int g_fifo[ZC_FIFO];
static int g_fifo_n, g_fifo_h;
static pthread_mutex_t g_fifo_lock = PTHREAD_MUTEX_INITIALIZER;
static void zc_push(int slot);   /* 定义在文件末尾（一站式帧函数里用） */

static unsigned long      g_frames, g_fails;
static unsigned long long g_us_total;
static unsigned long long g_us_upload, g_us_disp, g_us_read;   /* 分段计时（诊断用） */

/* ★ 持久缓冲：每帧新建/销毁 4 个 SSBO 在 panfrost 上代价不小
 *   （实测 1080p 35 ms/帧 → 复用后 6~7 ms/帧）。容量不足时才重建。 */
static unsigned int g_bY, g_bUV, g_bOY, g_bOUV;
static size_t       g_capY, g_capUV, g_capOY, g_capOUV;
/* ★ v5.3.2：零拷贝路径专用的 SSBO 2/3 占位缓冲（见 zc 帧函数注释） */
static unsigned int g_bPad;

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int env_flag(const char *name, int dflt)
{
    const char *v = getenv(name);

    if (!v || !v[0])
        return dflt;
    return (v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F') ? 0 : 1;
}

/* ---- v2.7：devfreq 会话内提频 ----
 * 根因（2026-10-14 真机实测）：governor=simple_ondemand 采样周期 ~100ms，而
 * 逐帧（非流水线）语义下 GPU 每 ~90ms 才干 ~6ms 的活 ⇒ 永远停在 125MHz，
 * 进程内实测 22.1 ms/帧；把 min_freq 钉到 max_freq(800MHz) 后 9.62 ms/帧（2.3×）。
 * 策略：GPU 初始化成功后钉住；图释放时由 oes_hdr_fix 调 oes_lut3d_gpu_idle() 恢复
 * 原值（reboot 本身也会清掉 devfreq 设置，无持久化泄漏窗口）。 */
#define OES_DF_DIR "/sys/class/devfreq/ffe40000.gpu"
static char g_dfpin;          /* 0=未钉 1=已钉 */
static char g_dfpin_fail;     /* 读写失败就放弃，不再刷盘 */
static long g_dfmin_saved;    /* 钉之前的 min_freq */

void oes_lut3d_gpu_idle(void)
{
    FILE *f;
    char p[96];

    if (!g_dfpin)
        return;
    snprintf(p, sizeof p, OES_DF_DIR "/min_freq");
    if ((f = fopen(p, "w"))) {
        fprintf(f, "%ld", g_dfmin_saved);
        fclose(f);
    }
    g_dfpin = 0;
    fprintf(stderr, "[oes_lut3d_gpu] devfreq 已恢复 min_freq=%ld\n", g_dfmin_saved);
}

static void df_pin(void)
{
    FILE *f;
    char p[96];
    long cur = -1, mx = -1;

    if (g_dfpin || g_dfpin_fail)
        return;
    snprintf(p, sizeof p, OES_DF_DIR "/max_freq");
    if ((f = fopen(p, "r"))) { if (fscanf(f, "%ld", &mx) != 1) mx = -1; fclose(f); }
    snprintf(p, sizeof p, OES_DF_DIR "/min_freq");
    if ((f = fopen(p, "r"))) { if (fscanf(f, "%ld", &cur) != 1) cur = -1; fclose(f); }
    if (mx <= 0 || cur <= 0) { g_dfpin_fail = 1; return; }
    if (cur >= mx)  return;               /* 本来就跑满 / 已被别人钉住 */
    if ((f = fopen(p, "w"))) {
        fprintf(f, "%ld", mx);
        fclose(f);
        g_dfpin = 1;
        g_dfmin_saved = cur;
        atexit(oes_lut3d_gpu_idle);       /* 进程退出兜底恢复 */
        fprintf(stderr, "[oes_lut3d_gpu] devfreq 提频 min_freq %ld -> %ld（图释放时恢复）\n",
                cur, mx);
    } else {
        g_dfpin_fail = 1;
    }
}

int oes_lut3d_gpu_enabled(void)
{
    return env_flag("OES_HDR_GPU", 1);
}

/* ★ v5.3：一次性 GPU 可用性自检（供 oes_hdr_fix 在**改图之前**判定）。
 *
 * 【为什么必须有】GPU 一站式会从图串里删掉 CPU 缩放（zscale/scale），
 *   缩放改由 GPU 在内核里完成。可 GPU 能否真的出帧，在 parse 图的时候
 *   还不知道（EGL/panfrost 可能起不来）。一旦"删了缩放、GPU 又不可用"，
 *   输出就会停在源分辨率（4K）—— 比慢更糟。
 *   ⇒ 这里先跑一帧 64x64 的转换（同时完成 GPU boot），成功才允许改图。
 *   结果缓存，只做一次；失败一律返回非 0，调用方走老的 CPU 缩放路径。 */
int oes_lut3d_gpu_probe(void)
{
    static int st = -1;
    uint8_t y[64 * 64], uv[64 * 32], oy[64 * 64], ouv[64 * 32];
    int i;

    if (st >= 0)
        return st;
    if (!oes_lut3d_gpu_enabled()) {
        st = -1;
        return st;
    }
    for (i = 0; i < (int)sizeof y;  i++) y[i]  = (uint8_t)(i * 7);
    for (i = 0; i < (int)sizeof uv; i++) uv[i] = 0x80;
    st = (oes_lut3d_gpu_frame(OES_TM_IN_NV12_8, OES_TM_OUT_NV12,
                              y, 64, uv, 64, NULL, 0, 64, 64,
                              oy, 64, ouv, 64) == 0) ? 0 : -1;
    fprintf(stderr, "[oes_lut3d_gpu] 一站式自检：%s\n",
            st == 0 ? "通过（缩放+色调映射走 GPU）" : "失败（回退 CPU 缩放链）");
    return st;
}

const char *oes_lut3d_gpu_version(void)
{
    return "oes_lut3d_gpu 1.2 (GLES3.1 compute, RGBA16F texture3D trilinear, devfreq pin, ★v5.3 一站式重采样+色调映射)";
}

void oes_lut3d_gpu_stats(unsigned long *frames, unsigned long *fails,
                         unsigned long long *us_total)
{
    if (frames)   *frames   = g_frames;
    if (fails)    *fails    = g_fails;
    if (us_total) *us_total = g_us_total;
}

/* ======================================================================== */
/*                              初始化                                        */
/* ======================================================================== */
#define GP_T(T, var, name) do { var = (T)gp(name); if (!var) { \
        fprintf(stderr, "[oes_lut3d_gpu] 缺少 GLES 入口 %s，GPU 路径停用\n", name); \
        return -1; } } while (0)

static int gl_load_all(void)
{
    GP_T(const char *(*)(unsigned int), glGetString, "glGetString");
    glGetError = (unsigned int (*)(void))gp("glGetError");
    GP_T(unsigned int (*)(unsigned int), glCreateShader, "glCreateShader");
    GP_T(void (*)(unsigned int, int, const char *const *, const int *), glShaderSource, "glShaderSource");
    GP_T(void (*)(unsigned int), glCompileShader, "glCompileShader");
    GP_T(void (*)(unsigned int, unsigned int, int *), glGetShaderiv, "glGetShaderiv");
    GP_T(void (*)(unsigned int, int, int *, char *), glGetShaderInfoLog, "glGetShaderInfoLog");
    GP_T(unsigned int (*)(void), glCreateProgram, "glCreateProgram");
    GP_T(void (*)(unsigned int, unsigned int), glAttachShader, "glAttachShader");
    GP_T(void (*)(unsigned int), glLinkProgram, "glLinkProgram");
    GP_T(void (*)(unsigned int, unsigned int, int *), glGetProgramiv, "glGetProgramiv");
    GP_T(void (*)(unsigned int, int, int *, char *), glGetProgramInfoLog, "glGetProgramInfoLog");
    GP_T(void (*)(unsigned int), glUseProgram, "glUseProgram");
    GP_T(int (*)(unsigned int, const char *), glGetUniformLocation, "glGetUniformLocation");
    GP_T(void (*)(int, int), glUniform1i, "glUniform1i");
    GP_T(void (*)(int, float), glUniform1f, "glUniform1f");
    GP_T(void (*)(int, unsigned int *), glGenBuffers, "glGenBuffers");
    GP_T(void (*)(unsigned int, unsigned int), glBindBuffer, "glBindBuffer");
    GP_T(void (*)(unsigned int, long, const void *, unsigned int), glBufferData, "glBufferData");
    glBufferSubData = (void (*)(unsigned int, long, long, const void *))gp("glBufferSubData");
    GP_T(void (*)(unsigned int, unsigned int, unsigned int), glBindBufferBase, "glBindBufferBase");
    GP_T(void (*)(unsigned int, unsigned int, unsigned int), glDispatchCompute, "glDispatchCompute");
    GP_T(void (*)(unsigned int), glMemoryBarrier, "glMemoryBarrier");
    GP_T(void (*)(void), glFinish, "glFinish");
    GP_T(void *(*)(unsigned int, long, long, unsigned int), glMapBufferRange, "glMapBufferRange");
    GP_T(unsigned char (*)(unsigned int), glUnmapBuffer, "glUnmapBuffer");
    GP_T(void (*)(int, unsigned int *), glGenTextures, "glGenTextures");
    GP_T(void (*)(unsigned int, unsigned int), glBindTexture, "glBindTexture");
    GP_T(void (*)(unsigned int, int, int, int, int, int, int, unsigned int, unsigned int, const void *),
         glTexImage3D, "glTexImage3D");
    GP_T(void (*)(unsigned int, unsigned int, int), glTexParameteri, "glTexParameteri");
    GP_T(void (*)(unsigned int), glActiveTexture, "glActiveTexture");

    /* ---- v5.3 零拷贝：输出纹理 + dma-buf 导出 ----
     * ⚠ EGL 侧这两个是**扩展**，必须经 eglGetProcAddress；
     *   export 与 import 是两条独立通路，本机 import 恒失败但 export 可用。 */
    if (g_gpa) {
        GP_T(void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *),
             glTexImage2D, "glTexImage2D");
        GP_T(void (*)(unsigned int, int, unsigned int, int, int),
             glTexStorage2D, "glTexStorage2D");
        GP_T(void (*)(unsigned int, unsigned int, int, unsigned char, int, unsigned int, unsigned int),
             glBindImageTexture, "glBindImageTexture");
        GP_T(void (*)(int, const unsigned int *), glDeleteTextures, "glDeleteTextures");
        eglCreateImageKHR_p = (PFN_CreateImageKHR)g_gpa("eglCreateImageKHR");
        eglExportDMABUFImageMESA_p = (PFN_ExportDMABUF)g_gpa("eglExportDMABUFImageMESA");
        if (g_dbg)
            fprintf(stderr, "[oes_lut3d_gpu] 零拷贝能力: createImage=%s exportDMABUF=%s\n",
                    eglCreateImageKHR_p ? "有" : "无",
                    eglExportDMABUFImageMESA_p ? "有" : "无");
    }
    return 0;
}

/* RGBA16F 打包（Mali 对半精度纹理有原生过滤路径，比 32F 快 26%） */
static void put_half(uint16_t *dst, float v)
{
    unsigned int u;
    unsigned int sg;
    int e;
    unsigned int m;

    memcpy(&u, &v, 4);
    sg = (u >> 16) & 0x8000u;
    e  = (int)((u >> 23) & 0xFFu) - 127 + 15;
    m  = (u >> 13) & 0x3FFu;
    if (e <= 0)        *dst = (uint16_t)sg;
    else if (e >= 31)  *dst = (uint16_t)(sg | 0x7C00u);
    else               *dst = (uint16_t)(sg | ((unsigned int)e << 10) | m);
}

/* 把 srcN^3 的 Q16 表三线性降采样到 kN^3 */
static uint16_t *lut_down(const uint16_t *src, int srcN, int kN)
{
    uint16_t *d = malloc((size_t)kN * kN * kN * 3 * 2);

    if (!d)
        return NULL;
    for (int b = 0; b < kN; b++)
    for (int g = 0; g < kN; g++)
    for (int r = 0; r < kN; r++) {
        double fr = (double)r * (srcN - 1) / (kN - 1);
        double fg = (double)g * (srcN - 1) / (kN - 1);
        double fb = (double)b * (srcN - 1) / (kN - 1);
        int r0 = (int)fr, g0 = (int)fg, b0 = (int)fb;
        double dr = fr - r0, dg = fg - g0, db = fb - b0;
        int r1 = (r0 + 1 < srcN) ? r0 + 1 : r0;
        int g1 = (g0 + 1 < srcN) ? g0 + 1 : g0;
        int b1 = (b0 + 1 < srcN) ? b0 + 1 : b0;

        for (int c = 0; c < 3; c++) {
            double acc = 0;

            for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++)
            for (int k = 0; k < 2; k++) {
                int rr = i ? r1 : r0, gg = j ? g1 : g0, bb = k ? b1 : b0;
                double w = (i ? dr : 1 - dr) * (j ? dg : 1 - dg) * (k ? db : 1 - db);

                acc += w * src[(((size_t)bb * srcN + gg) * srcN + rr) * 3 + c];
            }
            {
                double v = acc + 0.5;

                if (v < 0) v = 0;
                if (v > 65535) v = 65535;
                d[(((size_t)b * kN + g) * kN + r) * 3 + c] = (uint16_t)v;
            }
        }
    }
    return d;
}

static unsigned int mk_lut_tex(const uint16_t *tbl, int n)
{
    size_t cnt = (size_t)n * n * n;
    uint16_t *h = calloc(cnt * 4, 2);
    unsigned int tex = 0;

    if (!h)
        return 0;
    for (size_t i = 0; i < cnt; i++)
        for (int c = 0; c < 3; c++)
            put_half(&h[i * 4 + c], (float)tbl[i * 3 + c] / 65536.0f);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_3D, tex);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA16F, n, n, n, 0, GL_RGBA, GL_HALF_FLOAT, h);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 0);
    free(h);
    return tex;
}

static unsigned int mk_prog(const char *src)
{
    unsigned int sh, pr;
    int ok = 0, len = 0;
    char log[4096];

    sh = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        log[0] = 0;
        glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &len);
        if (len > (int)sizeof(log) - 1) len = sizeof(log) - 1;
        if (len > 0) glGetShaderInfoLog(sh, len, NULL, log);
        fprintf(stderr, "[oes_lut3d_gpu] 计算着色器编译失败:\n%s\n", log);
        return 0;
    }
    pr = glCreateProgram();
    glAttachShader(pr, sh);
    glLinkProgram(pr);
    glGetProgramiv(pr, GL_LINK_STATUS, &ok);
    if (!ok) {
        log[0] = 0;
        glGetProgramiv(pr, GL_INFO_LOG_LENGTH, &len);
        if (len > (int)sizeof(log) - 1) len = sizeof(log) - 1;
        if (len > 0) glGetProgramInfoLog(pr, len, NULL, log);
        fprintf(stderr, "[oes_lut3d_gpu] 程序链接失败:\n%s\n", log);
        return 0;
    }
    return pr;
}

/* 建立 EGL 上下文 + 编译程序 + 建 LUT 纹理。成功返回 0。 */
static int gpu_boot(void)
{
    PFN_getPlatformDisplayEXT getPD;
    PFN_Initialize init;
    PFN_BindAPI bindAPI;
    PFN_ChooseConfig choose;
    PFN_CreateContext create;
    PFN_MakeCurrent makeCur;
    PFN_QueryDevicesEXT qd;
    PFN_QueryDeviceStringEXT qds;
    const unsigned short *tab;
    uint16_t *down;
    int srcN = 0;

    g_egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!g_egl)
        g_egl = dlopen("libEGL_mesa.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!g_egl) {
        fprintf(stderr, "[oes_lut3d_gpu] 无法加载 libEGL: %s\n", dlerror());
        return -1;
    }
    g_gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);

    g_gpa   = (PFN_GetProcAddress)gp("eglGetProcAddress");
    getPD   = (PFN_getPlatformDisplayEXT)gp("eglGetPlatformDisplayEXT");
    init    = (PFN_Initialize)gp("eglInitialize");
    bindAPI = (PFN_BindAPI)gp("eglBindAPI");
    choose  = (PFN_ChooseConfig)gp("eglChooseConfig");
    create  = (PFN_CreateContext)gp("eglCreateContext");
    makeCur = (PFN_MakeCurrent)gp("eglMakeCurrent");
    qd      = (PFN_QueryDevicesEXT)gp("eglQueryDevicesEXT");
    qds     = (PFN_QueryDeviceStringEXT)gp("eglQueryDeviceStringEXT");

    if (!getPD || !init || !choose || !create || !makeCur) {
        fprintf(stderr, "[oes_lut3d_gpu] EGL 入口不全，GPU 路径停用\n");
        return -1;
    }

    /* 优先显式绑定 DRM 设备（避开任何不确定的默认选择） */
    if (qd && qds) {
        EDev devs[16];
        Eint n = 0;

        if (qd(16, devs, &n) && n > 0) {
            const char *f = qds(devs[0], 0x3233 /* EGL_DRM_DEVICE_FILE_EXT */);

            g_dpy = getPD(EGL_PLATFORM_DEVICE_EXT, devs[0], NULL);
            if (g_dpy && g_dbg)
                fprintf(stderr, "[oes_lut3d_gpu] 使用 DRM 设备 %s\n", f ? f : "(未知)");
        }
    }
    if (!g_dpy)
        g_dpy = getPD(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (!g_dpy) {
        fprintf(stderr, "[oes_lut3d_gpu] 拿不到 EGLDisplay\n");
        return -1;
    }

    {
        Eint maj, min;

        if (!init(g_dpy, &maj, &min)) {
            fprintf(stderr, "[oes_lut3d_gpu] eglInitialize 失败\n");
            return -1;
        }
    }
    if (bindAPI)
        bindAPI(EGL_OPENGL_ES_API);
    {
        Eint cfgattr[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
        EConf cfg;
        Eint ncfg = 0;
        Eint ctxattr[3];

        if (!choose(g_dpy, cfgattr, &cfg, 1, &ncfg) || ncfg < 1) {
            fprintf(stderr, "[oes_lut3d_gpu] eglChooseConfig 失败\n");
            return -1;
        }
        ctxattr[0] = EGL_CONTEXT_CLIENT_VERSION;
        ctxattr[1] = 3;
        ctxattr[2] = EGL_NONE;
        g_ctx = create(g_dpy, cfg, EGL_NO_CONTEXT, ctxattr);
    }
    if (!g_ctx) {
        fprintf(stderr, "[oes_lut3d_gpu] eglCreateContext(ES3) 失败\n");
        return -1;
    }
    if (!makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) {
        fprintf(stderr, "[oes_lut3d_gpu] eglMakeCurrent 失败\n");
        return -1;
    }
    if (gl_load_all() != 0)
        return -1;

    g_prog = mk_prog(SH_TONEMAP_TEX);
    if (!g_prog)
        return -1;

    /* LUT：复用 CPU 版当前生效的表（同一张，不重复存） */
    tab = oes_lut3d_table(&srcN);
    if (!tab || srcN < 2) {
        fprintf(stderr, "[oes_lut3d_gpu] 拿不到 LUT 表\n");
        return -1;
    }
    /* 默认 17^3：逐帧（非流水线）语义下，33^3 的 287 KB 纹理装不进 Mali 纹理
     * cache，单帧要 39 ms；17^3（39 KB）只要 9 ms，而精度仍有 PSNR 46 dB。
     * 需要极限保真可 OES_HDR_GPU_LUT_RES=33（代价约 4 倍延迟）。 */
    g_lut_n = (srcN > 17) ? 17 : srcN;
    {
        const char *rv = getenv("OES_HDR_GPU_LUT_RES");

        if (rv && rv[0]) {
            int t = atoi(rv);

            if (t >= 2 && t <= 64)
                g_lut_n = t;
        }
    }
    down = (g_lut_n == srcN) ? NULL : lut_down(tab, srcN, g_lut_n);
    if (g_lut_n != srcN && !down) {
        fprintf(stderr, "[oes_lut3d_gpu] LUT 降采样失败，改用原表 %d^3\n", srcN);
        g_lut_n = srcN;
    }
    g_luttex = mk_lut_tex(down ? down : (const uint16_t *)tab, g_lut_n);
    free(down);
    if (!g_luttex) {
        fprintf(stderr, "[oes_lut3d_gpu] LUT 3D 纹理创建失败\n");
        return -1;
    }

    glUseProgram(g_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, g_luttex);
    glUniform1i(glGetUniformLocation(g_prog, "u_lut"), 0);
    glUniform1f(glGetUniformLocation(g_prog, "u_texscale"),
                (float)(g_lut_n - 1) / (float)g_lut_n);
    glUniform1f(glGetUniformLocation(g_prog, "u_texbias"), 0.5f / (float)g_lut_n);
    glUniform1i(glGetUniformLocation(g_prog, "u_n"), g_lut_n);

    /* ★ v5.3：一站式程序（可选；编译失败只记录，不影响主路径） */
    g_prog_sc = mk_prog(SH_TONEMAP_SCALE);
    if (g_prog_sc) {
        glUseProgram(g_prog_sc);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_3D, g_luttex);
        glUniform1i(glGetUniformLocation(g_prog_sc, "u_lut"), 0);
        glUniform1f(glGetUniformLocation(g_prog_sc, "u_texscale"),
                    (float)(g_lut_n - 1) / (float)g_lut_n);
        glUniform1f(glGetUniformLocation(g_prog_sc, "u_texbias"), 0.5f / (float)g_lut_n);
        glUniform1i(glGetUniformLocation(g_prog_sc, "u_n"), g_lut_n);
    }

    /* 立刻归还上下文，避免在别的线程里"占着" */
    makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (g_dbg) {
        const char *ren = glGetString(GL_RENDERER);

        fprintf(stderr, "[oes_lut3d_gpu] 就绪：renderer=%s lut=%d^3 tex=RGBA16F\n",
                ren ? ren : "?", g_lut_n);
    }
    return 0;
}

/* ======================================================================== */
/*                              单帧转换                                     */
/* ======================================================================== */
/* 回读：只把**有效区**（每行 rowbytes）拷回目标，行尾填充保持原样 ——
 *   与 CPU 版 lut3d_rows() 的行为一致（不碰填充），
 *   同时避免把 GPU 缓冲里未定义的填充字节带回目标。 */
static int map_rows(unsigned int b, size_t bufsz, int rowbytes, int stride,
                    int rows, uint8_t *dst)
{
    void *p = NULL;
    unsigned int target = GL_SHADER_STORAGE_BUFFER;

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, b);
    p = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (long)bufsz,
                         GL_MAP_READ_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (!p) {
        glBindBuffer(GL_COPY_READ_BUFFER, b);
        target = GL_COPY_READ_BUFFER;
        p = glMapBufferRange(GL_COPY_READ_BUFFER, 0, (long)bufsz,
                             GL_MAP_READ_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    }
    if (!p) {
        glBindBuffer(GL_COPY_READ_BUFFER, b);
        target = GL_COPY_READ_BUFFER;
        p = glMapBufferRange(GL_COPY_READ_BUFFER, 0, (long)bufsz, GL_MAP_READ_BIT);
    }
    if (!p)
        return -1;
    if (rowbytes == stride) {
        memcpy(dst, p, (size_t)stride * (size_t)rows);
    } else {
        const uint8_t *s = (const uint8_t *)p;

        for (int r = 0; r < rows; r++)
            memcpy(dst + (size_t)r * stride, s + (size_t)r * stride, (size_t)rowbytes);
    }
    glUnmapBuffer(target);
    return 0;
}

/* 绑定并（按需）更新一个 SSBO：容量够就只更新内容，不够才重建存储。
 *   src == NULL 表示只要求有 >= need 的存储（输出缓冲）。
 *   usage：输入缓冲用的 GL usage 提示。实测在 panfrost 上 usage 会显著影响
 *   显存分配策略（STREAM_DRAW 走"流式"堆，GPU 读更慢），故提供开关。 */
static void bind_buf(unsigned int *b, size_t *cap, size_t need, const void *src,
                     int for_write)
{
    unsigned int usage;

    if (!*b) {
        glGenBuffers(1, b);
        *cap = 0;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, *b);
    usage = for_write ? GL_DYNAMIC_READ : GL_STATIC_DRAW;
    if (*cap < need) {
        glBufferData(GL_SHADER_STORAGE_BUFFER, (long)need, src, usage);
        *cap = need;
    } else if (src) {
        if (!glBufferSubData) {
            glBufferData(GL_SHADER_STORAGE_BUFFER, (long)need, src, usage);
            *cap = need;
        } else {
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (long)need, src);
        }
    }
}

int oes_lut3d_gpu_frame(int in_fmt, int out_fmt,
                        const uint8_t *y,  int ys,
                        const uint8_t *u,  int us,
                        const uint8_t *v,  int vs,
                        int w, int h,
                        uint8_t *oy,  int oys,
                        uint8_t *ouv, int ouvs)
{
    size_t szY, szUV, szOY, szOUV;
    int vu, gx, gy, rc = 0;
    double t0, t_up, t_dp, t_rd;
    PFN_MakeCurrent makeCur;

    (void)v;
    (void)vs;

    if (!oes_lut3d_gpu_enabled())
        return 1;
    if (out_fmt != OES_TM_OUT_NV12)
        return 1;
    if (in_fmt == OES_TM_IN_NV12_8)
        vu = 0;
    else if (in_fmt == OES_TM_IN_NV21_8)
        vu = 1;
    else
        return 1;                        /* 10bit / 平面格式：交给 CPU 版 */

    /* 4 像素/线程 ⇒ 宽必须 4 的倍数；2 行/线程 ⇒ 高必须偶数；
     * UV/Y 的 stride 必须 4 字节对齐（着色器按 32bit 字读写）。 */
    if (w <= 0 || h <= 0 || (w & 3) || (h & 1))
        return 1;
    if ((ys & 3) || (us & 3) || (oys & 3) || (ouvs & 3))
        return 1;
    if (!y || !u || !oy || !ouv)
        return 1;

    szY   = (size_t)ys * (size_t)h;
    szUV  = (size_t)us * (size_t)(h / 2);
    szOY  = (size_t)oys * (size_t)h;
    szOUV = (size_t)ouvs * (size_t)(h / 2);

    pthread_mutex_lock(&g_lock);
    if (g_state == -1) {
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (g_state == 0) {
        g_dbg = env_flag("OES_HDR_GPU_DEBUG", 0);
        g_use_finish = env_flag("OES_HDR_GPU_FINISH", 0);
        g_state = (gpu_boot() == 0) ? 1 : -1;
        if (g_state == -1) {
            pthread_mutex_unlock(&g_lock);
            g_fails++;
            return 1;
        }
        df_pin();                        /* ★ GPU 就绪即提频（逐帧语义必需） */
    }
    /* 每帧把上下文绑到**当前线程**（同一上下文可能被别的线程用过） */
    makeCur = (PFN_MakeCurrent)gp("eglMakeCurrent");
    if (!makeCur || !makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) {
        pthread_mutex_unlock(&g_lock);
        g_fails++;
        if (++g_fail_run >= 4) {
            fprintf(stderr, "[oes_lut3d_gpu] 上下文无法绑定到本线程，永久回退 CPU\n");
            g_state = -1;
        }
        return 1;
    }

    t0 = now_s();

    bind_buf(&g_bY,   &g_capY,   szY,   y,    0);
    bind_buf(&g_bUV,  &g_capUV,  szUV,  u,    0);
    bind_buf(&g_bOY,  &g_capOY,  szOY,  NULL, 1);
    bind_buf(&g_bOUV, &g_capOUV, szOUV, NULL, 1);
    t_up = now_s();

    glUseProgram(g_prog);
    glUniform1i(glGetUniformLocation(g_prog, "u_w"), w);
    glUniform1i(glGetUniformLocation(g_prog, "u_h"), h);
    glUniform1i(glGetUniformLocation(g_prog, "u_ys"), ys);
    glUniform1i(glGetUniformLocation(g_prog, "u_uvs"), us);
    glUniform1i(glGetUniformLocation(g_prog, "u_oys"), oys);
    glUniform1i(glGetUniformLocation(g_prog, "u_ouvs"), ouvs);
    glUniform1i(glGetUniformLocation(g_prog, "u_vu"), vu);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, g_luttex);
    glUniform1i(glGetUniformLocation(g_prog, "u_lut"), 0);

    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, g_bY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, g_bUV);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, g_bOY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, g_bOUV);

    gx = (w + 63) / 64;                  /* local 16x8 × (4x2 像素) = 64x16 像素/组 */
    gy = (h + 15) / 16;
    glDispatchCompute((unsigned int)gx, (unsigned int)gy, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    /* glFinish 是**多余**的一次全队列排空：随后的 glMapBufferRange 本来就要等
     * 计算完成。实测 1080p 单帧延迟可省下约 1/4（28 ms → 21 ms）。
     * 万一某驱动在 map 时不隐式同步，可用 OES_HDR_GPU_FINISH=1 退回保守行为。 */
    if (g_use_finish)
        glFinish();
    t_dp = now_s();

    if (map_rows(g_bOY, szOY, w, oys, h, oy) != 0 ||
        map_rows(g_bOUV, szOUV, w, ouvs, h / 2, ouv) != 0)
        rc = 1;
    t_rd = now_s();

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (rc == 0) {
        g_frames++;
        g_fail_run = 0;
        g_us_total  += (unsigned long long)((t_rd - t0) * 1e6);
        g_us_upload += (unsigned long long)((t_up - t0) * 1e6);
        g_us_disp   += (unsigned long long)((t_dp - t_up) * 1e6);
        g_us_read   += (unsigned long long)((t_rd - t_dp) * 1e6);
        if (g_dbg && (g_frames % 8 == 0))
            fprintf(stderr, "[oes_lut3d_gpu] 分段均值(us)：上传 %.0f + 计算+同步 %.0f + 回读 %.0f = %.0f\n",
                    (double)g_us_upload / (double)g_frames,
                    (double)g_us_disp / (double)g_frames,
                    (double)g_us_read / (double)g_frames,
                    (double)g_us_total / (double)g_frames);
    } else {
        g_fails++;
        if (++g_fail_run >= 4) {
            fprintf(stderr, "[oes_lut3d_gpu] 连续 4 次失败，永久回退 CPU\n");
            g_state = -1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ======================================================================== */
/*        v5.3 零拷贝：输出纹理的创建 + EGL dma-buf 导出（只做一次）          */
/* ======================================================================== */
/* 尺寸变化时重建。★ 两张都是 R8：实测 stride 均为 ow，恰好对齐编码器 NM12
 * 的 plane0/plane1 布局（Y=ow×oh、交错 UV=ow×oh/2）。
 * 曾用 RG88(ow/2 × oh/2) 存 UV ⇒ stride 被驱动补齐成 2048 ≠ 1920（行错位），弃用。 */
/* 把 fd 抬到 3 以上（避免占用 stdio） */
static int lift_fd(int fd)
{
    int n;

    if (fd < 0 || fd >= 3)
        return fd;
    n = fcntl(fd, F_DUPFD, 3);
    if (n < 0)
        return fd;
    /* ⚠ 不 close 原 fd：它仍归 EGL/Mesa 所有（销毁 EGLImage 时由它关闭），
     *   我们多拿一份副本即可（最多泄漏几个小号 fd，可忽略）。 */
    return n;
}

static int zc_ensure(int ow, int oh)
{
    int ia[6], off[4], s;

    if (g_zc_fail)
        return -1;
    if (!eglCreateImageKHR_p || !eglExportDMABUFImageMESA_p ||
        !glTexStorage2D || !glBindImageTexture) {
        if (g_dbg)
            fprintf(stderr, "[oes_lut3d_gpu] 零拷贝不可用：EGL/GL 入口不全\n");
        g_zc_fail = 1;
        return -1;
    }
    if (g_zc_ready && g_zc_w == ow && g_zc_h == oh)
        return 0;                    /* 尺寸未变，纹理与 fd 可复用 */
    if (g_zc_ready && g_zc_locked) {
        /* ★ 编码器正拿着这批 dma-buf（尺寸/stride 已写进 S_FMT），
         *   此时若被别的会话（缩略图/第二路转码）要求换尺寸，绝不能重建
         *   ⇒ 直接失败，调用方回退到回读/CPU 路径。 */
        if (g_dbg)
            fprintf(stderr, "[oes_lut3d_gpu] 零拷贝池已被编码器锁定 %dx%d，"
                            "拒绝重建为 %dx%d\n", g_zc_w, g_zc_h, ow, oh);
        return -1;
    }

    /* 清理旧池 */
    for (s = 0; s < ZC_SLOTS; s++) {
        struct zc_slot *p = &g_zc[s];

        if (p->fdY  >= 0) { close(p->fdY);  p->fdY = -1; }
        if (p->fdUV >= 0) { close(p->fdUV); p->fdUV = -1; }
        if (p->texY)  { glDeleteTextures(1, &p->texY);  p->texY = 0; }
        if (p->texUV) { glDeleteTextures(1, &p->texUV); p->texUV = 0; }
        p->imgY = p->imgUV = NULL;
    }
    g_zc_ready = 0;
    g_zc_next = 0;

    ia[0] = EGL_GL_TEXTURE_LEVEL_KHR; ia[1] = 0;
    ia[2] = EGL_IMAGE_PRESERVED_KHR;  ia[3] = 0;
    ia[4] = 0x3038 /* EGL_NONE */;    ia[5] = 0;

    for (s = 0; s < ZC_SLOTS; s++) {
        struct zc_slot *p = &g_zc[s];

        /* ★ v5.3.1：必须用 immutable storage（glTexStorage2D）。
         *   用 glTexImage2D 建出来的纹理 glBindImageTexture 会返回
         *   GL_INVALID_OPERATION，image unit 实际为空 ⇒ dispatch 时
         *   panfrost 解引用空资源直接段错误（实测 100% 复现）。 */
        glGenTextures(1, &p->texY);
        glBindTexture(GL_TEXTURE_2D, p->texY);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, ow / 4, oh);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glGenTextures(1, &p->texUV);
        glBindTexture(GL_TEXTURE_2D, p->texUV);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, ow / 4, oh / 2);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        p->imgY = eglCreateImageKHR_p(g_dpy, g_ctx, EGL_GL_TEXTURE_2D_KHR,
                                      (void *)(size_t)p->texY, ia);
        p->imgUV = eglCreateImageKHR_p(g_dpy, g_ctx, EGL_GL_TEXTURE_2D_KHR,
                                       (void *)(size_t)p->texUV, ia);
        memset(off, 0, sizeof off);
        if (!p->imgY || !p->imgUV ||
            !eglExportDMABUFImageMESA_p(g_dpy, p->imgY, &p->fdY, &p->strY, off) ||
            !eglExportDMABUFImageMESA_p(g_dpy, p->imgUV, &p->fdUV, &p->strUV, off) ||
            p->fdY < 0 || p->fdUV < 0) {
            fprintf(stderr, "[oes_lut3d_gpu] 零拷贝：槽 %d 建立失败"
                            "（imgY=%p imgUV=%p fdY=%d fdUV=%d）\n",
                    s, p->imgY, p->imgUV, p->fdY, p->fdUV);
            g_zc_fail = 1;
            return -1;
        }
        /* ★★ 必须把 fd 抬到 3 以上：mediasrv 的 0/1/2 是 stdin/stdout/stderr，
         *   EGL 恰好分到 fd=0 时，把它当 dma-buf 提交给内核会得到 EBADF /
         *   错误对象（实测首帧 QBUF 失败后整条链卡死）。 */
        p->fdY  = lift_fd(p->fdY);
        p->fdUV = lift_fd(p->fdUV);
    }
    /* ★ v5.3.1 关键自检：真正把 image unit 绑一次并读错误码。
     *   这是整个零拷贝路径的**唯一准入条件** —— 只要 image 绑不上，
     *   dispatch 就会让 panfrost 崩（历史上 mediasrv 卡死 275s 即此）。
     *   自检不通过就永久关闭 zc，调用方走回读/CPU，绝不冒险进入崩溃路径。 */
    if (glGetError) {
        unsigned int e;

        (void)glGetError();
        glBindImageTexture(4, g_zc[0].texY, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
        e = glGetError();
        if (e != 0) {
            fprintf(stderr, "[oes_lut3d_gpu] ✗ 零拷贝自检失败："
                            "glBindImageTexture 返回 0x%x ⇒ 禁用零拷贝\n", e);
            g_zc_fail = 1;
            return -1;
        }
    }
    g_zc_w = ow; g_zc_h = oh; g_zc_ready = 1;
    fprintf(stderr, "[oes_lut3d_gpu] ★ 零拷贝就绪 %dx%d ×%d 槽："
                    "stride Y=%d UV=%d（fd %d/%d …）\n",
            ow, oh, ZC_SLOTS, g_zc[0].strY, g_zc[0].strUV,
            g_zc[0].fdY, g_zc[0].fdUV);
    return 0;
}

/* ======================================================================== */
/*             ★ v5.3：一站式（足迹重采样 + 色调映射）单帧转换                */
/* ======================================================================== */
/* 输入 iw×ih 的 8bit nv21/nv12（Y + 交织 UV），输出 ow×oh 的 nv12。
 * 语义：tonemap 在**输出**像素上做（与 CPU 链"先缩后 tonemap"一致），
 *       色度按输出 2×2 块求均值（与 SH_TONEMAP_TEX 一致）。
 * 返回 0=已用 GPU 完成；非 0=本帧未处理，调用方必须回退 CPU 路径。 */
int oes_lut3d_gpu_frame_scale(int in_fmt, int out_fmt,
                              const uint8_t *y,  int ys,
                              const uint8_t *u,  int us,
                              const uint8_t *v,  int vs,
                              int iw, int ih,
                              uint8_t *oy,  int oys,
                              uint8_t *ouv, int ouvs,
                              int ow, int oh)
{
    size_t szY, szUV, szOY, szOUV;
    int vu, gx, gy, rc = 0;
    double t0, t_up, t_dp, t_rd;
    PFN_MakeCurrent makeCur;

    (void)v;
    (void)vs;

    if (!oes_lut3d_gpu_enabled())
        return 1;
    if (out_fmt != OES_TM_OUT_NV12)
        return 1;
    if (in_fmt == OES_TM_IN_NV12_8)
        vu = 0;
    else if (in_fmt == OES_TM_IN_NV21_8)
        vu = 1;
    else
        return 1;
    /* 4 像素/线程 ⇒ 输出宽必须 4 的倍数；2 行/线程 ⇒ 输出高必须偶数；
     * 输入/输出 stride 必须 4 字节对齐（着色器按 32bit 字读写）。 */
    if (iw <= 0 || ih <= 0 || ow <= 0 || oh <= 0)
        return 1;
    if ((ow & 3) || (oh & 1) || (iw & 1) || (ih & 1))
        return 1;
    if ((ys & 3) || (us & 3) || (oys & 3) || (ouvs & 3))
        return 1;
    if (!y || !u || !oy || !ouv)
        return 1;

    szY   = (size_t)ys * (size_t)ih;
    szUV  = (size_t)us * (size_t)(ih / 2);
    szOY  = (size_t)oys * (size_t)oh;
    szOUV = (size_t)ouvs * (size_t)(oh / 2);

    pthread_mutex_lock(&g_lock);
    if (g_state == -1 || !g_prog_sc) {
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (g_state == 0) {
        g_dbg = env_flag("OES_HDR_GPU_DEBUG", 0);
        g_use_finish = env_flag("OES_HDR_GPU_FINISH", 0);
        g_state = (gpu_boot() == 0) ? 1 : -1;
        if (g_state == -1 || !g_prog_sc) {
            pthread_mutex_unlock(&g_lock);
            g_fails++;
            return 1;
        }
        df_pin();
    }
    makeCur = (PFN_MakeCurrent)gp("eglMakeCurrent");
    if (!makeCur || !makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) {
        pthread_mutex_unlock(&g_lock);
        g_fails++;
        return 1;
    }

    t0 = now_s();

    bind_buf(&g_bY,   &g_capY,   szY,   y,    0);
    bind_buf(&g_bUV,  &g_capUV,  szUV,  u,    0);
    bind_buf(&g_bOY,  &g_capOY,  szOY,  NULL, 1);
    bind_buf(&g_bOUV, &g_capOUV, szOUV, NULL, 1);
    t_up = now_s();

    glUseProgram(g_prog_sc);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_iw"), iw);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ih"), ih);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ow"), ow);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_oh"), oh);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ys"), ys);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_uvs"), us);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_oys"), oys);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ouvs"), ouvs);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_vu"), vu);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, g_luttex);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_lut"), 0);

    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, g_bY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, g_bUV);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, g_bOY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, g_bOUV);

    gx = (ow + 63) / 64;                 /* 局部 16×8 × (4×2 像素) = 64×16 像素/组 */
    gy = (oh + 15) / 16;
    glDispatchCompute((unsigned int)gx, (unsigned int)gy, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    if (g_use_finish)
        glFinish();
    t_dp = now_s();

    if (map_rows(g_bOY, szOY, ow, oys, oh, oy) != 0 ||
        map_rows(g_bOUV, szOUV, ow, ouvs, oh / 2, ouv) != 0)
        rc = 1;
    t_rd = now_s();

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (rc == 0) {
        g_frames++;
        g_fail_run = 0;
        g_us_total  += (unsigned long long)((t_rd - t0) * 1e6);
        g_us_upload += (unsigned long long)((t_up - t0) * 1e6);
        g_us_disp   += (unsigned long long)((t_dp - t_up) * 1e6);
        g_us_read   += (unsigned long long)((t_rd - t_dp) * 1e6);
        if (g_dbg && (g_frames % 8 == 0))
            fprintf(stderr, "[oes_lut3d_gpu] 融合分段均值(us)：上传 %.0f + 计算+同步 %.0f + 回读 %.0f = %.0f\n",
                    (double)g_us_upload / (double)g_frames,
                    (double)g_us_disp / (double)g_frames,
                    (double)g_us_read / (double)g_frames,
                    (double)g_us_total / (double)g_frames);
    } else {
        g_fails++;
        if (++g_fail_run >= 4) {
            fprintf(stderr, "[oes_lut3d_gpu] 融合路径连续 4 次失败，永久回退\n");
            g_state = -1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ======================================================================== */
/*   ★ v5.3 零拷贝：一站式 + 结果直接导出 dma-buf（**无回读**）              */
/* ======================================================================== */
/* 与 oes_lut3d_gpu_frame_scale 的差别：
 *   ① 输出写两张 R8 纹理（Y=ow×oh、交错 UV=ow×oh/2），不再写 SSBO；
 *   ② dispatch 后**不 map 回读**，而是把纹理导出的 dma-buf fd 交给调用方
 *      （编码器可用 V4L2_MEMORY_DMABUF 直接引用，实测 REQBUFS/QBUF 均通过）。
 * 省掉：GPU 回读 7.3ms/帧 + 编码器上传 memcpy。
 *
 * 返回 0=成功（*oy_fd / *ouv_fd 有效）；非 0=本帧未处理，调用方必须回退。
 * ⚠ fd 所有权：由本模块持有并复用，调用方**不要 close**。 */
int oes_lut3d_gpu_frame_scale_dmabuf(int in_fmt,
                                     const uint8_t *y,  int ys,
                                     const uint8_t *u,  int us,
                                     int iw, int ih,
                                     int ow, int oh,
                                     int *oy_fd,  int *oy_stride,
                                     int *ouv_fd, int *ouv_stride)
{
    size_t szY, szUV;
    int vu, gx, gy, rc = 0;
    unsigned int cur = 0;
    double t0, t_up, t_dp;
    PFN_MakeCurrent makeCur;

    if (!oes_lut3d_gpu_enabled() || g_zc_fail) {
        fprintf(stderr, "[zc] gate0 enabled=%d zc_fail=%d\n",
                oes_lut3d_gpu_enabled(), g_zc_fail);
        return 1;
    }
    if (in_fmt == OES_TM_IN_NV12_8)
        vu = 0;
    else if (in_fmt == OES_TM_IN_NV21_8)
        vu = 1;
    else
        return 1;
    if (iw <= 0 || ih <= 0 || ow <= 0 || oh <= 0)
        return 1;
    if ((ow & 3) || (oh & 1) || (iw & 1) || (ih & 1))
        return 1;
    if ((ys & 3) || (us & 3))
        return 1;
    if (!y || !u || !oy_fd || !ouv_fd)
        return 1;

    szY  = (size_t)ys * (size_t)ih;
    szUV = (size_t)us * (size_t)(ih / 2);

    pthread_mutex_lock(&g_lock);
    /* ⚠ 顺序很关键：g_state==0 表示"尚未初始化"，此时 g_prog_sc 必然为 0，
     *   若在此处一并判定会把"还没初始化"误判成"不可用"，导致永不 boot。 */
    if (g_state == -1) {
        fprintf(stderr, "[zc] gate1 已放弃 g_state=-1\n");
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (g_state == 0) {
        g_dbg = env_flag("OES_HDR_GPU_DEBUG", 0);
        g_use_finish = env_flag("OES_HDR_GPU_FINISH", 0);
        g_state = (gpu_boot() == 0) ? 1 : -1;
        if (g_state == -1) {
            fprintf(stderr, "[zc] gate2 gpu_boot 失败\n");
            pthread_mutex_unlock(&g_lock);
            g_fails++;
            return 1;
        }
        df_pin();
    }
    if (!g_prog_sc) {                  /* boot 之后仍无一站式程序 ⇒ 本路径不可用 */
        fprintf(stderr, "[zc] gate2b 无一站式程序 prog_sc=%u\n", g_prog_sc);
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    makeCur = (PFN_MakeCurrent)gp("eglMakeCurrent");
    if (!makeCur || !makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) {
        fprintf(stderr, "[zc] gate3 eglMakeCurrent 失败\n");
        pthread_mutex_unlock(&g_lock);
        g_fails++;
        return 1;
    }

    /* ★ 纹理与 dma-buf 就绪（只在尺寸变化时重建） */
    if (zc_ensure(ow, oh) != 0) {
        fprintf(stderr, "[zc] gate4 zc_ensure 失败\n");
        makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    if (g_dbg)
        fprintf(stderr, "[zc] A 上传前 szY=%zu szUV=%zu ys=%d us=%d\n", szY, szUV, ys, us);
    t0 = now_s();
    bind_buf(&g_bY,  &g_capY,  szY,  y, 0);
    bind_buf(&g_bUV, &g_capUV, szUV, u, 0);
    t_up = now_s();
    if (g_dbg)
        fprintf(stderr, "[zc] B 上传完成\n");

    glUseProgram(g_prog_sc);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_iw"), iw);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ih"), ih);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ow"), ow);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_oh"), oh);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ys"), ys);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_uvs"), us);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_oys"), ow);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_ouvs"), ow);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_vu"), vu);
    /* 诊断开关：OES_ZC_TEXOUT=0 ⇒ 只写 SSBO（不碰 image），用于二分定位崩溃点 */
    {
        const char *tv = getenv("OES_ZC_TEXOUT");

        glUniform1i(glGetUniformLocation(g_prog_sc, "u_texout"),
                    (tv && tv[0] == '0') ? 0 : 1);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_3D, g_luttex);
    glUniform1i(glGetUniformLocation(g_prog_sc, "u_lut"), 0);

    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, g_bY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, g_bUV);
    /* ★ v5.3.2：shader 里 binding 2/3（OutY/OutUV）即便 u_texout=1 不写，
     *   也**必须绑上有效缓冲**。实测：留空时 panfrost 在准备 job 阶段
     *   遍历 SSBO 描述符会解引用空指针（x1=0，崩在 libgallium 内），
     *   mediasrv 里表现为转码卡死。绑一个 4KB 占位缓冲即可。 */
    if (!g_bPad) {
        if (glGenBuffers && glBufferData) {
            glGenBuffers(1, &g_bPad);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, g_bPad);
            glBufferData(GL_SHADER_STORAGE_BUFFER, 4096, NULL, GL_DYNAMIC_READ);
        }
    }
    if (g_bPad) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, g_bPad);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, g_bPad);
    }
    /* ★ 输出改为图像（binding 4=Y, 5=UV）。按帧序轮转槽位：
     *   编码器同时持有多个缓冲，轮转可避免"写新帧时编码器还在读旧缓冲"。 */
    {
        struct zc_slot *p = &g_zc[g_zc_next];

        if (g_dbg)
            fprintf(stderr, "[zc] D 绑图像 slot=%u texY=%u texUV=%u\n",
                    g_zc_next, p->texY, p->texUV);
        glBindImageTexture(4, p->texY,  0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
        glBindImageTexture(5, p->texUV, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
        cur = g_zc_next;
        /* ★ 最后一个槽位（ZC_SLOTS-1）**不参与轮转**，留给编码器侧
         *   "GPU 没供给帧时把 CPU 帧拷进去"的回退路径，避免与 GPU 抢。 */
        g_zc_next = (g_zc_next + 1) % (ZC_SLOTS - 1);
    }
    gx = (ow + 63) / 64;
    gy = (oh + 15) / 16;
    if (g_dbg)
        fprintf(stderr, "[zc] E dispatch %dx%d\n", gx, gy);

    glDispatchCompute((unsigned int)gx, (unsigned int)gy, 1);
    if (g_dbg)
        fprintf(stderr, "[zc] F dispatch ok, barrier\n");
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT_EXT | GL_TEXTURE_IMAGE_BARRIER_BIT);
    t_dp = now_s();
    if (g_dbg)
        fprintf(stderr, "[zc] G barrier ok\n");

    /* 解绑图像，避免纹理被后续帧误写 */
    glBindImageTexture(4, 0, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
    glBindImageTexture(5, 0, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);

    *oy_fd      = g_zc[cur].fdY;   *oy_stride  = g_zc[cur].strY;
    *ouv_fd     = g_zc[cur].fdUV;  *ouv_stride = g_zc[cur].strUV;
    if (g_dbg)
        fprintf(stderr, "[zc] H 返回 fdY=%d fdUV=%d stride=%d/%d\n",
                *oy_fd, *ouv_fd, *oy_stride, *ouv_stride);

    makeCur(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (rc == 0) {
        zc_push((int)cur);
        g_frames++;
        g_fail_run = 0;
        g_us_total  += (unsigned long long)((t_dp - t0) * 1e6);
        g_us_upload += (unsigned long long)((t_up - t0) * 1e6);
        g_us_disp   += (unsigned long long)((t_dp - t_up) * 1e6);
        /* 零拷贝路径**没有回读**，该项恒为 0（统计时便于对比） */
        if (g_dbg && (g_frames % 8 == 0))
            fprintf(stderr, "[oes_lut3d_gpu] 零拷贝分段均值(us)：上传 %.0f + 计算 %.0f"
                            " + 回读 0（免回读） = %.0f\n",
                    (double)g_us_upload / (double)g_frames,
                    (double)g_us_disp   / (double)g_frames,
                    (double)g_us_total  / (double)g_frames);
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int oes_lut3d_gpu_dmabuf_ready(void)
{
    return (!g_zc_fail && g_zc_ready) ? 1 : 0;
}

/* ---- FIFO：GPU 写完 ⇒ 编码器取用 ---- */
static void zc_push(int slot)
{
    pthread_mutex_lock(&g_fifo_lock);
    if (g_fifo_n >= ZC_FIFO) {                 /* 满：丢最旧，保持顺序 */
        g_fifo_h = (g_fifo_h + 1) % ZC_FIFO;
        g_fifo_n--;
    }
    g_fifo[(g_fifo_h + g_fifo_n) % ZC_FIFO] = slot;
    g_fifo_n++;
    pthread_mutex_unlock(&g_fifo_lock);
}

/* ★ 编码器侧（oes_enc_fix）在 S_FMT 时调用：提前把纹理池与 dma-buf 建好。
 *   返回 0 表示可用，并把纹理 stride 与槽位数回给调用方（用于对齐
 *   bytesperline 与 REQBUFS count）；非 0 = 本进程不能用零拷贝。 */
int oes_lut3d_gpu_zc_reserve(int ow, int oh, int want, int *stride, int *slots)
{
    if (ow <= 0 || oh <= 0 || (ow & 3) || (oh & 1))
        return -1;
    if (!oes_lut3d_gpu_enabled())
        return -2;
    if (g_zc_fail)
        return -3;
    pthread_mutex_lock(&g_lock);
    if (g_state == 0) {
        g_dbg = env_flag("OES_HDR_GPU_DEBUG", 0);
        g_use_finish = env_flag("OES_HDR_GPU_FINISH", 0);
        g_state = (gpu_boot() == 0) ? 1 : -1;
        if (g_state == 1)
            df_pin();
    }
    if (g_state != 1) {
        pthread_mutex_unlock(&g_lock);
        return -4;
    }
    /* ★★ 关键：本函数是从编码器 shim 的 ioctl 里调进来的，此刻**没有**
     *   EGL 上下文是 current 的（帧函数路径才会先 makeCurrent）。
     *   没有 current context ⇒ glGenTextures / eglCreateImageKHR 全部失败
     *   （实测 mediasrv 里 imgY=(nil)），所以这里必须自己 makeCurrent。 */
    {
        PFN_MakeCurrent mk = (PFN_MakeCurrent)gp("eglMakeCurrent");
        int rc;

        if (mk)
            mk(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx);
        g_zc_locked = 1;             /* 先锁，避免与别的会话抢池 */
        rc = zc_ensure(ow, oh);
        /*
         * ★★ 实测：这里**不能** makeCurrent(EGL_NO_CONTEXT) 释放！
         *   在本机 Mesa(gallium 25.0.7/panfrost) 上，把刚建好 EGLImage 的
         *   上下文解绑后，下一次重新 makeCurrent 再对同一纹理做 image store，
         *   会在 libgallium 内解引用空指针崩溃（PC 落在 libgallium，
         *   si_addr=0x438）。⇒ 保持上下文为 current，由帧函数继续使用。
         *   （帧函数本身每帧都会 makeCurrent，重复调用无害。）
         */
        if (rc != 0) {
            pthread_mutex_unlock(&g_lock);
            return -5;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (stride) *stride = g_zc[0].strY;
    if (slots)  *slots  = ZC_SLOTS - 1;   /* 末槽留给 CPU 回退，不参与 GPU 轮转 */
    return 0;
}

/* ★ CPU 回退专用槽位（末槽）：GPU 没供给帧时，编码器 shim 把 CPU 侧
 *   帧数据拷进它的 dma-buf 映射再提交。不属于 FIFO，不会与 GPU 轮转冲突。 */
int oes_lut3d_gpu_zc_cpu_slot(int *fdY, int *fdUV, int *stride)
{
    struct zc_slot *p = &g_zc[ZC_SLOTS - 1];

    if (!g_zc_ready || g_zc_fail || p->fdY < 0 || p->fdUV < 0)
        return 1;
    if (fdY)     *fdY     = p->fdY;
    if (fdUV)    *fdUV    = p->fdUV;
    if (stride)  *stride  = p->strY;
    return 0;
}

/* 编码器关闭/放弃零拷贝时解锁（此后池可再被别的尺寸复用）。 */
void oes_lut3d_gpu_zc_release(void)
{
    g_zc_locked = 0;
    g_fifo_n = 0;
    g_fifo_h = 0;
}

/* 当前池的几何（供调用方判断"我要的尺寸是否就是池尺寸"）。 */
void oes_lut3d_gpu_zc_geom(int *w, int *h, int *stride)
{
    if (w)      *w      = g_zc_ready ? g_zc_w : 0;
    if (h)      *h      = g_zc_ready ? g_zc_h : 0;
    if (stride) *stride = g_zc_ready ? g_zc[0].strY : 0;
}

/* ★ 编码器侧在 QBUF 时调用：取一个 GPU 已写完的槽位。
 *   返回 0 且 fdY / fdUV 有效；非 0 = 当前没有可用的零拷贝帧（应回退）。 */
int oes_lut3d_gpu_zc_take(int *fdY, int *fdUV, int *strideY, int *strideUV)
{
    int s;

    if (!g_zc_ready || g_zc_fail)
        return 1;
    pthread_mutex_lock(&g_fifo_lock);
    if (g_fifo_n <= 0) {
        pthread_mutex_unlock(&g_fifo_lock);
        return 2;
    }
    s = g_fifo[g_fifo_h];
    g_fifo_h = (g_fifo_h + 1) % ZC_FIFO;
    g_fifo_n--;
    pthread_mutex_unlock(&g_fifo_lock);

    if (s < 0 || s >= ZC_SLOTS)
        return 3;
    if (fdY)      *fdY      = g_zc[s].fdY;
    if (fdUV)     *fdUV     = g_zc[s].fdUV;
    if (strideY)  *strideY  = g_zc[s].strY;
    if (strideUV) *strideUV = g_zc[s].strUV;
    return 0;
}
