/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_amvenc.h - A311D /dev/amvenc_avc 原生用户态编码会话
 *
 * 直接按厂商驱动源码的语义下发 ioctl，不依赖 Amlogic 的 libvpcodec
 * （该库对 P 帧的状态判定有 bug，且不便随包分发）。
 *
 * 典型用法：
 *     struct oes_amvenc *e;
 *     if (oes_amvenc_open(&e, 640, 480, 26)) { ... }
 *     oes_amvenc_spspps(e);                       // 取 SPS/PPS（可选，encode 会按需自动取）
 *     n = oes_amvenc_encode(e, y, ys, uv, uvs, AMVENC_FMT_NV12, 1, buf, sizeof(buf), &key);
 *     n = oes_amvenc_encode(e, y, ys, uv, uvs, AMVENC_FMT_NV12, 0, buf, sizeof(buf), &key);
 *     oes_amvenc_close(e);
 */
#ifndef _OES_AMVENC_H_
#define _OES_AMVENC_H_

#include <stddef.h>
#include <stdint.h>

struct oes_amvenc;

/*
 * 打开会话并完成 CONFIG_INIT。
 * width/height 必须是编码器真实宽高（内部会按 ALIGN32(w) / ALIGN16(h) 铺缓冲）。
 * qp 为初始量化步长，0 表示使用 26。
 * 返回 0 成功；负值为 -errno。
 */
int  oes_amvenc_open(struct oes_amvenc **out, int width, int height, int qp);

/* 关闭会话。⚠️ 厂商驱动的 release 路径存在缺陷（见交付文档），
 *    调用方应在进程退出前尽快再次调用本函数并观察 dmesg。 */
void oes_amvenc_close(struct oes_amvenc *e);

/* 取 SPS/PPS（幂等）。返回 SPS+PPS 总字节数，失败返回负值。 */
int  oes_amvenc_spspps(struct oes_amvenc *e);

/* 调整量化步长（守护进程做码率控制用）。范围会被夹到 [12, 48]。 */
void oes_amvenc_set_qp(struct oes_amvenc *e, int qp);

/* 会话信息 */
int  oes_amvenc_canvas_w(const struct oes_amvenc *e);   /* ALIGN32(width) */
int  oes_amvenc_align_h(const struct oes_amvenc *e);    /* ALIGN16(height) */
size_t oes_amvenc_input_size(const struct oes_amvenc *e); /* canvas_w * ALIGN16(h) * 3/2 */

/*
 * 编码一帧。
 *   fmt     : AMVENC_FMT_NV12 / NV21 / YUV420
 *   idr     : 非 0 表示请求 IDR（关键帧）
 *   y, uv   : 原始帧平面指针（uv 对 YUV420 是 U 平面，V 平面由 stride 推出）
 *   out/outcap: 输出缓冲；IDR 时自动前置 SPS/PPS
 *   is_key  : 出参，1 = 本帧含 IDR
 * 返回码流长度（>0），0 表示被跳过，负值为 -errno。
 */
int  oes_amvenc_encode(struct oes_amvenc *e, const uint8_t *y, int y_stride,
		       const uint8_t *uv, int uv_stride, int fmt, int idr,
		       uint8_t *out, size_t outcap, int *is_key);

/* 统计 */
unsigned long oes_amvenc_frames(const struct oes_amvenc *e);
unsigned long oes_amvenc_errors(const struct oes_amvenc *e);

/*
 * 调试口：直接向设备 fd 转发一个私有 ioctl（用于探测 QP_MODE 等命令是否实现）。
 * 返回 0 成功，否则 -errno。
 */
int  oes_amvenc_ioctl(struct oes_amvenc *e, unsigned long request, void *arg);

#endif /* _OES_AMVENC_H_ */
