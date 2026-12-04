/*
 * oes_lut3d.h —— OES 3D LUT 色调映射引擎（公开接口）
 *
 * 定位：用一张预烘焙的 3D LUT 把 HDR10(PQ/BT.2020) 精确映射到 SDR(BT.709)。
 *
 * 与 oes_tm（解析式内核）的关系与取舍：
 *   oes_tm   : Y 走 1D 传输曲线、色度走 2020->709 矩阵 + 亮度缩放。
 *             极快（1080p 单线程 ~100 fps），但**无法复刻 RGB 域的 tonemap** ——
 *             ffmpeg 的 hable 是在线性光 RGB 上压缩再重新合成 Y，
 *             而 1D 亮度曲线对高饱和像素必然偏离（实测 PSNR 仅 14 dB）。
 *   oes_lut3d: 在 RGB 域查表，能逐色逼近参考链（含色域映射与去饱和），
 *             代价是每像素 8 个角点的内存访问，速度约为解析式的 1/3~1/2。
 *
 * 输入：8bit NV12 / NV21 / YUV420P（PQ 编码、BT.2020、TV range）
 * 输出：8bit NV12 / YUV420P（BT.709、TV range）
 */
#ifndef OES_LUT3D_H
#define OES_LUT3D_H

#include <stdint.h>
#include "oes_tm.h"          /* 复用 OES_TM_IN_* / OES_TM_OUT_* 常量 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化（幂等）。返回 0 成功。 */
int oes_lut3d_init(void);

/*
 * 从文件加载外部 LUT。
 *   - .bin : 本引擎的二进制格式（uint32 边长 + uint16 三元组数组，小端）
 *   - .cube: IRIDAS/Resolve 文本格式（LUT_3D_SIZE n，读前 n^3 行）
 * 返回 0 成功，非 0 失败（失败时保留原表）。
 */
int oes_lut3d_load(const char *path);

/* 恢复为编译内置表。 */
void oes_lut3d_use_builtin(void);

/* 当前网格边长（0 = 未初始化）。 */
int oes_lut3d_size(void);

/* 当前表来源描述。 */
const char *oes_lut3d_source(void);

/* ★ v2.6：把当前生效的 Q16 表暴露给 GPU 后端（oes_lut3d_gpu.c）复用，
 *   避免 33^3 表在同一个 .so 里出现两份。返回 NULL 表示未初始化。
 *   返回的指针在整个进程生命周期内有效（换表会释放旧表，调用方不得长期持有）。 */
const unsigned short *oes_lut3d_table(int *n_out);

const char *oes_lut3d_version(void);

/*
 * 单帧转换。参数语义与 oes_tm_frame() 完全一致。
 * 不做内存分配、不抛异常、不越界写。
 */
void oes_lut3d_frame(int in_fmt, int out_fmt,
                     const uint8_t *y,  int ys,
                     const uint8_t *u,  int us,
                     const uint8_t *v,  int vs,
                     int w, int h,
                     uint8_t *oy,  int oys,
                     uint8_t *ouv, int ouvs);

/* 多线程版本（行分片）；线程数 1..8。 */
void oes_lut3d_frame_mt(int in_fmt, int out_fmt,
                        const uint8_t *y,  int ys,
                        const uint8_t *u,  int us,
                        const uint8_t *v,  int vs,
                        int w, int h,
                        uint8_t *oy,  int oys,
                        uint8_t *ouv, int ouvs);
int  oes_lut3d_set_threads(int n);

#ifdef __cplusplus
}
#endif
#endif /* OES_LUT3D_H */
