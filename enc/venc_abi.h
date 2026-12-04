/* SPDX-License-Identifier: GPL-2.0 */
/*
 * venc_abi.h - OES H.264 硬编 ABI 共享定义（内核态 + 用户态）
 *
 * 内容分两部分：
 *   A. 厂商 /dev/amvenc_avc 的 ioctl 协议（由厂商源码
 *      drivers/media_modules/frame_sink/encoder/h264/encoder.c 直接读出，
 *      不再依赖反汇编）
 *   B. 我们自己的 /dev/oes-vencd 任务通道协议（V4L2 M2M 内核节点
 *      <-> oes-vencd 用户态编码守护进程）
 *
 * 本文件必须能被 <linux/...> 与 <stdint.h> 两种环境包含，
 * 因此只用 __u32/u32 的公共别名。
 */
#ifndef _VENC_ABI_H_
#define _VENC_ABI_H_

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
typedef __u32 u32v;
typedef __u64 u64v;
#else
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint32_t u32v;
typedef uint64_t u64v;
/* 用户态也用 u32/u64 这两个名字，保证与内核侧源码写法一致 */
#ifndef VENC_ABI_U32_DEFINED
#define VENC_ABI_U32_DEFINED
typedef uint32_t u32;
typedef uint64_t u64;
#endif
#endif

/* ================================================================== */
/* A. 厂商 /dev/amvenc_avc ioctl                                       */
/* ================================================================== */
#define AMVENC_DEV_NODE			"/dev/amvenc_avc"

/*
 * 全部低段命令的 magic 为 'E'，_IOW 的 size 参数写成 u32（4），
 * 但内核实际 copy_from_user 最多 208 字节（MAX_ADDR_INFO_SIZE=52 个 u32）。
 *
 * 证据：encoder.c 中 4 处 __arch_copy_from_user 前的 `mov x2, #0xd0`，
 *       以及 `#define MAX_ADDR_INFO_SIZE 52` + `u32 addr_info[56]`。
 *
 * ⇒ 用户态送参缓冲区必须 >= 208 字节；只传 120 字节（老 M8 库）会踩栈越界。
 */
#define AMVENC_REQUEST_SIZE		208u	/* 0xd0 */
#define AMVENC_ADDR_INFO_U32		52u

#define AMVENC_AVC_IOC_MAGIC		'E'

/* 低段 NR 0x00..0x0b（_IOW('E', nr, u32) 的编号） */
#define AMVENC_AVC_IOC_GET_ADDR		_IOW(AMVENC_AVC_IOC_MAGIC, 0x00, u32v)
#define AMVENC_AVC_IOC_INPUT_UPDATE	_IOW(AMVENC_AVC_IOC_MAGIC, 0x01, u32v)
#define AMVENC_AVC_IOC_NEW_CMD		_IOW(AMVENC_AVC_IOC_MAGIC, 0x02, u32v)
#define AMVENC_AVC_IOC_GET_STAGE	_IOW(AMVENC_AVC_IOC_MAGIC, 0x03, u32v)
#define AMVENC_AVC_IOC_GET_OUTPUT_SIZE	_IOW(AMVENC_AVC_IOC_MAGIC, 0x04, u32v)
#define AMVENC_AVC_IOC_CONFIG_INIT	_IOW(AMVENC_AVC_IOC_MAGIC, 0x05, u32v)
#define AMVENC_AVC_IOC_FLUSH_CACHE	_IOW(AMVENC_AVC_IOC_MAGIC, 0x06, u32v)
#define AMVENC_AVC_IOC_FLUSH_DMA	_IOW(AMVENC_AVC_IOC_MAGIC, 0x07, u32v)
#define AMVENC_AVC_IOC_GET_BUFFINFO	_IOW(AMVENC_AVC_IOC_MAGIC, 0x08, u32v)
#define AMVENC_AVC_IOC_SUBMIT		_IOW(AMVENC_AVC_IOC_MAGIC, 0x09, u32v)
#define AMVENC_AVC_IOC_READ_CANVAS	_IOW(AMVENC_AVC_IOC_MAGIC, 0x0a, u32v)
#define AMVENC_AVC_IOC_QP_MODE		_IOW(AMVENC_AVC_IOC_MAGIC, 0x0b, u32v)

