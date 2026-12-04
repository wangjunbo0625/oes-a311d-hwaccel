/*
 * oes_tm.h —— OES 自研 NEON HDR10→SDR 色调映射内核（公开接口）
 *
 * 定位：把 HDR10（PQ / BT.2020 / 10bit YCbCr NCL）转成
 *       SDR（BT.1886 / BT.709 / 8bit YCbCr）。
 *       纯整数 + 预计算 LUT + NEON，无任何第三方依赖。
 *
 * 实测（A311D 单线程 1080p）：109 fps；标量参考同一结果逐像素零差异。
 *
 * 版权/来源：本项目自研（2026-10-12）。
 */
#ifndef OES_TM_H
#define OES_TM_H

#include <stdint.h>

/* ---- 输入像素格式 ---- */
#define OES_TM_IN_YUV420P10LE  0   /* Y/U/V 三平面，每样本 16bit（低 10bit 有效） */
#define OES_TM_IN_P010LE       1   /* Y 平面 16bit；UV 交织 16bit（同一平面） */
/* 8bit 输入：值按 <<2 视作 10bit PQ 码（与 ffmpeg 的 NV21->P010 提升等价）。
 * 当前 mediasrv 链路解码侧给的就是 8bit，故此路径是主力。 */
#define OES_TM_IN_NV12_8       2   /* Y 平面 8bit + UV 交织 8bit（U 在前） */
#define OES_TM_IN_NV21_8       3   /* Y 平面 8bit + UV 交织 8bit（V 在前） */
#define OES_TM_IN_YUV420P_8    4   /* Y/U/V 三平面 8bit */

/* ---- 输出像素格式 ---- */
#define OES_TM_OUT_NV12        0   /* Y 平面 8bit + UV 交织 8bit */
#define OES_TM_OUT_YUV420P     1   /* Y/U/V 三平面 8bit */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 建立查找表（幂等，可并发安全调用；首次调用做初始化）。
 * 返回 0 = 成功。
 */
int oes_tm_init(void);

/*
 * 单帧转换（单线程）。
 *
 * in_fmt / out_fmt : 见上面的 OES_TM_IN_* / OES_TM_OUT_*
 * y,u,v            : 输入平面基址。
 *                    - P010LE   ：u = UV 交织平面（16bit），v 传 NULL 忽略
 *                    - NV12/NV21：u = UV 交织平面（8bit），v 传 NULL 忽略
 *                    - 其余     ：u = U 平面，v = V 平面
 * ys,us,vs         : 各输入平面"每行起始到下一行起始"的字节跨度（可含 padding）。
 * w,h              : 图像像素尺寸（须为偶数）。
 * oy,ouv           : 输出平面基址；oys/ouvs 为对应跨度。
 *                    out_fmt == NV12 时 ouv 是交织 UV 平面（给足 ouvs*h/2 字节）；
 *                    YUV420P 时 ouv 为 U 平面，V 平面紧随其后
 *                    （ouv + ouvs*(h/2)）⇒ **必须给足 ouvs*h 字节**。
 *
 * 约定：本函数不做任何内存分配，不抛异常，不会越界写。
 */
void oes_tm_frame(int in_fmt, int out_fmt,
                  const uint8_t *y,  int ys,
                  const uint8_t *u,  int us,
                  const uint8_t *v,  int vs,
                  int w, int h,
                  uint8_t *oy,  int oys,
                  uint8_t *ouv, int ouvs);

/*
 * 多帧连续转换（多线程分片，行数为粒度）。
 * 参数同 oes_tm_frame；线程数由 oes_tm_set_threads() 决定（默认 = 2）。
 */
void oes_tm_frame_mt(int in_fmt, int out_fmt,
                     const uint8_t *y,  int ys,
                     const uint8_t *u,  int us,
                     const uint8_t *v,  int vs,
                     int w, int h,
                     uint8_t *oy,  int oys,
                     uint8_t *ouv, int ouvs);

/* 设置内部工作线程数（1..8），返回实际生效值。 */
int  oes_tm_set_threads(int n);

/*
 * 设置内容峰值亮度（nit），用于把 HDR 峰值映射到 SDR 100nit 白点。
 * 默认 1000。可来自容器元数据 max-cll / max-fall，或环境变量 OES_HDR_PEAK。
 * 必须在 oes_tm_init() 之前调用（或调用后 oes_tm_rebuild()）。
 * 返回实际采用值。
 */
int  oes_tm_set_peak(int nits);

/* 峰值变更后重建表（幂等；未变更则无操作）。 */
void oes_tm_rebuild(void);

/* 版本串，便于日志。 */
const char *oes_tm_version(void);

#ifdef __cplusplus
}
#endif
#endif /* OES_TM_H */
