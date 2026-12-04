/*
 * oes_lut3d_gpu.h —— OES 3D LUT 色调映射的 GPU（GLES 3.1 compute）后端
 *
 * 定位：给 oes_hdr_fix.so 的 buffersink 钩子提供一条与 CPU 版
 *       oes_lut3d_frame[_mt]() **参数语义完全一致**的 GPU 路径，
 *       使 mediasrv 的 HDR→SDR 色调映射真正跑在 Mali-G52 上。
 *
 * 设计要点：
 *   - 进程内**唯一** EGL surfaceless 上下文 + 一把互斥锁；每帧
 *     makeCurrent → dispatch → 回读 → release（EGL_NO_CONTEXT），
 *     因此可以被多个转码线程安全调用。
 *   - 全部 EGL/GLES 入口走 dlopen + eglGetProcAddress（零开发头文件），
 *     只用运行时；初始化失败一律**返回失败让调用方回退 CPU**，绝不 exit。
 *   - LUT 用 RGBA16F 3D 纹理 + 硬件三线性（v5.0.2 实测的最佳路径）。
 *   - 只支持 8bit NV12 / NV21 输入（mediasrv 的 sink 帧实际就是这两种）；
 *     其他格式一律返回非 0，由调用方回退 CPU 版。
 */
#ifndef OES_LUT3D_GPU_H
#define OES_LUT3D_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * GPU 单帧转换。参数语义与 oes_lut3d_frame() 完全一致。
 * 返回 0  = 已用 GPU 完成转换；
 * 返回非 0 = 本帧未处理（不支持的格式 / GPU 不可用 / 出错），
 *            **调用方必须回退 CPU 路径**，且不得认为输出缓冲有效。
 */
int oes_lut3d_gpu_frame(int in_fmt, int out_fmt,
                        const uint8_t *y,  int ys,
                        const uint8_t *u,  int us,
                        const uint8_t *v,  int vs,
                        int w, int h,
                        uint8_t *oy,  int oys,
                        uint8_t *ouv, int ouvs);

/* ★ v5.3 一站式单帧转换：输入 iw×ih 的 8bit nv12/nv21，输出 ow×oh 的 nv12，
 *   同一趟 GPU pass 内完成「足迹重采样（缩放）+ 3D LUT 色调映射」。
 *   用于替掉 CPU 滤镜链（format=yuv420p + zscale/scale）。
 *   返回 0 = GPU 已完成；非 0 = 本帧未处理，**调用方必须回退 CPU 路径**。 */
/* ★ v5.3 零拷贝：一站式 + 结果直接导出 dma-buf（无回读，给编码器 DMABUF 用）。
 * 返回 0=成功，*oy_fd / *ouv_fd 为 Y / 交错UV 两平面的 dma-buf fd（stride 均为 ow）。
 * ⚠ fd 由本模块持有并复用，调用方**不要 close**。 */
int oes_lut3d_gpu_frame_scale_dmabuf(int in_fmt,
                                     const uint8_t *y,  int ys,
                                     const uint8_t *u,  int us,
                                     int iw, int ih,
                                     int ow, int oh,
                                     int *oy_fd,  int *oy_stride,
                                     int *ouv_fd, int *ouv_stride);
int oes_lut3d_gpu_dmabuf_ready(void);

/* ★ v5.3 零拷贝对接（给编码器 shim oes_enc_fix 用）
 *   reserve —— 编码器 S_FMT 时预约纹理池并建好 dma-buf（可能触发 GPU boot）。
 *              返回 0：可用，*stride=纹理行距（编码器应把 bytesperline 对齐到它）、
 *              *slots=池深（REQBUFS count 不应超过它）。
 *   take    —— 编码器 QBUF 时取一个「GPU 已写完」的槽位 dma-buf。
 *              返回非 0：当前没有可用零拷贝帧，调用方**必须回退**到 CPU 拷贝。 */
int oes_lut3d_gpu_zc_reserve(int ow, int oh, int want, int *stride, int *slots);
int oes_lut3d_gpu_zc_take(int *fdY, int *fdUV, int *strideY, int *strideUV);
void oes_lut3d_gpu_zc_release(void);
void oes_lut3d_gpu_zc_geom(int *w, int *h, int *stride);
int  oes_lut3d_gpu_zc_cpu_slot(int *fdY, int *fdUV, int *stride);

int oes_lut3d_gpu_frame_scale(int in_fmt, int out_fmt,
                              const uint8_t *y,  int ys,
                              const uint8_t *u,  int us,
                              const uint8_t *v,  int vs,
                              int iw, int ih,
                              uint8_t *oy,  int oys,
                              uint8_t *ouv, int ouvs,
                              int ow, int oh);

/* 是否允许使用 GPU（读环境变量 OES_HDR_GPU，默认 1）。 */
int oes_lut3d_gpu_enabled(void);

/* ★ v5.3：一次性 GPU 可用性自检（含 GPU boot）。返回 0 = 可用。
 *   供 oes_hdr_fix 在**改图之前**判定能否把 CPU 缩放删掉交给 GPU。
 *   结果缓存；失败返回非 0，调用方必须走 CPU 缩放路径。 */
int oes_lut3d_gpu_probe(void);

/* ★ v2.7：色调映射会话结束钩子。
 *   GPU 就绪时会把 devfreq 的 min_freq 钉到 max_freq（逐帧语义下
 *   simple_ondemand 来不及升频，实测 22ms -> 9.6ms/帧）；转码会话
 *   结束（滤镜图释放）时由 oes_hdr_fix 调用本函数恢复原值。
 *   重复调用安全；未钉频时为空操作。进程退出时也会自动恢复。 */
void oes_lut3d_gpu_idle(void);

/* 累计统计（供日志/自检）：成功帧数、失败帧数、累计 GPU 耗时（微秒）。 */
void oes_lut3d_gpu_stats(unsigned long *frames, unsigned long *fails,
                         unsigned long long *us_total);

const char *oes_lut3d_gpu_version(void);

#ifdef __cplusplus
}
#endif
#endif /* OES_LUT3D_GPU_H */