/* 高段 */
#define AMVENC_AVC_IOC_GET_DEVINFO	_IOW(AMVENC_AVC_IOC_MAGIC, 0xf0, u32v)
#define AMVENC_AVC_IOC_MAX_INSTANCE	_IOW(AMVENC_AVC_IOC_MAGIC, 0xf1, u32v)
#define AMVENC_AVC_IOC_GET_CPU_ID	_IOW(AMVENC_AVC_IOC_MAGIC, 0xf2, u32v)

/*
 * ⚠️ GET_DEVINFO 的实际语义是 copy_to_user(arg, AMVENC_DEVINFO_GXTVBB,
 *    strlen(AMVENC_DEVINFO_GXTVBB))，即**拷贝一个字符串**（"GXTVBB"）。
 *    arg 必须指向 >= 16 字节的可写缓冲区，否则是内核越界写。
 */
#define AMVENC_DEVINFO_BUF		32u

/* 命令（ENC_CMD）—— 值取自 enc_define.h，内核 convert_request() 直接比对 */
#define AMVENC_CMD_IDLE			0
#define AMVENC_CMD_SEQUENCE		1
#define AMVENC_CMD_PICTURE		2
#define AMVENC_CMD_IDR			3
#define AMVENC_CMD_NON_IDR		4
#define AMVENC_CMD_MB_HEADER		5
#define AMVENC_CMD_MB_DATA		6

#define AMVENC_ST_SEQUENCE_DONE		7
#define AMVENC_ST_PICTURE_DONE		8
#define AMVENC_ST_IDR_DONE		9
#define AMVENC_ST_NON_IDR_DONE		10
#define AMVENC_ST_ERROR			0xff

/* 缓冲类型（encoder.h） */
#define AMVENC_TYPE_LOCAL		0	/* 用户先 memcpy 进输入区 */
#define AMVENC_TYPE_CANVAS		1
#define AMVENC_TYPE_PHYSICAL		2	/* request->src 直接是物理地址 */
#define AMVENC_TYPE_DMA			3	/* 逐平面传 dmabuf fd */

/* 像素格式（encoder.h 与 enc_define.h 逐值一致） */
#define AMVENC_FMT_YUV422_SINGLE	0
#define AMVENC_FMT_YUV444_SINGLE	1
#define AMVENC_FMT_NV21			2
#define AMVENC_FMT_NV12			3
#define AMVENC_FMT_YUV420		4	/* 3 平面 I420 */
#define AMVENC_FMT_YUV444_PLANE		5
#define AMVENC_FMT_RGB888		6
#define AMVENC_FMT_RGB888_PLANE		7
#define AMVENC_FMT_RGB565		8
#define AMVENC_FMT_RGBA8888		9
#define AMVENC_FMT_YUV422_12BIT		10
#define AMVENC_FMT_YUV444_10BIT		11
#define AMVENC_FMT_YUV422_10BIT		12
#define AMVENC_FMT_BGR888		13
#define AMVENC_FMT_MAX			14

/* flush_flag 位 */
#define AMVENC_FLUSH_INPUT		0x1
#define AMVENC_FLUSH_OUTPUT		0x2
#define AMVENC_FLUSH_REFERENCE		0x4
#define AMVENC_FLUSH_INTRA_INFO		0x8
#define AMVENC_FLUSH_INTER_INFO		0x10
#define AMVENC_FLUSH_QP			0x20
#define AMVENC_FLUSH_DUMP		0x40
#define AMVENC_FLUSH_CBR		0x80

#define AMVENC_UCODE_MODE_FULL		0
#define AMVENC_ADJUSTED_QP_FLAG		64
#define AMVENC_DONE_TIMEOUT_MS		100

