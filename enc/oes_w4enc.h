/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_w4enc.h - OES Wave420L HEVC 编码会话（用户态，/dev/HevcEnc）
 *
 * 与 oes_amvenc.h（H.264 走 /dev/amvenc_avc）**同构**，便于 oes-vencd
 * 用一套代码选后端。
 *
 * 典型用法：
 *     struct oes_w4enc *e;
 *     if (oes_w4enc_open(&e, 1920, 1080, 30, 60, 8000000, 26) == 0) { ... }
 *     n = oes_w4enc_encode(e, y, ys, uv, uvs, OES_W4_FMT_NV12, 1, buf, cap, &key);
 *     n = oes_w4enc_encode(e, y, ys, uv, uvs, OES_W4_FMT_NV12, 0, buf, cap, &key);
 *     oes_w4enc_close(e);
 */
#ifndef _OES_W4ENC_H_
#define _OES_W4ENC_H_

#include <stddef.h>
#include <stdint.h>

struct oes_w4enc;

/* 输入像素格式（与 oes_amvenc 的 AMVENC_FMT_* 数值保持一致） */
#define OES_W4_FMT_NV21		2
#define OES_W4_FMT_NV12		3
#define OES_W4_FMT_YUV420	4

/*
 * 打开 HEVC 编码会话。
 *   w/h     : 显示宽高（内部按 8 对齐铺缓冲，stride 按 32 对齐）
 *   fps     : 帧率
 *   gop     : IDR 周期（0 = 默认 60）
 *   bitrate : 目标码率 bps（0 = 固定 QP 模式）
 *   qp      : 初始 QP（12..48，0 = 26）
 * 返回 0 成功；负值为 -errno。
 */
int  oes_w4enc_open(struct oes_w4enc **out, int w, int h, int fps, int gop,
		    int bitrate, int qp);

/* 关闭会话。 */
void oes_w4enc_close(struct oes_w4enc *e);

/*
 * 编码一帧。
 *   y/uv    : 平面指针（uv 对 NV12/NV21 是交织 UV 平面，对 YUV420 是 U 平面）
 *   idr     : 非 0 表示请求 IDR
 *   out/outcap: 输出 Annex-B 码流缓冲；IDR 天然含 VPS/SPS/PPS
 *   is_key  : 出参，1 = 本帧为 IDR
 * 返回码流长度（>0），0 = 本帧无输出（编码器内部延迟），负值 = -errno。
 */
int  oes_w4enc_encode(struct oes_w4enc *e, const uint8_t *y, int y_stride,
		      const uint8_t *uv, int uv_stride, int fmt, int idr,
		      uint8_t *out, size_t outcap, int *is_key);

/* 调整量化步长（守护进程做码率控制用）。范围夹到 [12, 48]。 */
void oes_w4enc_set_qp(struct oes_w4enc *e, int qp);

/* 统计 */
unsigned long oes_w4enc_frames(const struct oes_w4enc *e);
unsigned long oes_w4enc_errors(const struct oes_w4enc *e);

#endif /* _OES_W4ENC_H_ */
