/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_venc_m2m.h - OES A311D H.264 硬编 V4L2 M2M 前端
 *
 * 架构（v0.2）：
 *
 *   ffmpeg / mediasrv
 *        |  /dev/videoN  (V4L2 M2M, 只做队列与格式协商)
 *        v
 *   本模块  ---- /dev/oes-vencd (任务通道 + vb2 缓冲 mmap) ---->  oes-vencd 守护进程
 *                                                                   |
 *                                                                   v
 *                                                            /dev/amvenc_avc
 *                                                            （厂商 encoder.ko）
 *
 * 为什么把编码放到用户态守护进程：
 *   1) 厂商 amvenc_avc 的编码缓冲（dct / bitstream）全在驱动自己的 mmap 区内，
 *      内核模块不方便 mmap 那块内存；用户态一条 mmap 即可。
 *   2) 厂商 release 路径有已知缺陷（关设备即可能 Oops），守护进程长驻可避开
 *      频繁 open/close。
 *   3) 用户态可以方便地做重试/降级，内核侧保持最小。
 *
 * 缓冲共享：两个队列都用 vb2-vmalloc（普通可缓存页），守护进程通过
 * /dev/oes-vencd 的 mmap（offset = token）拿到**同一批页**，
 * 因此与 ffmpeg 侧映射属性天然一致，不涉及 dma-buf / 物理地址 / cache 一致性。
 */
#ifndef _OES_VENC_M2M_H_
#define _OES_VENC_M2M_H_

#include <linux/types.h>

#define OES_VENC_DRV_NAME	"oes-venc-m2m"

#define OES_VENC_FW_NODE	"/dev/amvenc_avc"

/* 默认码率/帧率/GOP（应用没设控制项时的兜底） */
#define OES_VENC_DEF_BITRATE	4000000u
#define OES_VENC_DEF_FPS	30u
#define OES_VENC_DEF_GOP	60u

/* 等待守护进程完成的超时（毫秒）。超时后把缓冲以 ERROR 归还，避免应用永久挂死。 */
#define OES_VENC_JOB_TIMEOUT_MS	3000

#endif /* _OES_VENC_M2M_H_ */