/* CONFIG_INIT 返回的下标（11×u32） */
#define AMVENC_BUF_DCT_START		1
#define AMVENC_BUF_DCT_SIZE		2
#define AMVENC_BUF_BITS_START		3
#define AMVENC_BUF_BITS_SIZE		4
#define AMVENC_BUF_SCALE_START		5
#define AMVENC_BUF_SCALE_SIZE		6
#define AMVENC_BUF_DUMP_START		7
#define AMVENC_BUF_DUMP_SIZE		8
#define AMVENC_BUF_CBR_START		9
#define AMVENC_BUF_CBR_SIZE		10
#define AMVENC_BUF_NU32			11

/* ================================================================== */
/* B. /dev/oes-vencd 任务通道（我们自己的协议）                         */
/* ================================================================== */
#define OESVENCD_DEV_NAME		"oes-vencd"
#define OESVENCD_DEV_NODE		"/dev/oes-vencd"

#define OESVENCD_IOC_MAGIC		'o'

/*
 * WAIT：阻塞直到内核有新的待编码任务；返回时 job 已被内核填满。
 *   - 没有任务时会睡眠（可被信号打断 -> -EINTR）
 *   - 设备没有开启（enable=1）时返回 -EAGAIN，调用者可 sleep 重试
 */
#define OESVENCD_IOC_WAIT		_IOWR(OESVENCD_IOC_MAGIC, 1, struct oesvenc_job)
/*
 * DONE：守护进程完成编码后回报。
 *   job.bytesused = 压缩码流字节数；job.flags 见下面 OESVENCD_JOBF_*。
 */
#define OESVENCD_IOC_DONE		_IOW(OESVENCD_IOC_MAGIC, 2, struct oesvenc_job)
/* INFO：查询当前配置（分辨率 / 码率 / gop / fps / 格式 / 缓冲数量） */
#define OESVENCD_IOC_INFO		_IOWR(OESVENCD_IOC_MAGIC, 3, struct oesvenc_info)

#define OESVENCD_JOBF_KEYFRAME		0x1u	/* 该帧是 IDR（含 SPS/PPS） */
#define OESVENCD_JOBF_ERROR		0x2u	/* 编码失败 */
#define OESVENCD_JOBF_ABORT		0x4u	/* 内核要求放弃（STREAMOFF） */

/* 方向 */
#define OESVENCD_DIR_OUT		0	/* V4L2 OUTPUT 队列（原始帧） */
#define OESVENCD_DIR_CAP		1	/* V4L2 CAPTURE 队列（码流） */

struct oesvenc_job {
	u32v	magic;			/* OESVENCD_JOB_MAGIC，校验用 */
	u32v	ctx_id;			/* 上下文号（mmap token 里也用） */
	u32v	dir;
	u32v	index;			/* OUTPUT(src) 缓冲 index */
	u32v	cap_index;		/* CAPTURE(dst) 缓冲 index */

	u32v	width;
	u32v	height;
	u32v	in_fourcc;		/* V4L2_PIX_FMT_* */
	u32v	out_fourcc;
	u32v	in_flags;		/* 保留：输入侧 V4L2 buffer 标志 */

	u32v	seq;			/* 帧序号 */
	u32v	bytesused;		/* [DONE] 压缩后长度 */
	u32v	flags;			/* [DONE] OESVENCD_JOBF_* */

	/* 原始帧平面信息（IN，长度不超过 3） */
	u32v	num_planes;
	u32v	plane_size[3];
	u32v	plane_stride[3];
	u32v	plane_payload[3];	/* OUTPUT 队列里由应用填的 bytesused */

	u32v	cap_size;		/* CAPTURE buffer 容量 */

	u32v	bitrate;		/* bps */
	u32v	fps;			/* 驱动给出的帧率：S_PARM 优先，否则 30 兜底 */
	u32v	gop;
	u32v	force_idr;		/* 1 = 应用要求本帧强制 IDR */

	/*
	 * ★★ 播放帧率推导（2026-10-10）
	 *   j->fps 原来恒为 OES_VENC_DEF_FPS(30)，而片源实际 50fps，
	 *   导致守护进程把每帧比特预算放大 67%，RC 死区提前判定"达标"。
	 *
	 *   fps_from_parm = 1 表示 j->fps 是应用用 VIDIOC_S_PARM 明确下发的，可信；
	 *   否则守护进程应改用 src_ts_ns 的相邻差值自行推导（见 oes-vencd.c）。
	 *
	 *   src_ts_ns = OUTPUT 缓冲携带的 V4L2 时间戳（纳秒）。
	 *   ffmpeg 的 v4l2 m2m 后端会用
	 *       tv_sec  = frame->pts / AV_TIME_BASE
	 *       tv_usec = frame->pts % AV_TIME_BASE
	 *   填充它，因此相邻帧差值就是真实帧间隔 —— 这是最可靠的帧率来源，
	 *   不依赖应用是否调用 S_PARM。
	 */
	u32v	fps_from_parm;
	u64v	src_ts_ns;

	u32v	reserved[6];
};

#define OESVENCD_JOB_MAGIC		0x4f45534a	/* 'OESJ' */

/*
 * reserved[0] 约定（v4.8.0）—— 内核在派发任务时填入"该 ctx 的代次"
 *   （每次 open 递增，见 oes_venc_m2m.c 的 dev->ctx_gen）。
 *
 * 为什么要它：mmap token 只给 ctx_id 留 8 位，所以 ctx id 必须在 1..255
 *   内轮转复用（否则第 256 次 open 起 token 会别名到已销毁的 ctx）。
 *   而守护进程按 ctx_id 缓存编码会话与 mmap 映射 —— 光看 id 分不清
 *   "还是原来的内核会话"还是"这个 id 被新的会话捡走了"，会把上一个
 *   会话的映射当自己的继续用，读到已释放的缓冲 ⇒ 输出空壳 mp4。
 *   代次一比对即可确定性地作废缓存。
 *
 * 兼容性：旧内核不填，该字段恒 0 ⇒ 守护进程按"未知、沿用缓存"处理
 *   （旧内核的 id 单调递增、从不复用，本来就不会撞）。因为用的是
 *   reserved[]，结构体大小不变 ⇒ 新老模块与新老守护进程可任意组合。
 */
#define OESVENCD_JOB_CTXGEN(j)		((j)->reserved[0])

struct oesvenc_info {
	u32v	enabled;		/* 1 = 内核已开启延后编码（守护进程应工作） */
	u32v	ctx_id;
	u32v	width;
	u32v	height;
	u32v	in_fourcc;
	u32v	num_src_bufs;
	u32v	num_dst_bufs;
	u32v	src_plane_size[3];
	u32v	dst_plane_size;
	u32v	bitrate;
	u32v	fps;
	u32v	gop;
	u32v	fps_from_parm;		/* 1 = fps 来自 S_PARM，守护进程无需再用时间戳推导 */
	u32v	reserved[7];
};

/*
 * char 设备 mmap 的 offset 规则：
 *      byte_offset = token * PAGE_SIZE
 *      token = (ctx_id << 20) | (dir << 16) | (index << 4) | plane
 * 映射长度必须是该平面 sizeimage 对齐到页的大小（内核会按页取整）。
 * 映射的是 vb2 缓冲的**物理页**（vb2-dma-contig），因此 ffmpeg 与
 * 守护进程看到的是同一块内存，零拷贝。
 */
#define OESVENCD_MMAP_TOKEN(ctx, dir, idx, plane) \
	((((u32v)(ctx) & 0xffu) << 20) | (((u32v)(dir) & 1u) << 16) | \
	 (((u32v)(idx) & 0xffu) << 4) | ((u32v)(plane) & 0xfu))

#endif /* _VENC_ABI_H_ */
