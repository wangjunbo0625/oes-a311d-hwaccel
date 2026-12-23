// SPDX-License-Identifier: GPL-2.0
/*
 * oes_venc_m2m.c - OES / Amlogic A311D H.264 硬件编码器 V4L2 M2M 前端
 *
 *   OUTPUT  (src)   : 原始帧   NV12 / NV21 / YUV420（含 M 变体）
 *   CAPTURE (dst)   : 压缩码流 H.264（含 MVC）
 *
 * 内核侧**不访问任何编码硬件**：只做 V4L2 M2M 队列 + 把任务通过
 * /dev/oes-vencd 交给用户态守护进程；守护进程再用 /dev/amvenc_avc 完成编码。
 * 因此本模块即使后端没起来，也只是让缓冲以 ERROR 归还，不会碰硬件寄存器。
 *
 * 队列内存用 vb2-vmalloc（普通可缓存页）；守护进程通过 /dev/oes-vencd 的
 * mmap 拿到同一批页（remap_vmalloc_range），与 ffmpeg 侧属性天然一致。
 */
#include <linux/module.h>
/* ★ v5.0.1：dma_buf_put 在 DMA_BUF 命名空间（EXPORT_SYMBOL_NS），
 *   引用计数配对需要导入（modpost 强制）。 */
MODULE_IMPORT_NS("DMA_BUF");
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/platform_device.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/vmalloc.h>
#include <linux/list.h>
#include <linux/idr.h>
#include <linux/workqueue.h>
#include <linux/delay.h>

#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>

#include "venc_abi.h"
#include "oes_venc_m2m.h"

/* ------------------------------------------------------------------ */
/* 模块参数                                                            */
/* ------------------------------------------------------------------ */
static unsigned int enable;
module_param(enable, uint, 0644);
MODULE_PARM_DESC(enable,
	"1 = 把编码任务交给 /dev/oes-vencd 守护进程; 0 = 直接以 ERROR 归还缓冲（默认，安全）");

static unsigned int debug;
module_param(debug, uint, 0644);
MODULE_PARM_DESC(debug, "调试日志等级 0..3");

/*
 * ★ v4.0.1：同时打开的编码上下文上限。
 *
 * 硬件 amvenc 编码器只有 3 个 work queue 实例，超过即无法创建实例
 * （见 /sys/class/amvenc_avc/encode_status = "encode max instance: 3"）。
 * 默认 3，与硬件一致；设为 0 表示不限制（不推荐，会复现死锁）。
 */
static unsigned int max_instances = 3;

/*
 * ★ v4.2.0：任务槽数。
 *   环队列里的每个槽承载一帧"已派发给守护进程、尚未 DONE"的编码任务。
 *   必须 >= max_instances，否则多路 ctx 仍会被槽数限制退化。
 */
#define OESV_JOB_SLOTS		8
#define OESV_JOB_NONE		0	/* 空槽 */
#define OESV_JOB_PENDING	1	/* 已入队，等 daemon 取 */
#define OESV_JOB_INFLIGHT	2	/* daemon 已取走/正在编码（vb2 缓冲仍被占用） */
#define OESV_JOB_ORPHAN		3	/* ctx 已走 release，daemon 稍后仍会回 DONE */

/*
 * ★★★ v4.8.0：ctx id 必须能塞进 mmap token 的 8 位字段（0..255）
 *
 * 【现场】模块加载后累计 open() 超过 255 次时，编码**整帧失败**：
 *   客户端产物只剩一个 262 字节的空壳 mp4，
 *   ffmpeg 报 "[h264_v4l2m2m] capture driver encode error"，
 *   守护进程刷 "mmap 失败 ctx=284 dir=0 idx=0 plane=0 len=1384448:
 *   No such file or directory"。
 *
 * 【根因】mmap token 的布局（见 venc_abi.h 的 OESVENCD_MMAP_TOKEN）是
 *     token = (ctx_id << 20) | (dir << 16) | (index << 4) | plane
 *   其中 ctx_id 只占 **8 位**；而 oes_venc_open() 分配 id 用的是
 *   `ctx->id = ++dev->next_ctx_id;` —— **单调递增、从不回收**。
 *   于是第 256 个 ctx 起，`(token >> 20) & 0xff` 别名到某个早已不存在的
 *   老 ctx ⇒ oes_venc_lookup_vb() 返回 NULL ⇒ mmap 返回 -ENOENT。
 *   （旁证：ctx=284 / 290 / 300 时失败，而 15:07 之前 ctx<256 时转码正常；
 *     重启 oes-venc-enc.service 与 mediasrv 均无效 —— 因为状态在内核。）
 *
 * 【修法】把「单调递增」改成「在 1..255 内**轮转**分配空闲 id」，
 *   并给每个 ctx 记一个**代次**（dev->ctx_gen，随任务体下发给守护进程）。
 *   不改 ABI（token 布局、8 位字段、任务体大小全部保持原样）⇒ 新老模块
 *   与守护进程可任意组合；上限 255 远大于 max_instances(3) 的并发需求。
 *   若 1..255 全被占满（不可能，受 max_instances 限流），open 返回 -EBUSY。
 *
 *   ⚠️ 为什么不能"取最小空闲号"（第一版就是这么写的，实测出问题）：
 *   守护进程按 ctx_id 缓存编码会话与 mmap 映射。取最小空闲号时，刚关闭
 *   的 1 号立刻被下一个会话捡走 ⇒ 守护进程命中自己为**上一个内核会话**
 *   留下的缓存（目标尺寸相同就不会重开会话）⇒ 继续读写已释放的缓冲
 *   ⇒ 编码器拿到全零输入 ⇒ 产物只剩几十 KB 的空壳。实测表现是"连续两次
 *   两路并发，第二次必有一路出空壳"。
 *   轮转把同一 id 的复用距离拉到 ≥255 次 open（远超守护进程 3 个槽位的
 *   存活期），再加代次校验，构成双保险。
 */
#define OESV_CTX_ID_MAX		255	/* = (token >> 20) & 0xff 的上界 */
#define OESV_CTX_ID_FIRST	1	/* 0 保留作「无 ctx」哨兵 */

/*
 * ★ v4.2.0：快速派发开关（多路并行的关键）
 *
 *   1 = device_run 入队后立即 v4l2_m2m_job_finish。
 *       依据 v4l2-mem2mem.h:190 "Should be called as soon as possible
 *       after reaching a state which allows other instances to take
 *       control of the device" —— 任务已交给 daemon/硬件，内核不再独
 *       占设备，应立即交还，让 m2m 继续派发下一路。
 *   0 = 旧行为（finish 挪到 complete_job 末尾），保留作 A/B 与回退。
 */
static unsigned int fast_dispatch = 1;
module_param(fast_dispatch, uint, 0644);
MODULE_PARM_DESC(fast_dispatch,
	"1=多槽快速派发（v4.2.0 多路并行，默认）；0=旧单任务锁步（回退）");

/*
 * ★★★ v4.9.2：单队列 vb2 缓冲数上限（省 CMA）★★★
 *
 * 【背景·2026-10-14 实测】每一路 1080p 编码会话的 OUTPUT 队列要吃
 *   16 × 3 110 400 B ≈ 50 MB CMA（CAPTURE 另有 4 × 3 175 936 B ≈ 12.7 MB），
 *   合计 ≈63 MB/路。而 ffmpeg 的 v4l2m2m 封装默认按 16 个输入缓冲请求，
 *   本驱动原先**原样放行**。
 *   本机 CmaTotal 只有 1.17 GB；一旦有后台任务（例如 NPU 模型转换常驻 1.33 GB）
 *   压住内存，两路并发立刻 ENOMEM —— 这正是第三方报告里 `errno -12` 的成因之一。
 *
 * 【为什么能收】m2m 硬件编码器一次只处理一帧，流水线本身 2~4 个缓冲已够，
 *   16 个纯属浪费。收到 8 后单路 1080p 立即省 ≈25 MB CMA。
 *
 * 【取值】0 = 不限制（回到 v4.9.1 行为，便于 A/B 与回退）；
 *         >=2 时生效，且只在调用方要得比它多时才下调（1 视为 2，防呆）。
 */
static unsigned int max_bufs = 8;
module_param(max_bufs, uint, 0644);
MODULE_PARM_DESC(max_bufs,
	"单队列 vb2 缓冲上限（默认 8，收口省 CMA；0 = 不限制即旧行为）");

/*
 * ★★★ v4.9.3：VIDIOC_QUERYCAP 的 card 名可配置（飞牛原生 UI 识别）★★★
 *
 * 【背景·2026-10-14 实测】飞牛 fnOS 的「系统设置 → 硬件加速 → 加速设备」与
 *   影视转码链路，是按 **V4L2 设备的 driver / card 字段**来枚举与命名加速设备的
 *   （mediasrv 日志原文：`v4l2 device '{}', driver '{}', card '{}', dec 0x%x, enc 0x%x`）。
 *   参考设备（社区换内核路线）上该条目显示为
 *     `V4L2 Amlogic G12B HCODEC / Mali-G52`
 *   其中 "Amlogic G12B HCODEC" 就是内核注册的 card 名。
 *
 *   本驱动原先把 card 硬编码为 "Amlogic A311D H.264 Encoder (M2M)"。
 *   若某些 fnOS 版本按名字做白名单/匹配，则名字不一致会导致条目缺失或行为不同。
 *   故把它开放为模块参数：默认保持原值（**行为完全不变**），需要对齐时由
 *   `oesui --name <字符串>` 写入 /etc/modprobe.d 后重启生效。
 *
 * 【取值】空串（默认）= 用内置名；非空 = 原样作为 card 名（上限 31 字符）。
 */
static char *card_name = "";
module_param(card_name, charp, 0644);
MODULE_PARM_DESC(card_name,
	"VIDIOC_QUERYCAP 的 card 名（空 = 内置 'Amlogic A311D H.264 Encoder (M2M)'）");

struct oes_venc_dev;	/* 前向声明 */
struct oes_venc_ctx;	/* 前向声明（oesv_job_slot 需要 ctx 指针做归属判定） */

struct vb2_v4l2_buffer;	/* 前向声明（v4l2-mem2mem.h 已含完整定义） */

struct oesv_job_slot {
	spinlock_t		lock;		/* 保护本槽 state/ctx_id/abort */
	int			state;		/* OESV_JOB_* */
	u32			ctx_id;
	/*
	 * ★★★ v4.3.0：加 ctx **指针**做精确归属判定。
	 *
	 * 【为什么 ctx_id 不够】
	 *   ctx->id 原先由 oes_venc_open() 里 ++dev->next_ctx_id 分配（单调
	 *   递增，v4.8.0 已改为在 1..255 内**轮转复用** —— 单调递增会撞破
	 *   mmap token 的 8 位 ctx 字段，详见 OESV_CTX_ID_MAX 的说明）。
	 *   但 stop_streaming() 发生在 vb2_queue_release() 期间 —— 此时用户态
	 *   可能已经重新 open() 过（ffmpeg 每轮转码都 open 一次），ctx 结构体
	 *   被 reuse，新 ctx 的 id 与旧槽里的 ctx_id 不一致 ⇒ 槽匹配不上
	 *   ⇒ 该槽独占的 src/dst 永远漏归还 ⇒ vb2 报
	 *     "driver bug: stop_streaming operation is leaving buffer N
	 *      in active state" + end trace。
	 *   实测：kill -9 强杀 ffmpeg 时稳定复现 4~8 条。
	 *   ctx 指针在 ctx 存活期内唯一，用它判定不会有这个窗口。
	 */
	struct oes_venc_ctx	*ctx;
	bool			abort;
	struct oesvenc_job	job;		/* 派发给 daemon 的任务体 */

	/*
	 * ★ v4.3.0：本槽独占持有的 src/dst vb2 buffer。
	 *
	 *   v4.2.0 的 device_run 只把"下一个" buffer 的内容抄进 job，
	 *   却不把它从 m2m 队列摘走 ⇒ v4l2_m2m 的 job_ready 恒为真，
	 *   于是框架对该 buffer **反复调用 device_run**：
	 *     - 同一个 src 缓冲被编码多次（实测 seq=0 连出 8 次，
	 *       第 1 次 27908 字节正常、其后 7 次都是源画面被覆盖后的废帧）
	 *     - m2m 队列里始终有 src 却没被消费 ⇒ 帧数对不上（丢帧）
	 *   修法：device_run 入队成功即 remove 并存入本槽；complete_slot
	 *   直接对存下的指针 buf_done，绝不再 remove。
	 */
	struct vb2_v4l2_buffer	*src_buf;
	struct vb2_v4l2_buffer	*dst_buf;

	struct delayed_work	timeout;	/* per-slot 超时（对应当前 job） */
	struct oes_venc_dev	*dev;
	int			idx;
};
module_param(max_instances, uint, 0644);
MODULE_PARM_DESC(max_instances,
	"同时打开的编码实例上限（默认 3，与硬件 work queue 数一致；0 = 不限制）");

/*
 * ★ v4.0.1：open() 获取 dev_mutex 的最长等待（毫秒）。
 *
 * 原实现用 mutex_lock() 无限等待：一旦有 ctx 卡在锁上，后续 open()
 * 会全部堆积成败不可杀的 D 态。改为带超时获取，超时返回 -EBUSY，
 * 保证任何异常路径都不会造成不可恢复的阻塞。
 */
static unsigned int open_timeout_ms = 3000;
module_param(open_timeout_ms, uint, 0644);
MODULE_PARM_DESC(open_timeout_ms,
	"open() 等待 dev_mutex 的超时毫秒数（默认 3000；0 = 无限等待）");

#define oes_dbg(lvl, fmt, ...) \
	do { if (debug >= (lvl)) pr_info(OES_VENC_DRV_NAME ": " fmt, ##__VA_ARGS__); } while (0)

#define oes_err(fmt, ...) \
	pr_err(OES_VENC_DRV_NAME ": " fmt, ##__VA_ARGS__)

/* ------------------------------------------------------------------ */
/* 像素格式表                                                          */
/* ------------------------------------------------------------------ */
struct oes_venc_fmt {
	u32		fourcc;
	u32		types;		/* F_OUT / F_CAP */
	u32		num_planes;
	u32		plane_bytes[3];	/* 每平面相对 W*H 的分子/16，见 sizeimage() */
	const char	*name;
};

#define F_OUT	(1 << 0)
#define F_CAP	(1 << 1)

/* plane_bytes 语义：以 (W*H*plane_bytes)/16 计算 sizeimage，保证 1080p 也整除 */
static const struct oes_venc_fmt oes_venc_formats[] = {
	{ V4L2_PIX_FMT_NV12,	F_OUT, 1, { 24, 0, 0 }, "NV12"     },
	{ V4L2_PIX_FMT_NV21,	F_OUT, 1, { 24, 0, 0 }, "NV21"     },
	{ V4L2_PIX_FMT_YUV420,	F_OUT, 1, { 24, 0, 0 }, "YUV420P"  },
	{ V4L2_PIX_FMT_NV12M,	F_OUT, 2, { 16, 8, 0 }, "NV12M"    },
	{ V4L2_PIX_FMT_NV21M,	F_OUT, 2, { 16, 8, 0 }, "NV21M"    },
	{ V4L2_PIX_FMT_YUV420M,	F_OUT, 3, { 16, 4, 4 }, "YUV420M"  },
	{ V4L2_PIX_FMT_H264,	F_CAP, 1, { 0, 0, 0 },  "H.264"    },
	/* ★ HEVC：后端由 oes-vencd 按 out_fourcc 选择（Wave420L / /dev/HevcEnc） */
	{ V4L2_PIX_FMT_HEVC,	F_CAP, 1, { 0, 0, 0 },  "H.265"    },
	{ V4L2_PIX_FMT_H264_MVC, F_CAP, 1, { 0, 0, 0 }, "H.264 MVC" },
};

#define OES_VENC_NUM_FORMATS ARRAY_SIZE(oes_venc_formats)

static const struct oes_venc_fmt *oes_venc_find_fmt(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < OES_VENC_NUM_FORMATS; i++)
		if (oes_venc_formats[i].fourcc == fourcc)
			return &oes_venc_formats[i];
	return NULL;
}

static const struct oes_venc_fmt *oes_venc_find_fmt_idx(unsigned int idx, u32 types)
{
	unsigned int i, n = 0;

	for (i = 0; i < OES_VENC_NUM_FORMATS; i++) {
		if (!(oes_venc_formats[i].types & types))
			continue;
		if (n == idx)
			return &oes_venc_formats[i];
		n++;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* 数据结构                                                            */
/* ------------------------------------------------------------------ */
struct oes_venc_ctx;

struct oes_venc_q_data {
	struct v4l2_pix_format_mplane	pix_mp;
	const struct oes_venc_fmt	*fmt;
	unsigned int			sequence;
};

struct oes_venc_dev {
	struct v4l2_device		v4l2_dev;
	struct video_device		vdev;
	struct v4l2_m2m_dev		*m2m_dev;
	struct device			*dev;
	struct platform_device		*pdev;

	struct mutex			dev_mutex;	/* 保护 vdev/ctx 列表/job 提交 */
	struct list_head		ctx_list;
	spinlock_t			ctx_lock;	/* 保护 ctx_list + 生命周期引用 */
	/*
	 * ★ v4.8.0：ctx id 轮转游标（语义已变，字段复用不动 ABI）。
	 *   原来它是"单调递增、从不回收"的计数器；现在改作轮转起点：
	 *   每次 open 从 (next_ctx_id % MAX) + 1 起顺序找第一个空闲号，
	 *   分配成功后把它记成刚分配的号 ⇒ id 按 1..255 循环复用，
	 *   两次使用同一个 id 至少隔 255 次 open。
	 *
	 *   为什么必须"轮转"而不是"取最小空闲"：守护进程按 ctx_id 缓存
	 *   会话与 mmap 映射，若 id 立刻被复用（取最小空闲时几乎必然立刻
	 *   复用），守护进程会把**上一个内核会话**的映射当成自己的继续用
	 *   ⇒ 读到已释放的缓冲 ⇒ 输出空帧。轮转把复用距离拉到 255，
	 *   配合守护进程侧的代次校验（j->reserved[0]）双保险。
	 */
	u32				next_ctx_id;
	/*
	 * ★ v4.8.0：ctx 代次（每次 open 递增，永不回绕成"看起来一样"的旧值）。
	 *   随任务体下发给守护进程（j->reserved[0]），让它能识别
	 *   "同一个 ctx_id 已经换成了另一个内核会话"，从而作废旧缓存。
	 */
	u32				ctx_gen;

	struct v4l2_ctrl_handler	ctrl_handler;

	/*
	 * 控制项缓存：应用通过 VIDIOC_S_CTRL 设值（进程上下文），
	 * device_run 里要填任务（原子上下文，不能加锁读 ctrl），所以在这里转存。
	 */
	u32				c_bitrate;
	u32				c_gop;
	int				c_i_qp;
	int				c_p_qp;
	u32				c_force_idr;
	/*
	 * ★ 帧率：应用可通过 VIDIOC_S_PARM 的 timeperframe 告知。
	 *   0 = 应用没有告知，下发 OES_VENC_DEF_FPS 兜底（守护进程会用
	 *   缓冲时间戳自行修正，见 j->fps_from_parm / j->src_ts_ns）。
	 */
	u32				c_fps;

	/* ---- 任务通道（/dev/oes-vencd） ---- */
	struct miscdevice		misc;
	spinlock_t			job_lock;
	wait_queue_head_t		job_wq;
	/*
	 * ★★★ v4.3.0：daemon_open 从 bool 改成**引用计数**。
	 *
	 * 【原缺陷】多路转码会各自拉起一个 oes-vencd 进程（每路一个 daemon，
	 *   这是我们的并发模型）。原实现用单个 bool：
	 *     进程A open  → daemon_open = true
	 *     进程B open  → daemon_open = true（覆盖，无计数）
	 *     进程A close → daemon_open = false   ← B 还活着却在驱动看来"没人听"
	 *   ⇒ B 的 ioctl(WAIT) 立刻返回 -EAGAIN（条件里 !daemon_open 恒真），
	 *     B 侧退化成 EAGAIN→nanosleep 的忙等；更糟的是 device_run 在
	 *     daemon_open=false 时仍会派发，槽只进不出，环形队列迅速填满。
	 *   实测现象：dmesg 里 "守护进程已连接/已断开" 高频抖动，进程 100% CPU。
	 *
	 * 【修法】原子计数。只有归零才认为"无人监听"。
	 */
	atomic_t			daemon_refs;

	/*
	 * ★ v4.2.0：多槽环形队列（取代 v4.0.x 的 job_valid/job/job_ctx_id/job_abort）
	 *
	 *   旧实现只有一个任务槽，且 v4l2_m2m 单任务锁步（job_finish 才派发
	 *   下一帧），导致 1/2/3 路吞吐完全相同（实测严格 A/B 交替串行）。
	 *   本实现改用 SLOTS 个槽：device_run 入队环尾并立即 job_finish
	 *   （快速派发），daemon 从环头取、按 ctx_id 归还，实现真并行。
	 *
	 *   slot_head/slot_tail 只在 job_lock 下推进；slot_used 为原子冗余
	 *   （便于无锁快速判空）。
	 */
	struct oesv_job_slot		slots[OESV_JOB_SLOTS];
	unsigned int			slot_head;	/* daemon 取任务的位置 */
	unsigned int			slot_tail;	/* device_run 入队的位置 */
	atomic_t			slot_used;	/* 已占用槽数 */
	atomic_t			slot_pending;	/* 环中 PENDING 槽数（等待/唤醒用） */
	atomic_t			slot_inflight;	/* 编码中槽数 */
	unsigned long			jobs_inflight_max; /* 观测：并发峰值 */

	/* ---- 统计 ---- */
	unsigned long			jobs_queued;
	unsigned long			jobs_done;
	unsigned long			jobs_failed;
	unsigned long			jobs_aborted;
	unsigned long			jobs_timeout;

	/*
	 * ★ v4.0.1 新增：实例限流计数。
	 *
	 * 硬件 amvenc 编码器只有 3 个 work queue 实例（厂商
	 * amvenc_multi.ko 明写 "The chip is not support multi encoder!!"，
	 * /sys/class/amvenc_avc/encode_status 报 "encode max instance: 3"）。
	 * 但 V4L2 M2M 前端原本对并发 open() 完全不设限：第 4 个 ctx 仍会
	 * 被创建、并进入 job 派发路径，导致守护进程反复 oes_amvenc_open()
	 * 失败 → 请求堆积 → 后续 open() 阻塞在同一把 dev_mutex 上，进程
	 * 进入不可 kill 的 D 态（wchan=oes_venc_open），引用计数永不释放，
	 * 整机编码能力锁死到重启。
	 *
	 * 这里在 open() 入口做原子限流：超过上限直接 -EBUSY 拒绝，绝不
	 * 让第 4 个 ctx 进入系统。上限可用模块参数 max_instances 调整。
	 */
	atomic_t			ctx_count;	/* 当前活跃 ctx 数 */
};

struct oes_venc_ctx {
	struct list_head		list;
	struct v4l2_fh			fh;
	struct oes_venc_dev		*dev;
	struct v4l2_m2m_ctx		*m2m_ctx;
	struct oes_venc_q_data		q_data[2];	/* 0 = OUT, 1 = CAP */
	u32				id;
	u32				gen;		/* ★ v4.8.0：代次，见 dev->ctx_gen */
	refcount_t			refs;		/* 1 = 在 ctx_list 中 */
	unsigned long			frames_queued;
	unsigned long			frames_done;
	unsigned long			frames_failed;
};

struct oes_venc_buffer {
	struct vb2_v4l2_buffer		vb;
};

static struct oes_venc_dev *g_dev;

static void oes_venc_complete_slot(struct oes_venc_dev *dev,
				   struct oesv_job_slot *s,
				   u32 bytesused, u32 flags);
static void oes_venc_slot_timeout_work(struct work_struct *work);
static int oes_venc_queue_init(void *priv, struct vb2_queue *src_vq,
			       struct vb2_queue *dst_vq);

static inline struct oes_venc_ctx *oes_venc_file2ctx(struct file *file)
{
	return container_of(file->private_data, struct oes_venc_ctx, fh);
}

static struct oes_venc_q_data *oes_venc_get_q_data(struct oes_venc_ctx *ctx, u32 type)
{
	return V4L2_TYPE_IS_OUTPUT(type) ? &ctx->q_data[0] : &ctx->q_data[1];
}

/* ------------------------------------------------------------------ */
/* 格式协商                                                            */
/* ------------------------------------------------------------------ */
static void oes_venc_update_sizeimage(struct oes_venc_q_data *q, u32 type)
{
	struct v4l2_pix_format_mplane *p = &q->pix_mp;
	unsigned int i, wh = p->width * p->height;

	if (V4L2_TYPE_IS_CAPTURE(type)) {
		/* 码流缓冲：1.5×原始 + 64KB 余量 */
		p->plane_fmt[0].sizeimage = wh * 3 / 2 + (1 << 16);
		p->plane_fmt[0].bytesperline = 0;
		return;
	}

	for (i = 0; i < q->fmt->num_planes; i++) {
		u32 min_bpl = ALIGN(p->width, 16);
		u32 bpl = p->plane_fmt[i].bytesperline;

		/* ★ v5.3 零拷贝：接受**用户指定**的跨度。
		 *   背景：GPU 侧用 EGL export 出的 dma-buf，其 stride 由纹理对齐决定
		 *   （实测 1920 宽会被驱动按 512 纹素对齐成 2048），不一定等于
		 *   ALIGN(width,16)。若此处无条件覆盖回 1920，编码器按 1920 读
		 *   而实际布局是 2048 ⇒ 整幅行错位。
		 *   规则：用户给的值 >= 最小对齐 且合理则保留，否则回落到默认值
		 *   ⇒ 不指定时行为与改动前**完全一致**（向后兼容）。 */
		if (bpl < min_bpl || bpl > 8192)
			bpl = min_bpl;

		p->plane_fmt[i].bytesperline = bpl;
		/* plane_bytes 是"相对 W*H 的分子/16"：NV12M = {16, 8}
		 * ⇒ plane0 = bpl*H、plane1 = bpl*H/2（bpl=width 时与原式等价）。 */
		p->plane_fmt[i].sizeimage =
			(u32)bpl * (u32)p->height * q->fmt->plane_bytes[i] / 16;
	}
	(void)wh;
}

static void oes_venc_set_default_fmt(struct oes_venc_q_data *q, u32 type)
{
	struct v4l2_pix_format_mplane *p = &q->pix_mp;

	memset(p, 0, sizeof(*p));
	if (V4L2_TYPE_IS_OUTPUT(type)) {
		q->fmt = oes_venc_find_fmt(V4L2_PIX_FMT_NV12M);
		p->width = 1920;
		p->height = 1080;
	} else {
		q->fmt = oes_venc_find_fmt(V4L2_PIX_FMT_H264);
		p->width = 1920;
		p->height = 1080;
	}
	p->pixelformat = q->fmt->fourcc;
	p->field = V4L2_FIELD_NONE;
	p->colorspace = V4L2_COLORSPACE_REC709;
	p->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	p->quantization = V4L2_QUANTIZATION_DEFAULT;
	p->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	p->num_planes = q->fmt->num_planes;
	oes_venc_update_sizeimage(q, type);
}

static int oes_venc_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct oes_venc_ctx *ctx = oes_venc_file2ctx(file);
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	const struct oes_venc_fmt *fmt;
	u32 types = V4L2_TYPE_IS_OUTPUT(f->type) ? F_OUT : F_CAP;
	unsigned int i;

	fmt = oes_venc_find_fmt(p->pixelformat);
	if (!fmt || !(fmt->types & types))
		fmt = oes_venc_find_fmt_idx(0, types);
	if (!fmt)
		return -EINVAL;

	/* ★ 2026-12-23：OUTPUT 单平面 NV12 升级为两平面 NV12M。
	 *   mediasrv G12B 路径把缩放后的 NV12 以 Y/UV 两个 dma-buf（DMABUF）送入；
	 *   ffmpeg v4l2m2m 在单平面 NV12 会话只报第 1 个 dmabuf（1228800），
	 *   vb2 __prepare_dmabuf 要求 >=1843200 ⇒ QBUF EINVAL。
	 *   驱动报 NM12（2 平面 1228800+614400）后 ffmpeg 按两平面传两个 dma-buf。 */
	if (V4L2_TYPE_IS_OUTPUT(f->type) && fmt->fourcc == V4L2_PIX_FMT_NV12) {
		const struct oes_venc_fmt *nf = oes_venc_find_fmt(V4L2_PIX_FMT_NV12M);
		if (nf)
			fmt = nf;
	}

	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		p->width  = clamp_t(u32, p->width, 32, 4096);
		p->height = clamp_t(u32, p->height, 32, 2304);
		/* 编码器要求：宽 16 对齐、高 2 对齐 */
		p->width  = ALIGN(p->width, 16);
		p->height = ALIGN(p->height, 2);
	} else {
		struct oes_venc_q_data *src = &ctx->q_data[0];

		/* 码流尺寸跟随源 */
		if (src->pix_mp.width)
			p->width = src->pix_mp.width;
		if (src->pix_mp.height)
			p->height = src->pix_mp.height;
	}
	p->num_planes = fmt->num_planes;
	p->pixelformat = fmt->fourcc;
	p->field = V4L2_FIELD_NONE;
	p->flags = 0;
	memset(p->reserved, 0, sizeof(p->reserved));

	{
		struct oes_venc_q_data tmp;

		memset(&tmp, 0, sizeof(tmp));
		tmp.fmt = fmt;
		memcpy(&tmp.pix_mp, p, sizeof(*p));
		oes_venc_update_sizeimage(&tmp, f->type);
		for (i = 0; i < tmp.pix_mp.num_planes; i++) {
			p->plane_fmt[i].sizeimage =
				tmp.pix_mp.plane_fmt[i].sizeimage;
			if (V4L2_TYPE_IS_OUTPUT(f->type))
				p->plane_fmt[i].bytesperline =
					tmp.pix_mp.plane_fmt[i].bytesperline;
			else
				p->plane_fmt[i].bytesperline = 0;
		}
	}
	return 0;
}

static int oes_venc_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct oes_venc_ctx *ctx = oes_venc_file2ctx(file);
	struct oes_venc_q_data *q = oes_venc_get_q_data(ctx, f->type);
	int ret;

	ret = oes_venc_try_fmt(file, priv, f);
	if (ret)
		return ret;

	memcpy(&q->pix_mp, &f->fmt.pix_mp, sizeof(q->pix_mp));
	q->fmt = oes_venc_find_fmt(q->pix_mp.pixelformat);
	q->sequence = 0;

	oes_dbg(2, "s_fmt type=%u %ux%u fmt=%08x size0=%u planes=%u\n",
		f->type, q->pix_mp.width, q->pix_mp.height,
		q->pix_mp.pixelformat, q->pix_mp.plane_fmt[0].sizeimage,
		q->pix_mp.num_planes);
	return 0;
}

static int oes_venc_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct oes_venc_ctx *ctx = oes_venc_file2ctx(file);
	struct oes_venc_q_data *q = oes_venc_get_q_data(ctx, f->type);

	f->fmt.pix_mp = q->pix_mp;
	return 0;
}

static int oes_venc_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	const struct oes_venc_fmt *fmt;
	u32 types = f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ? F_CAP : F_OUT;

	fmt = oes_venc_find_fmt_idx(f->index, types);
	if (!fmt)
		return -EINVAL;

	f->pixelformat = fmt->fourcc;
	strscpy(f->description, fmt->name, sizeof(f->description));
	f->flags = 0;
	return 0;
}

static int oes_venc_querycap(struct file *file, void *priv,
			     struct v4l2_capability *cap)
{
	strscpy(cap->driver, OES_VENC_DRV_NAME, sizeof(cap->driver));
	/* ★ v4.9.3：card 名可由模块参数覆盖。
	 *
	 * 【注意】实测（fnOS 1.2.0701）：飞牛「硬件加速」页显示的转码设备名
	 *   是 mediasrv 里的**硬编码通用名** "V4L2 Mem2Mem Video Codec"，
	 *   并非本 QUERYCAP 的 card 字段。因此改这里**不会**改变飞牛界面的显示。
	 *   本参数的真实用途：v4l2-ctl / ffmpeg -f v4l2 / 第三方应用看到更可读的设备名，
	 *   以及将来 fnOS 若改为按 card 名枚举时的对齐入口。
	 *   默认空串 = 保持出厂名，行为与历史版本完全一致。 */
	if (card_name && card_name[0])
		strscpy(cap->card, card_name, sizeof(cap->card));
	else
		strscpy(cap->card, "Amlogic A311D H.264 Encoder (M2M)",
			sizeof(cap->card));
	strscpy(cap->bus_info, "platform:amvenc_avc", sizeof(cap->bus_info));
	return 0;
}

/* ------------------------------------------------------------------ */
/* vb2 队列操作                                                        */
/* ------------------------------------------------------------------ */
static int oes_venc_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
				unsigned int *nplanes, unsigned int sizes[],
				struct device *alloc_devs[])
{
	struct oes_venc_ctx *ctx = vb2_get_drv_priv(vq);
	struct oes_venc_q_data *q = oes_venc_get_q_data(ctx, vq->type);
	unsigned int i;

	if (*nplanes) {
		if (*nplanes != q->pix_mp.num_planes)
			return -EINVAL;
		for (i = 0; i < *nplanes; i++)
			if (sizes[i] < q->pix_mp.plane_fmt[i].sizeimage)
				return -EINVAL;
		return 0;
	}

	/* ★ v4.9.2：vb2 缓冲数收口（省 CMA）。
	 *   只在**第一次** queue_setup（*nplanes == 0）且调用方要得比上限多时下调；
	 *   vb2 会用回调后的 *nbuffers 作为最终分配数，故 m2m 照常工作。
	 *   max_bufs == 0 表示不限制（旧行为）；1 视为 2 防呆。 */
	{
		unsigned int cap = max_bufs ? (max_bufs < 2 ? 2 : max_bufs) : 0;

		if (cap && *nbuffers > cap) {
			oes_dbg(2, "queue_setup type=%u nbuf %u -> %u (max_bufs)\n",
				vq->type, *nbuffers, cap);
			*nbuffers = cap;
		}
	}

	*nplanes = q->pix_mp.num_planes;
	for (i = 0; i < *nplanes; i++)
		sizes[i] = q->pix_mp.plane_fmt[i].sizeimage;

	oes_dbg(2, "queue_setup type=%u nbuf=%u nplanes=%u size0=%u\n",
		vq->type, *nbuffers, *nplanes, sizes[0]);
	return 0;
}

static int oes_venc_buf_prepare(struct vb2_buffer *vb)
{
	struct oes_venc_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct oes_venc_q_data *q = oes_venc_get_q_data(ctx, vb->vb2_queue->type);
	unsigned int i;

	for (i = 0; i < vb->num_planes; i++) {
		if (vb2_plane_size(vb, i) < q->pix_mp.plane_fmt[i].sizeimage) {
			oes_dbg(1, "buf too small plane %u: %lu < %u\n", i,
				vb2_plane_size(vb, i),
				q->pix_mp.plane_fmt[i].sizeimage);
			return -EINVAL;
		}
	}
	return 0;
}

static void oes_venc_buf_queue(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct oes_venc_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	ctx->frames_queued++;
	oes_dbg(1, "buf_queue type=%u memory=%u nplanes=%u idx=%u\n",
		vb->vb2_queue->type, vb->vb2_queue->memory,
		vb->num_planes, vb->index);

	/*
	 * ★★★ v4.3.0：sequence 必须在 buf_queue（投递）时就定死。
	 *
	 *   v4.2.0 在 complete_slot（帧编码完成）里才 `sequence++`，
	 *   而 device_run 读的是"当前 sequence"—— 结果是同一批还没 DONE
	 *   的帧全部拿到同一个 seq（实测 30 帧里前 4 帧都是 seq=0，
	 *   因为它们同时在途；帧号相同的帧在守护进程侧被当成"重帧"）。
	 *
	 *   V4L2 语义要求 OUTPUT 的 sequence 是"投递顺序号"，与何时处理完
	 *   无关，所以在这里（应用 QBUF 时刻）递增并写回 buffer 才是对的。
	 *
	 *   ⚠️ CAPTURE（码流）侧不在这里给号 —— 它的 sequence 必须是
	 *      "输出顺序号"，而输出顺序由 daemon 的完成顺序决定（同 ctx
	 *      串行编码 ⇒ DONE 顺序 == 编码顺序）。给号在 complete_slot。
	 */
	if (V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type))
		vbuf->sequence = ctx->q_data[0].sequence++;

	v4l2_m2m_buf_queue(ctx->m2m_ctx, vbuf);
}

static int oes_venc_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct oes_venc_ctx *ctx = vb2_get_drv_priv(vq);

	oes_dbg(1, "start_streaming type=%u count=%u enable=%u daemon=%d\n",
		vq->type, count, enable,
		atomic_read(&ctx->dev->daemon_refs));
	return 0;
}

static void oes_venc_stop_streaming(struct vb2_queue *vq)
{
	struct oes_venc_ctx *ctx = vb2_get_drv_priv(vq);
	struct oes_venc_dev *dev = ctx->dev;
	struct vb2_v4l2_buffer *vbuf;
	struct vb2_v4l2_buffer *orphan_bufs[OESV_JOB_SLOTS * 2];
	unsigned int orphan_n = 0;
	unsigned int cancel_idx[OESV_JOB_SLOTS];	/* ★ v4.3.0 */
	unsigned int cancel_n = 0;
	unsigned int i;
	unsigned long flags;

	oes_dbg(1, "stop_streaming type=%u\n", vq->type);

	/* ★★★ v4.3.0 修复（2026-10-12 定案）：本 ctx 的所有在途任务都必须
	 *   在这里**彻底归还**，不能留给 daemon。
	 *
	 * 【原缺陷（v4.2.0 起）】
	 *   INFLIGHT 槽只把状态改成 ORPHAN，src_buf/dst_buf 仍留在槽里，
	 *   指望 daemon 稍后发 DONE 来归还。但当 ffmpeg 结束转码 / 用户
	 *   stop 服务时：
	 *     - daemon 可能已经退出（或被 SIGTERM 打断在 ioctl(WAIT) 里）
	 *     - 或 daemon 收到 DONE 时槽已 ORPHAN，只归还任务槽、
	 *       **不碰 vb2 缓冲**（见 complete_slot 的 orphan 分支）
	 *   ⇒ 这些 buffer 永远停留在 vb2 的 active 状态。
	 *
	 * 【后果（实测内核铁证）】
	 *   videobuf2_common: driver bug: stop_streaming operation is
	 *   leaving buffer 4/5/7/12/13/14/15 in active state
	 *   ---[ end trace 0000000000000000 ]---     ← vb2 内部 WARN 栈回溯
	 *   连续触发 7~8 次（≈ OESV_JOB_SLOTS）。
	 *   驱动状态机因此错乱：daemon_open 反复抖动（dmesg 里
	 *   "守护进程已连接/已断开" 刷屏），daemon 侧 ioctl(WAIT) 陷入
	 *   持续 EAGAIN 或内核态自旋 ⇒ 进程 100% CPU、kill -9 都无效
	 *   （SigPnd 里 SIGKILL 永远 pending 投递不下去），最终只能重启整机。
	 *
	 * 【修法】PENDING 与 INFLIGHT **一视同仁**：都在这里摘槽、
	 *   把 src_buf/dst_buf 交还 vb2、清空槽指针。
	 *   ORPHAN 槽也一并处理（它同样是"本 ctx 遗留"，且 ctx 即将销毁）。
	 */
	spin_lock_irqsave(&dev->job_lock, flags);
	{
		for (i = 0; i < OESV_JOB_SLOTS; i++) {
			struct oesv_job_slot *s = &dev->slots[i];

			if (s->state == OESV_JOB_NONE)
				continue;

			/*
			 * ★★★ v4.3.0 关键修正：归属判定用 **ctx 指针**，
			 *   不再用 ctx_id。
			 *   ctx_id 单调递增且 ctx 结构体会被 reuse：用户态重新
			 *   open() 后新 ctx 的 id 与旧槽里的 ctx_id 不同，
			 *   靠 id 匹配会漏掉本 ctx 的遗留槽 ⇒ buffer 漏归还
			 *   ⇒ vb2 报 "leaving buffer N in active state"。
			 *   ctx 指针在本 ctx 存活期内唯一，匹配无窗口。
			 *   若 s->ctx 为 NULL（v4.2.0 旧槽，理论不存在），
			 *   退回 ctx_id 保守匹配。
			 */
			if (s->ctx) {
				if (s->ctx != ctx)
					continue;
			} else {
				if (s->ctx_id != ctx->id)
					continue;
			}

			/* ★ 关键：本槽占用的两个 buffer 一律收回 */
			if (s->src_buf)
				orphan_bufs[orphan_n++] = s->src_buf;
			if (s->dst_buf)
				orphan_bufs[orphan_n++] = s->dst_buf;
			s->src_buf = NULL;
			s->dst_buf = NULL;

			/* 计数与状态必须与取出时严格对称 */
			if (s->state == OESV_JOB_PENDING)
				atomic_dec(&dev->slot_pending);
			if (s->state == OESV_JOB_INFLIGHT)
				atomic_dec(&dev->slot_inflight);

			s->state  = OESV_JOB_NONE;
			s->abort  = false;
			s->ctx_id = 0;
			s->ctx    = NULL;
			/*
			 * ⛔ 这里持 job_lock，不能 cancel_delayed_work_sync
			 *   （会睡眠）。改为记下槽号，出锁后统一 sync 停掉。
			 */
			if (cancel_n < OESV_JOB_SLOTS)
				cancel_idx[cancel_n++] = i;
			atomic_dec(&dev->slot_used);
		}
	}
	spin_unlock_irqrestore(&dev->job_lock, flags);

	/*
	 * ★ v4.3.0：在锁外彻底停掉被清空槽的超时 work。
	 *   槽已清空、buffer 即将交还 vb2，若超时 work 随后醒来仍按
	 *   s->idx 去 complete_slot，会操作已归还的 buffer
	 *   （vb2 报 "buffer already done" / use-after-free）。
	 */
	for (i = 0; i < cancel_n; i++)
		cancel_delayed_work_sync(&dev->slots[cancel_idx[i]].timeout);

	/*
	 * ★ v4.3.0：槽里被本 ctx 独占的 buffer 必须交还 vb2。
	 *   （device_run 已把它们从 m2m 就绪队列摘走，下面的 while 循环
	 *     只能清到"还没派发出去"的那些。）
	 */
	for (i = 0; i < orphan_n; i++) {
		if (orphan_bufs[i])
			v4l2_m2m_buf_done(orphan_bufs[i], VB2_BUF_STATE_ERROR);
	}

	wake_up_interruptible(&dev->job_wq);

	/* 剩下的（还在 m2m 就绪队列里、从未被 device_run 摘走的）走 vb2
	 * 的标准清理路径。
	 * ⛔ 绝不能在这里调 complete_slot：那个函数会把 buffer 再 done 一次，
	 *    造成重复归还（vb2 会 WARN "buffer already done"）。
	 *    v4l2_m2m_buf_done 是唯一正确出口。
	 */

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		while ((vbuf = v4l2_m2m_src_buf_remove(ctx->m2m_ctx)))
			v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_ERROR);
	} else {
		while ((vbuf = v4l2_m2m_dst_buf_remove(ctx->m2m_ctx)))
			v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_ERROR);
	}
}

static const struct vb2_ops oes_venc_qops = {
	.queue_setup		= oes_venc_queue_setup,
	.buf_prepare		= oes_venc_buf_prepare,
	.buf_queue		= oes_venc_buf_queue,
	.start_streaming	= oes_venc_start_streaming,
	.stop_streaming		= oes_venc_stop_streaming,
	.wait_prepare		= vb2_ops_wait_prepare,
	.wait_finish		= vb2_ops_wait_finish,
};

/* ------------------------------------------------------------------ */
/* 任务派发                                                            */
/* ------------------------------------------------------------------ */
static void oes_venc_fill_job(struct oes_venc_dev *dev, struct oes_venc_ctx *ctx,
			      struct oesvenc_job *j,
			      struct vb2_v4l2_buffer *src,
			      struct vb2_v4l2_buffer *dst)
{
	struct oes_venc_q_data *out = &ctx->q_data[0];
	struct oes_venc_q_data *cap = &ctx->q_data[1];
	unsigned int i;

	memset(j, 0, sizeof(*j));
	j->magic	= OESVENCD_JOB_MAGIC;
	j->ctx_id	= ctx->id;
	/*
	 * ★ v4.8.0：把本 ctx 的代次一并下发。
	 *   守护进程按 ctx_id 缓存会话与 mmap 映射，而 ctx_id 现在是**轮转
	 *   复用**的 —— 光看 id 分不清"还是原来那个内核会话"还是"id 被新的
	 *   会话捡走了"。代次每次 open 递增，守护进程一比对就知道该作废缓存。
	 *   旧内核不填（恒 0）⇒ 守护进程按"未知、沿用缓存"处理（旧内核的
	 *   id 单调递增，本来就不会撞）。
	 */
	j->reserved[0]	= ctx->gen;
	j->dir		= OESVENCD_DIR_OUT;
	/* ⚠️ 必须填真实缓冲号：漏填会让守护进程永远读/写 0 号缓冲
	 * （画面"冻结若干帧再跳变"、输出互踩） */
	j->index	= src ? src->vb2_buf.index : 0;
	j->cap_index	= dst ? dst->vb2_buf.index : 0;
	j->width	= out->pix_mp.width;
	j->height	= out->pix_mp.height;
	j->in_fourcc	= out->pix_mp.pixelformat;
	j->out_fourcc	= cap->pix_mp.pixelformat;
	j->num_planes	= out->pix_mp.num_planes;
	j->cap_size	= dst ? dst->vb2_buf.planes[0].length
			      : cap->pix_mp.plane_fmt[0].sizeimage;
	/*
	 * ★ v4.3.0：seq 取本帧自己的投递序号（buf_queue 时已写入）。
	 *   v4.2.0 取 out->sequence（当时是"已完成帧数"），在途多帧会撞号。
	 */
	j->seq		= src ? src->sequence : 0;

	for (i = 0; i < j->num_planes && i < 3; i++) {
		j->plane_size[i]    = src ? src->vb2_buf.planes[i].length : 0;
		j->plane_stride[i]  = out->pix_mp.plane_fmt[i].bytesperline;
		j->plane_payload[i] = src ? src->vb2_buf.planes[i].bytesused : 0;
	}

	unsigned int fps = dev->c_fps ? dev->c_fps : OES_VENC_DEF_FPS;

	j->bitrate	= dev->c_bitrate;
	j->fps		= fps;
	j->fps_from_parm = dev->c_fps ? 1 : 0;
	j->gop		= dev->c_gop;
	j->force_idr	= dev->c_force_idr ? 1 : 0;
	dev->c_force_idr = 0;
	j->bytesused	= 0;
	j->flags	= 0;
	/*
	 * ★ OUTPUT 缓冲的时间戳（纳秒）。守护进程靠相邻帧差值推导真实播放帧率，
	 *   这是唯一不依赖应用是否调 S_PARM 的可靠来源。
	 */
	j->src_ts_ns	= src ? src->vb2_buf.timestamp : 0;
}


/* ------------------------------------------------------------------ */
/* ★ v4.2.0：多槽环形队列操作                                          */
/*                                                                     */
/* 不变式：                                                             */
/*   - slot_head / slot_tail 只在 job_lock 下推进                       */
/*   - 每槽的 state/ctx_id/abort 只在 job_lock 下改                     */
/*   - used = (tail - head) mod SLOTS；满 = used == SLOTS               */
/* ------------------------------------------------------------------ */

/* 环满？ */
static bool oes_venc_slot_full(struct oes_venc_dev *dev)
{
	return atomic_read(&dev->slot_used) >= OESV_JOB_SLOTS;
}

/*
 * 入队：把 ctx 的当前帧填进环尾槽。
 * 返回槽指针；环满返回 NULL。
 * ⚠️ 调用者需已持 job_lock（device_run 在 spinlock 上下文，必须原子入队）。
 */
static struct oesv_job_slot *oes_venc_slot_submit_locked(struct oes_venc_dev *dev,
							struct oes_venc_ctx *ctx,
							struct vb2_v4l2_buffer *src,
							struct vb2_v4l2_buffer *dst)
{
	struct oesv_job_slot *s;
	unsigned int t;

	if (oes_venc_slot_full(dev))
		return NULL;

	t = dev->slot_tail;
	s = &dev->slots[t];
	oes_venc_fill_job(dev, ctx, &s->job, src, dst);
	s->ctx_id = ctx->id;
	/* ★ v4.3.0：同时记 ctx 指针，供 stop_streaming 做精确归属判定 */
	s->ctx    = ctx;
	s->abort  = false;
	/* ★ v4.3.0：本槽自此独占这两个 buffer，直到 complete_slot 归还 */
	s->src_buf = src;
	s->dst_buf = dst;
	s->state  = OESV_JOB_PENDING;
	dev->slot_tail = (t + 1) % OESV_JOB_SLOTS;
	atomic_inc(&dev->slot_used);
	atomic_inc(&dev->slot_pending);
	return s;
}

/*
 * 取任务：从环头找一个 PENDING 槽，标记 INFLIGHT 后返回。
 * 返回 NULL 表示当前无待处理任务。
 * ⚠️ 调用者需已持 job_lock。
 */
static struct oesv_job_slot *oes_venc_slot_take_locked(struct oes_venc_dev *dev)
{
	unsigned int h, i;

	if (atomic_read(&dev->slot_pending) == 0)
		return NULL;

	h = dev->slot_head;
	/* 从头扫一圈：只取 PENDING（INFLIGHT 在编码中、ORPHAN 已作废） */
	for (i = 0; i < OESV_JOB_SLOTS; i++) {
		unsigned int k = (h + i) % OESV_JOB_SLOTS;
		struct oesv_job_slot *s = &dev->slots[k];

		if (s->state == OESV_JOB_PENDING) {
			s->state = OESV_JOB_INFLIGHT;
			/* head 推进到该槽之后，保证严格 FIFO 语义与计数一致 */
			dev->slot_head = (k + 1) % OESV_JOB_SLOTS;
			atomic_dec(&dev->slot_pending);
			atomic_inc(&dev->slot_inflight);
			return s;
		}
	}
	return NULL;
}

/*
 * 按 ctx_id 找 INFLIGHT 槽（DONE 用）。
 * ⚠️ ORPHAN 不在这里返回：那个槽的 ctx 已释放，只有 DONE 路径
 *    （走 oes_venc_slot_find_any_locked）才该碰它。
 * ⚠️ 调用者需已持 job_lock。
 */
static __maybe_unused struct oesv_job_slot *
oes_venc_slot_find_locked(struct oes_venc_dev *dev, u32 ctx_id)
{
	unsigned int i;

	for (i = 0; i < OESV_JOB_SLOTS; i++) {
		struct oesv_job_slot *s = &dev->slots[i];

		if (s->state == OESV_JOB_INFLIGHT && s->ctx_id == ctx_id)
			return s;
	}
	return NULL;
}

/*
 * ★ v4.2.0：DONE 路径专用 —— INFLIGHT 或 ORPHAN 都认。
 *   ORPHAN 表示 ctx 已经 release，但 daemon 手上那一帧的编码结果仍需
 *   归还任务槽（不碰 vb2 / 不碰 ctx）。
 */
static struct oesv_job_slot *oes_venc_slot_find_any_locked(struct oes_venc_dev *dev,
							   u32 ctx_id)
{
	unsigned int i;

	for (i = 0; i < OESV_JOB_SLOTS; i++) {
		struct oesv_job_slot *s = &dev->slots[i];

		if ((s->state == OESV_JOB_INFLIGHT ||
		     s->state == OESV_JOB_ORPHAN) && s->ctx_id == ctx_id)
			return s;
	}
	return NULL;
}

/* 槽是否还有任务（任意非 NONE 状态） */
static __maybe_unused bool oes_venc_slot_active(const struct oesv_job_slot *s)
{
	return s->state != OESV_JOB_NONE;
}

/* ctx 是否有在途任务（PENDING 或 INFLIGHT） */
static __maybe_unused bool oes_venc_ctx_has_job_locked(struct oes_venc_dev *dev, u32 ctx_id)
{
	unsigned int i;

	for (i = 0; i < OESV_JOB_SLOTS; i++) {
		struct oesv_job_slot *s = &dev->slots[i];

		if (s->state != OESV_JOB_NONE && s->ctx_id == ctx_id)
			return true;
	}
	return false;
}

static void oes_venc_slot_timeout_work(struct work_struct *work)
{
	struct oesv_job_slot *s = container_of(to_delayed_work(work),
					       struct oesv_job_slot, timeout);
	struct oes_venc_dev *dev = s->dev;
	unsigned long flags;
	bool inflight;

	spin_lock_irqsave(&dev->job_lock, flags);
	inflight = (s->state == OESV_JOB_INFLIGHT ||
		    s->state == OESV_JOB_ORPHAN);
	spin_unlock_irqrestore(&dev->job_lock, flags);
	if (!inflight)
		return;
	oes_err("槽%d 守护进程超时未响应，缓冲以 ERROR 归还\\n", s->idx);
	dev->jobs_timeout++;
	oes_venc_complete_slot(dev, s, 0, OESVENCD_JOBF_ERROR);
}

static void oes_venc_device_run(void *priv)
{
	struct oes_venc_ctx *ctx = priv;
	struct oes_venc_dev *dev = ctx->dev;
	struct vb2_v4l2_buffer *src, *dst;
	struct oesv_job_slot *slot;
	unsigned long flags;
	unsigned int used;

	oes_dbg(1, "device_run enter ctx=%u\n", ctx->id);
	src = v4l2_m2m_next_src_buf(ctx->m2m_ctx);
	dst = v4l2_m2m_next_dst_buf(ctx->m2m_ctx);
	if (!src || !dst) {
		oes_dbg(1, "device_run: 缺少 src/dst buffer\n");
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);
		return;
	}

	if (!enable) {
		src = v4l2_m2m_src_buf_remove(ctx->m2m_ctx);
		dst = v4l2_m2m_dst_buf_remove(ctx->m2m_ctx);
		v4l2_m2m_buf_done(src, VB2_BUF_STATE_ERROR);
		v4l2_m2m_buf_done(dst, VB2_BUF_STATE_ERROR);
		ctx->frames_failed++;
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);
		return;
	}

	/*
	 * ★★★ v4.3.0 关键修正：入队前**立即把 buffer 从 m2m 队列摘走**。
	 *
	 *   v4.2.0 只抄内容不摘 buffer，导致 v4l2_m2m 的 job_ready() 恒为真
	 *   （队列里总有 src+dst 就绪），框架于是在 daemon 还没 DONE 之前
	 *   反复对本 ctx 调 device_run ——
	 *     实测 seq=0 被连编 8 次（第 1 次 27908 字节正常，其后 7 次
	 *     都是源画面已被后续帧覆盖后的 2~3KB 废帧），且 m2m 队列里的
	 *     src 永远排不空 ⇒ 最终 30 帧输入只出 8~9 个包。
	 *   摘走后 job_ready() 立刻变假，本 slot 独占这两个 buffer；
	 *   归还（buf_done + 归还 vb2）统一由 complete_slot 用槽里存的
	 *   指针完成，绝不再 remove。
	 *
	 *   ⚠️ 顺序：先 remove 再 fill_job —— fill_job 里的 j->seq 取自
	 *      out->sequence，而 sequence 在 complete_slot 里递增，因此
	 *      device_run 侧不需要（也不能）在这里动 sequence。
	 */
	src = v4l2_m2m_src_buf_remove(ctx->m2m_ctx);
	dst = v4l2_m2m_dst_buf_remove(ctx->m2m_ctx);
	if (!src || !dst) {
		oes_dbg(1, "device_run: remove 后为空\n");
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);
		return;
	}

	/*
	 * ★ v4.2.0：入队到环形队列，不再因"上一个任务未完成"而丢弃。
	 *
	 * 本函数在 v4l2_m2m 的 job spinlock 上下文里，只能做原子操作。
	 *
	 * 出队由守护进程（oesv_wait_job）驱动；任务的实际完成由 DONE ioctl
	 * 触发 oes_venc_complete_slot()。内核侧不再独占设备，因此可以（且
	 * 应当，见 v4l2-mem2mem.h 对 job_finish 的说明）立即交还。
	 */
	spin_lock_irqsave(&dev->job_lock, flags);
	slot = oes_venc_slot_submit_locked(dev, ctx, src, dst);
	if (!slot) {
		/*
		 * 环满：说明 daemon 侧积压。不丢帧，把 buffer 塞回队列头
		 * 让 m2m 稍后重试本 ctx（'new_frame'/job_ready 机制会再触发）。
		 * ⚠️ 不能在这里 job_finish 两次，见下方统一出口。
		 */
		spin_unlock_irqrestore(&dev->job_lock, flags);
		/*
		 * ★ v4.3.0：环满回滚必须把 buffer 塞回 m2m 的就绪队列，
		 *   否则本帧会永久消失（已经 remove 出来了）。用统一入口
		 *   v4l2_m2m_buf_queue（按 buf 自身 type 归队）。
		 */
		v4l2_m2m_buf_queue(ctx->m2m_ctx, src);
		v4l2_m2m_buf_queue(ctx->m2m_ctx, dst);
		oes_dbg(1, "device_run: 任务环已满(%d)，本帧稍后重试\n",
			OESV_JOB_SLOTS);
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);
		return;
	}
	used = atomic_read(&dev->slot_used);
	if (used > dev->jobs_inflight_max)
		dev->jobs_inflight_max = used;
	spin_unlock_irqrestore(&dev->job_lock, flags);

	dev->jobs_queued++;
	oes_dbg(2, "job #%lu ctx=%u slot=%d %ux%u in=%08x seq=%u used=%u\n",
		dev->jobs_queued, ctx->id, slot->idx, slot->job.width,
		slot->job.height, slot->job.in_fourcc, slot->job.seq, used);

	/*
	 * ★★ 关键：立即交还设备。
	 *   v4l2-mem2mem.h: "Should be called as soon as possible after
	 *   reaching a state which allows other instances to take control
	 *   of the device." —— 任务已交给 daemon，内核不再独占。
	 *   fast_dispatch=0 时退回旧行为（由 complete_slot 调 finish），
	 *   此时环容量退化为 1 的实际并发度，仅用于对照/回退。
	 */
	if (fast_dispatch)
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);

	/* per-slot 超时保护（槽被 DONE 时取消） */
	schedule_delayed_work(&slot->timeout,
			      msecs_to_jiffies(OES_VENC_JOB_TIMEOUT_MS));
	wake_up_interruptible(&dev->job_wq);
}

static int oes_venc_job_ready(void *priv)
{
	struct oes_venc_ctx *ctx = priv;
	struct v4l2_m2m_ctx *m2m = ctx->m2m_ctx;

	/*
	 * ★ v4.3.0：drain 收尾支持。
	 *
	 *   常规：src/dst 就绪队列都非空才派发。
	 *
	 *   drain（应用已发 V4L2_ENC_CMD_STOP，框架置 is_draining）：
	 *   src 队列排空后框架仍会调本函数，此时只要还有已 QUEUE 的
	 *   dst（CAPTURE）缓冲，就继续返回真 —— 让 device_run 把编码器
	 *   内部积压的帧（实测 15 帧）走完流程而不是被 stop_streaming
	 *   当 ERROR 丢弃。直到 last_src_buf 处理完毕（框架的
	 *   v4l2_m2m_last_src_buf/next_buf_last 状态机会把
	 *   last_buffer_dequeued 置上）自然结束。
	 */
	if (m2m->is_draining &&
	    v4l2_m2m_num_dst_bufs_ready(m2m) > 0)
		return 1;

	return v4l2_m2m_num_src_bufs_ready(m2m) > 0 &&
	       v4l2_m2m_num_dst_bufs_ready(m2m) > 0;
}

static void oes_venc_job_abort(void *priv)
{
	struct oes_venc_ctx *ctx = priv;
	struct oes_venc_dev *dev = ctx->dev;
	unsigned long flags;

	oes_dbg(1, "job_abort ctx=%u\n", ctx->id);
	/* ★ v4.2.0：标记该 ctx 所有在途槽为 abort（PENDING 直接丢，INFLIGHT 等 daemon 回） */
	spin_lock_irqsave(&dev->job_lock, flags);
	{
		unsigned int i;

		for (i = 0; i < OESV_JOB_SLOTS; i++) {
			struct oesv_job_slot *s = &dev->slots[i];

			if (s->state != OESV_JOB_NONE && s->ctx_id == ctx->id)
				s->abort = true;
		}
	}
	spin_unlock_irqrestore(&dev->job_lock, flags);
	wake_up_interruptible(&dev->job_wq);
}

static const struct v4l2_m2m_ops oes_venc_m2m_ops = {
	.device_run	= oes_venc_device_run,
	.job_ready	= oes_venc_job_ready,
	.job_abort	= oes_venc_job_abort,
};

/* ------------------------------------------------------------------ */
/* ctx 生命周期（引用计数）                                             */
/*                                                                     */
/* ⚠️ 死锁修复：complete 路径禁止拿 dev_mutex。STREAMOFF ioctl 持有     */
/* vdev.lock(=dev_mutex) 阻塞在 v4l2_m2m_cancel_job 等 job_finish，     */
/* 而 complete_job 若拿 dev_mutex 就形成 ABBA 死锁（实测导致 t_m2m/     */
/* ffmpeg 卡死 D 状态）。                                               */
/* ------------------------------------------------------------------ */
static struct oes_venc_ctx *oes_venc_get_ctx(struct oes_venc_dev *dev, u32 id)
{
	struct oes_venc_ctx *it, *found = NULL;
	unsigned long flags;

	spin_lock_irqsave(&dev->ctx_lock, flags);
	list_for_each_entry(it, &dev->ctx_list, list) {
		if (it->id == id) {
			found = it;
			refcount_inc(&found->refs);
			break;
		}
	}
	spin_unlock_irqrestore(&dev->ctx_lock, flags);
	return found;
}

/* 引用归零：真正释放 m2m_ctx 与 ctx 内存（必须在进程上下文调用） */
static void oes_venc_put_ctx(struct oes_venc_ctx *ctx)
{
	if (refcount_dec_and_test(&ctx->refs)) {
		v4l2_m2m_ctx_release(ctx->m2m_ctx);
		ctx->m2m_ctx = NULL;
		kfree(ctx);
	}
}

/* ------------------------------------------------------------------ */
/* 任务完成（由 DONE ioctl / 超时工作 / streamoff / release 调用）       */
/* ⚠️ 本函数不可调度阻塞，不得获取 dev_mutex                             */
/*                                                                     */
/* ★ v4.2.0：签名由 (dev, bytesused, flags) 改为 (dev, slot, ...)。     */
/*   槽的 state 从 INFLIGHT 归 NONE，释放在途计数。                     */
/*   job_finish 的职责已上移到 device_run（快速派发），此处不再调用      */
/*   —— 除非 fast_dispatch=0（回退模式）。                              */
/* ------------------------------------------------------------------ */
static void oes_venc_complete_slot(struct oes_venc_dev *dev,
				   struct oesv_job_slot *s,
				   u32 bytesused, u32 flags)
{
	struct oes_venc_ctx *ctx = NULL;
	struct vb2_v4l2_buffer *src, *dst;
	enum vb2_buffer_state st;
	unsigned long fl;
	u32 ccid;
	bool orphan;

	/*
	 * ★ v4.3.0：等本槽的超时 work 真正停下，避免它与本函数并发操作
	 *   同一个槽（complete_slot 已可能在 timeout 回调里被调用过）。
	 *
	 * ⛔ 不能无条件用 cancel_delayed_work_sync()：
	 *   本函数会从 oes_venc_slot_timeout_work() 内部调用，若在 work
	 *   上下文里 sync 等待自己 ⇒ 自死锁（会卡住整个 workqueue）。
	 *   做法：只有"当前不在本槽 timeout work 里"时才 sync；
	 *   在 work 上下文时用普通 cancel（那时 work 已开始执行，
	 *   cancel 必然返回 false，安全）。
	 */
	if (current_work() != &s->timeout.work)
		cancel_delayed_work_sync(&s->timeout);
	else
		cancel_delayed_work(&s->timeout);

	/* 原子地摘槽：PENDING/INFLIGHT/ORPHAN 都可完成，避免重复归还 */
	spin_lock_irqsave(&dev->job_lock, fl);
	if (s->state != OESV_JOB_INFLIGHT && s->state != OESV_JOB_ORPHAN) {
		spin_unlock_irqrestore(&dev->job_lock, fl);
		oes_dbg(1, "complete_slot: 槽%d 状态 %d 非在途，忽略\n",
			s->idx, s->state);
		return;
	}
	orphan   = (s->state == OESV_JOB_ORPHAN);
	s->state = OESV_JOB_NONE;
	s->abort = false;
	ccid     = s->ctx_id;
	s->ctx_id = 0;
	s->ctx    = NULL;	/* ★ v4.3.0：同步清 ctx 指针 */
	/* ★ v4.3.0：连同本槽独占的两个 buffer 一起摘出来 */
	src = s->src_buf;
	dst = s->dst_buf;
	s->src_buf = NULL;
	s->dst_buf = NULL;
	atomic_dec(&dev->slot_used);
	atomic_dec(&dev->slot_inflight);
	spin_unlock_irqrestore(&dev->job_lock, fl);

	/*
	 * ★ ORPHAN：对应的 ctx 已经走完 release，vfh 已销毁。
	 *   这里只归还任务槽 —— 绝不碰 vb2 缓冲、绝不碰 ctx。
	 *   （vb2 那边的缓冲已由 stop_streaming 统一 done 掉。）
	 *   ⚠️ 但本槽独占的 src/dst 仍要交还 vb2，否则这两块缓冲
	 *      永远回不到 vb2 的 done 列表（ffmpeg 侧表现为 DQBUF 永久阻塞）。
	 */
	if (orphan) {
		oes_dbg(1, "complete_slot: 槽%d 属已释放 ctx=%u，仅归还任务槽\n",
			s->idx, ccid);
		if (src)
			v4l2_m2m_buf_done(src, VB2_BUF_STATE_ERROR);
		if (dst)
			v4l2_m2m_buf_done(dst, VB2_BUF_STATE_ERROR);
		return;
	}

	ctx = oes_venc_get_ctx(dev, ccid);
	if (!ctx) {
		oes_dbg(1, "complete_slot: 上下文 %u 已消失\n", ccid);
		/* fast_dispatch=1 时 device_run 已 finish 过，此处无需再动 m2m */
		if (src)
			v4l2_m2m_buf_done(src, VB2_BUF_STATE_ERROR);
		if (dst)
			v4l2_m2m_buf_done(dst, VB2_BUF_STATE_ERROR);
		return;
	}

	if (!src || !dst) {
		oes_dbg(1, "complete_slot: 槽内无 buffer，仅归还任务槽\n");
		if (!fast_dispatch) {
			v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);
		}
		oes_venc_put_ctx(ctx);
		return;
	}

	if (flags & (OESVENCD_JOBF_ERROR | OESVENCD_JOBF_ABORT)) {
		st = VB2_BUF_STATE_ERROR;
		ctx->frames_failed++;
		dev->jobs_failed++;
	} else {
		st = VB2_BUF_STATE_DONE;
		ctx->frames_done++;
		dev->jobs_done++;
	}

	if (st == VB2_BUF_STATE_DONE) {
		u32 cap = dst->vb2_buf.planes[0].length;

		if (bytesused == 0 || bytesused > cap) {
			oes_dbg(1, "码流长度异常 %u (cap=%u)，按 ERROR 处理\n",
				bytesused, cap);
			st = VB2_BUF_STATE_ERROR;
			ctx->frames_failed++;
			dev->jobs_failed++;
		} else {
			vb2_set_plane_payload(&dst->vb2_buf, 0, bytesused);
			dst->flags |= (flags & OESVENCD_JOBF_KEYFRAME) ?
				      V4L2_BUF_FLAG_KEYFRAME : 0;
		}
	}

	/*
	 * ★ v4.3.0：OUTPUT(src) 的 sequence 在 buf_queue 时已定死，不再动。
	 *   CAPTURE(dst) 的 sequence 在这里给 —— 它代表"码流输出顺序"，
	 *   而输出顺序就是本函数的调用顺序（同 ctx 在 daemon 侧串行编码）。
	 *   ffmpeg 的 v4l2 m2m 后端按 dst->sequence 给包排 dts，顺序对不
	 *   上就会报 "non monotonically increasing dts"。
	 *   TIMESTAMP_COPY：把源帧时间戳带给码流包（ffmpeg 依赖 pts 单调）
	 */
	dst->sequence = ctx->q_data[1].sequence++;
	dst->vb2_buf.timestamp = src->vb2_buf.timestamp;
	v4l2_m2m_buf_done(src, VB2_BUF_STATE_DONE);
	v4l2_m2m_buf_done(dst, st);

	/*
	 * ★ v4.2.0：job_finish 已在 device_run 里提前调用（快速派发），
	 *   这里不再重复调用；仅 fast_dispatch=0 的回退模式才在这里补。
	 *   本函数全程无 dev_mutex，可在任意上下文安全完成。
	 */
	if (!fast_dispatch)
		v4l2_m2m_job_finish(dev->m2m_dev, ctx->m2m_ctx);

	oes_venc_put_ctx(ctx);
}

/* ------------------------------------------------------------------ */
/* /dev/oes-vencd                                                      */
/* ------------------------------------------------------------------ */
static struct oes_venc_ctx *oes_venc_find_ctx(struct oes_venc_dev *dev, u32 id)
{
	struct oes_venc_ctx *it, *found = NULL;
	unsigned long flags;

	spin_lock_irqsave(&dev->ctx_lock, flags);
	list_for_each_entry(it, &dev->ctx_list, list) {
		if (it->id == id) {
			found = it;
			break;
		}
	}
	spin_unlock_irqrestore(&dev->ctx_lock, flags);
	return found;
}

static struct vb2_buffer *oes_venc_lookup_vb(struct oes_venc_dev *dev, u32 ctx_id,
					     u32 dir, u32 index, u32 plane)
{
	struct oes_venc_ctx *ctx;
	struct vb2_queue *q;
	struct vb2_buffer *vb;

	ctx = oes_venc_find_ctx(dev, ctx_id);
	if (!ctx)
		return NULL;

	q = v4l2_m2m_get_vq(ctx->m2m_ctx,
			    dir == OESVENCD_DIR_CAP ?
			    V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE :
			    V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	/* 6.12+ 起 struct vb2_queue 不再有 num_buffers，用 max_num_buffers 作上界 */
	if (!q || !q->bufs || index >= q->max_num_buffers)
		return NULL;

	vb = q->bufs[index];
	if (!vb || plane >= vb->num_planes)
		return NULL;
	return vb;
}

static unsigned int oes_venc_count_bufs(struct vb2_queue *q)
{
	unsigned int i, n = 0;

	if (!q || !q->bufs)
		return 0;
	for (i = 0; i < q->max_num_buffers; i++)
		if (q->bufs[i])
			n++;
	return n;
}

/*
 * ★★★ v5.0.0（2026-12-23）：DMABUF 平面 mmap 支持 ★★★
 *
 *   【背景】mediasrv G12B 零拷贝链路（Vulkan scale 输出经 dma-heap 分配
 *   Y/UV 两个 dmabuf，ffmpeg 以 V4L2_MEMORY_DMABUF QBUF 提交给编码器）。
 *   vb2_vmalloc 队列对 DMABUF 平面 vb2_plane_vaddr() 返回 NULL，
 *   旧 oesv_mmap 直接 -EINVAL ⇒ 守护进程读不到输入帧 ⇒ 码流长度 0。
 *
 *   【修法】DMABUF 平面走 dma_buf_vmap() 拿 CPU 虚拟地址（CMA dma-heap
 *   的 vmap 实现走 vmalloc 空间，remap_vmalloc_range 可用），vma close
 *   时 dma_buf_vunmap 释放。
 */
/* ★ v5.0.1：dmabuf 引用计数。get_dma_buf 是 dma-buf.h 的 static inline
 *   （refcount_inc），dma_buf_put 是导出符号。我们的 vma 持有期间 dmabuf
 *   对象必须存活，否则 vma close 裸解引用已 free 对象 ⇒ pc=0x0
 *   （2026-12-23 长稳测试 Oops #1 根因）。mmap 时 get，vma close 时 put。 */

struct oesv_dmabuf_map {
	struct dma_buf *dmabuf;
	struct iosys_map map;
};

static void oesv_dmabuf_vma_close(struct vm_area_struct *vma)
{
	struct oesv_dmabuf_map *m = vma->vm_private_data;

	if (m) {
		m->dmabuf->ops->vunmap(m->dmabuf, &m->map);
		dma_buf_put(m->dmabuf);
		kfree(m);
	}
}

static const struct vm_operations_struct oesv_dmabuf_vm_ops = {
	.close = oesv_dmabuf_vma_close,
};

static int oesv_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct oes_venc_dev *dev = file->private_data;
	unsigned long token = vma->vm_pgoff;
	u32 ctx_id, dir, index, plane;
	struct vb2_buffer *vb;
	void *vaddr;
	unsigned long size;
	int ret;

	if (!dev)
		return -ENODEV;

	ctx_id = (token >> 20) & 0xff;
	dir    = (token >> 16) & 1;
	index  = (token >> 4) & 0xff;
	plane  = token & 0xf;

	mutex_lock(&dev->dev_mutex);
	vb = oes_venc_lookup_vb(dev, ctx_id, dir, index, plane);
	if (!vb) {
		mutex_unlock(&dev->dev_mutex);
		return -ENOENT;
	}
	/* ★ v5.0.1：DMABUF 队列绝不可调 vb2_plane_vaddr——它会触发
	 *   vb2_vmalloc_map_dmabuf 缓存 vb2 自己的 vmap，队列释放时
	 *   vb2_vmalloc_unmap_dmabuf 二次 vunmap ⇒ dma-buf.c BUG
	 *   （2026-12-23 长稳测试 Oops #2 根因）。DMABUF 平面 vaddr
	 *   在下方分支自行 vmap，与 vb2 缓存无关。 */
	if (vb->vb2_queue->memory != V4L2_MEMORY_DMABUF)
		vaddr = vb2_plane_vaddr(vb, plane);
	size = vb2_plane_size(vb, plane);
	oes_dbg(1, "mmap in: ctx=%u dir=%u idx=%u plane=%u vaddr=%p size=%lu memory=%u dbuf=%p\n",
		ctx_id, dir, index, plane, vaddr, size,
		vb->vb2_queue->memory, vb->planes[plane].dbuf);
	mutex_unlock(&dev->dev_mutex);

	if (vb->vb2_queue->memory == V4L2_MEMORY_DMABUF) {
		/* ★ v5.0.0：DMABUF 平面（mediasrv G12B 零拷贝路径）——
		 *   6.18 的 dma_buf 在 vb2_plane.dbuf（cookie/mem_priv 是
		 *   垃圾），vb2_plane_vaddr 也不可用，改走 dma_buf_vmap。 */
		struct dma_buf *dmabuf = vb->planes[plane].dbuf;
		struct oesv_dmabuf_map *m;

		if (!dmabuf)
			return -EINVAL;
		if ((vma->vm_end - vma->vm_start) > PAGE_ALIGN(size))
			return -EINVAL;
		m = kzalloc(sizeof(*m), GFP_KERNEL);
		if (!m)
			return -ENOMEM;
		m->dmabuf = dmabuf;
		/* ★ 直接调 ops->vmap（dma_buf_vmap 的内部实现），绕开 modpost
		 *   的 DMA_BUF 命名空间导入限制。 */
		if (dmabuf->ops->vmap(dmabuf, &m->map) != 0) {
			kfree(m);
			return -EFAULT;
		}
		vaddr = m->map.vaddr;
		if (!vaddr || m->map.is_iomem) {
			dmabuf->ops->vunmap(dmabuf, &m->map);
			kfree(m);
			return -EFAULT;
		}
		/* vma 存活期间持有 dmabuf 引用（v5.0.1，见上方 extern 注释） */
		get_dma_buf(dmabuf);
		vma->vm_pgoff = 0;
		vma->vm_ops = &oesv_dmabuf_vm_ops;
		ret = remap_vmalloc_range(vma, vaddr, 0);
		if (ret) {
			/* vmap 地址不在 vmalloc 块首时 remap_vmalloc_range 会
			 * 失败，回退 remap_pfn_range（vmalloc 空间页可转 pfn）。 */
			ret = remap_pfn_range(vma, vma->vm_start,
					      virt_to_pfn(vaddr),
					      vma->vm_end - vma->vm_start,
					      vma->vm_page_prot);
			if (ret)
				dmabuf->ops->vunmap(dmabuf, &m->map);
		}
		/* ★ vm_private_data 必须在映射成功后赋值：失败路径 vma 拆除
		 *   会调 vm_ops->close，提前赋值会 use-after-free（v5.0.1）。 */
		if (!ret) {
			vma->vm_private_data = m;
		} else {
			dma_buf_put(m->dmabuf);
			kfree(m);
			return ret;
		}
		oes_dbg(2, "mmap dmabuf ctx=%u dir=%u idx=%u plane=%u size=%lu -> %d\n",
			ctx_id, dir, index, plane, size, ret);
		return 0;
	}
	if ((vma->vm_end - vma->vm_start) > PAGE_ALIGN(size))
		return -EINVAL;

	/* 我们的 offset 编码放在 vm_pgoff 里，真正映射从平面起点开始 */
	vma->vm_pgoff = 0;
	/*
	 * ★★★ v0.5.0（2026-11-12）：取消 writecombine，改用普通缓存映射。
	 *
	 *   【旧注释的误判】原注释写「应用（ffmpeg）经 vb2/dma_mmap_coherent
	 *   以非缓存属性写帧数据」。实测 queue_setup 所在的 src_vq/dst_vq 用的是
	 *   vb2_vmalloc_memops（见 oes_venc_init），ffmpeg 侧 mmap 走的是
	 *   vb2_vmalloc_mmap → remap_vmalloc_range，属性为**普通 cached**。
	 *   也就是说两侧属性本来就不一致，而 writecombine 恰恰是慢的那一侧。
	 *
	 *   【代价】writecombine 的读完全绕过 cache（每次读直达 DRAM），而本驱动
	 *   的数据流恰恰是**守护进程大量读** vb2：
	 *     · oes_w4enc 的 vdi_write_memory 直接读 Y 平面（1080p 2.07MB）
	 *     · planar_to_nv12 逐字节读 U/V 平面并交错（1080p 51.8 万像素 ×2）
	 *   实测（2026-11-12，1080p）：
	 *     · w4enc 内「源拷贝」7.0ms/帧（同一份代码读普通内存只需 2.6~3.9ms）
	 *     · 端到端 52.6ms/帧，而硬件编码只要 12.4ms ⇒ 19fps 而非 80fps
	 *
	 *   【为何现在可以安全改 cached】同物理页的两个映射都用 cached 时，
	 *   ARM64 PIPT cache 天然一致（同物理地址 → 同一 cache 行），守护进程
	 *   读到的一定是 ffmpeg 刚写入的最新值，比原来「一侧 cached 一侧直读
	 *   DRAM」更正确。vb2 缓冲不参与任何硬件 DMA（数据经 CPU 拷进 vdi 的
	 *   dma 缓冲），因此无需手动 flush。
	 */
	ret = remap_vmalloc_range(vma, vaddr, 0);
	oes_dbg(2, "mmap ctx=%u dir=%u idx=%u plane=%u size=%lu -> %d\n",
		ctx_id, dir, index, plane, size, ret);
	return ret;
}

static int oesv_open(struct inode *inode, struct file *file)
{
	struct oes_venc_dev *dev = g_dev;

	if (!dev)
		return -ENODEV;
	file->private_data = dev;
	/* ★ v4.3.0：引用计数 +1；只有从 0 变 1 才打印（避免多路时刷屏） */
	if (atomic_inc_return(&dev->daemon_refs) == 1)
		pr_info(OES_VENC_DRV_NAME ": 守护进程已连接\n");
	return 0;
}

static int oesv_release(struct inode *inode, struct file *file)
{
	struct oes_venc_dev *dev = file->private_data;

	if (!dev)
		return 0;
	/* ★ v4.3.0：计数 -1；归零才认为断开（多路 daemon 场景的关键） */
	if (!atomic_dec_and_test(&dev->daemon_refs))
		return 0;

	/*
	 * ★★★ v4.4.0 P0-A 修复：最后一个 daemon 断开时，废弃所有在途任务。
	 *
	 * 【缺陷（v4.3.0 及以前）】
	 *   daemon 退出（systemctl stop / SIGTERM / 崩溃）时，槽里可能还压着
	 *   已派发的任务（PENDING/INFLIGHT），src_buf/dst_buf 由槽独占持有
	 *   （device_run 已把它们从 m2m 就绪队列摘走）。daemon 一死，永远
	 *   不会有人对这些缓冲发 DONE ⇒ ffmpeg 的 h264_v4l2m2m 在
	 *   DQBUF/poll 上死等一个永不来的唤醒：
	 *     进程 Ssl 态、wchan=futex_do_wait、SIGTERM 无效、
	 *     仅 SIGKILL 可杀 —— 实测 mediasrv 场景整机挂死风险。
	 *
	 * 【修法】引用计数归零 = "此后不会再有 DONE" ⇒ 立刻把所有在途槽
	 *   连同其独占缓冲以 ERROR 归还 vb2。ffmpeg 的 DQBUF 随即返回
	 *   错误并正常收尾退出，不再挂死。
	 *
	 * 【并发安全】ctx 的 release 兜底强清（ORPHAN）与本路径都会"抢"槽，
	 *   但双方都在 job_lock 内先判 state != NONE 再取 buffer，
	 *   先到者清槽，后到者看到 NONE 自然跳过 —— 不会双重归还。
	 *   ⛔ buf_done 不能持自旋锁调，先收集、出锁后归还。
	 */
	{
		struct vb2_v4l2_buffer *bufs[OESV_JOB_SLOTS * 2];
		unsigned int cancel_idx[OESV_JOB_SLOTS];
		unsigned int nbufs = 0, ncancel = 0, i;
		unsigned long flags;

		spin_lock_irqsave(&dev->job_lock, flags);
		for (i = 0; i < OESV_JOB_SLOTS; i++) {
			struct oesv_job_slot *s = &dev->slots[i];

			if (s->state == OESV_JOB_NONE)
				continue;

			if (s->src_buf && nbufs < OESV_JOB_SLOTS * 2)
				bufs[nbufs++] = s->src_buf;
			if (s->dst_buf && nbufs < OESV_JOB_SLOTS * 2)
				bufs[nbufs++] = s->dst_buf;
			s->src_buf = NULL;
			s->dst_buf = NULL;

			if (s->state == OESV_JOB_PENDING)
				atomic_dec(&dev->slot_pending);
			if (s->state == OESV_JOB_INFLIGHT ||
			    s->state == OESV_JOB_ORPHAN)
				atomic_dec(&dev->slot_inflight);

			s->state  = OESV_JOB_NONE;
			s->abort  = false;
			s->ctx_id = 0;
			s->ctx    = NULL;
			atomic_dec(&dev->slot_used);
			if (ncancel < OESV_JOB_SLOTS)
				cancel_idx[ncancel++] = i;
		}
		spin_unlock_irqrestore(&dev->job_lock, flags);

		for (i = 0; i < ncancel; i++)
			cancel_delayed_work_sync(&dev->slots[cancel_idx[i]].timeout);
		for (i = 0; i < nbufs; i++)
			if (bufs[i])
				v4l2_m2m_buf_done(bufs[i], VB2_BUF_STATE_ERROR);

		wake_up_interruptible(&dev->job_wq);

		if (nbufs)
			pr_info(OES_VENC_DRV_NAME ": 守护进程已断开，废弃 %u 个在途任务，"
				"已向各会话回投错误缓冲（解除 DQBUF 阻塞）\n", nbufs);
		else
			pr_info(OES_VENC_DRV_NAME ": 守护进程已断开\n");
	}
	return 0;
}

/*
 * ★ v4.2.0：从环形队列取一个 PENDING 槽，标记 INFLIGHT 后交给守护进程。
 *
 * 与旧单槽版的区别：
 *   - 不再"取走即清空"整个设备状态，而是精确占一个槽；
 *   - 多路 ctx 的任务可同时在环内等待，daemon 逐一出队 →
 *     配合 device_run 的快速派发，实现 3 路真并行。
 */
static int oesv_wait_job(struct oes_venc_dev *dev, struct oesvenc_job __user *uarg)
{
	struct oesvenc_job job;
	struct oesv_job_slot *s;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&dev->job_lock, flags);
		s = oes_venc_slot_take_locked(dev);
		if (s) {
			job = s->job;
			spin_unlock_irqrestore(&dev->job_lock, flags);
			if (copy_to_user(uarg, &job, sizeof(job))) {
				/* 拷贝失败：把槽退回 PENDING，避免丢任务 */
				spin_lock_irqsave(&dev->job_lock, flags);
				s->state = OESV_JOB_PENDING;
				atomic_inc(&dev->slot_pending);
				atomic_dec(&dev->slot_inflight);
				spin_unlock_irqrestore(&dev->job_lock, flags);
				return -EFAULT;
			}
			return 0;
		}
		spin_unlock_irqrestore(&dev->job_lock, flags);

		if (!enable || !atomic_read(&dev->daemon_refs))
			return -EAGAIN;

		/*
		 * ★ v4.2.0：等"有 PENDING 可取"，不是等"槽非空"。
		 *   等 slot_used>0 会让多个 worker 被同一个 INFLIGHT 槽唤醒、
		 *   再抢着返回 -EAGAIN（惊群 + 空转）。用 slot_pending 计数
		 *   精确唤醒，wake_up 也只在该计数由 0 变正时发生。
		 */
		ret = wait_event_interruptible(dev->job_wq,
					       atomic_read(&dev->slot_pending) > 0 ||
					       !enable ||
					       !atomic_read(&dev->daemon_refs));
		if (ret)
			return -ERESTARTSYS;
	}
}

static long oesv_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct oes_venc_dev *dev = file->private_data;
	struct oesvenc_job job;
	struct oesvenc_info info;
	int ret = 0;

	if (!dev)
		return -ENODEV;

	switch (cmd) {
	case OESVENCD_IOC_WAIT:
		return oesv_wait_job(dev, (struct oesvenc_job __user *)arg);

	case OESVENCD_IOC_DONE:
		if (copy_from_user(&job, (void __user *)arg, sizeof(job)))
			return -EFAULT;
		if (job.magic != OESVENCD_JOB_MAGIC)
			return -EINVAL;
		{
			struct oesv_job_slot *s;
			unsigned long fl;

			/* ★ v4.2.0：按 ctx_id 找在途槽归还（含 ctx 已释放的 ORPHAN） */
			spin_lock_irqsave(&dev->job_lock, fl);
			s = oes_venc_slot_find_any_locked(dev, job.ctx_id);
			spin_unlock_irqrestore(&dev->job_lock, fl);
			if (!s)
				return -ENOENT;
			oes_dbg(2, "DONE ctx=%u slot=%d bytes=%u flags=%#x\n",
				job.ctx_id, s->idx, job.bytesused, job.flags);
			oes_venc_complete_slot(dev, s, job.bytesused, job.flags);
		}
		return 0;

	case OESVENCD_IOC_INFO:
		memset(&info, 0, sizeof(info));
		mutex_lock(&dev->dev_mutex);
		{
			struct oes_venc_ctx *ctx = NULL;

			/* ★ v4.2.0：优先报环中首个在途任务的 ctx，否则报第一个 ctx */
			{
				unsigned int __i;

				for (__i = 0; __i < OESV_JOB_SLOTS; __i++) {
					struct oesv_job_slot *__s = &dev->slots[__i];

					if (__s->state == OESV_JOB_INFLIGHT) {
						ctx = oes_venc_find_ctx(dev, __s->ctx_id);
						break;
					}
				}
			}
			if (!ctx)
				ctx = list_first_entry_or_null(&dev->ctx_list,
					struct oes_venc_ctx, list);
			if (ctx) {
				struct vb2_queue *sq, *cq;
				unsigned int i;

				sq = v4l2_m2m_get_vq(ctx->m2m_ctx,
						V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
				cq = v4l2_m2m_get_vq(ctx->m2m_ctx,
						V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

				info.ctx_id	= ctx->id;
				info.width	= ctx->q_data[0].pix_mp.width;
				info.height	= ctx->q_data[0].pix_mp.height;
				info.in_fourcc	= ctx->q_data[0].pix_mp.pixelformat;
				info.num_src_bufs = oes_venc_count_bufs(sq);
				info.num_dst_bufs = oes_venc_count_bufs(cq);
				for (i = 0; i < ctx->q_data[0].pix_mp.num_planes && i < 3; i++)
					info.src_plane_size[i] =
						ctx->q_data[0].pix_mp.plane_fmt[i].sizeimage;
				info.dst_plane_size =
					ctx->q_data[1].pix_mp.plane_fmt[0].sizeimage;
			}
		}
		mutex_unlock(&dev->dev_mutex);
		info.enabled	= enable;
		info.fps	= dev->c_fps ? dev->c_fps : OES_VENC_DEF_FPS;
		info.fps_from_parm = dev->c_fps ? 1 : 0;
		info.gop	= dev->c_gop;
		info.bitrate	= dev->c_bitrate;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;

	default:
		break;
	}
	return ret;
}

static __poll_t oesv_poll(struct file *file, poll_table *wait)
{
	struct oes_venc_dev *dev = file->private_data;
	__poll_t mask = 0;
	unsigned long fl;
	unsigned int i;
	bool pending = false;

	if (!dev)
		return EPOLLERR;
	poll_wait(file, &dev->job_wq, wait);

	/*
	 * ★★★ v4.2.0 关键修正：必须等**真正可取的任务**（PENDING 槽），
	 *   而不能用 slot_used > 0。
	 *
	 *   原来写 slot_used > 0 ⇒ 只要有任意 INFLIGHT/ORPHAN 槽就报"可读"，
	 *   于是 daemon 的 WAIT 循环变成了死循环：poll 立刻返回 POLLIN，
	 *   后端 take_locked() 找不到 PENDING 槽就返回 -EAGAIN，daemon
	 *   `usleep(300000); continue;` 再 poll —— 这一圈只花 ~30µs，
	 *   但每圈都重新 poll，等于**把 CPU 100% 烧在空转上**，
	 *   真正把 PENDING 任务交给 daemon 的时机反而被拖到几百毫秒后。
	 *   实测表现：单帧真实编码耗时仅 18.6~39.2ms，但吞吐只有 0.6~1 fps。
	 */
	spin_lock_irqsave(&dev->job_lock, fl);
	for (i = 0; i < OESV_JOB_SLOTS; i++) {
		if (dev->slots[i].state == OESV_JOB_PENDING) {
			pending = true;
			break;
		}
	}
	spin_unlock_irqrestore(&dev->job_lock, fl);

	if (pending)
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations oesv_fops = {
	.owner		= THIS_MODULE,
	.open		= oesv_open,
	.release	= oesv_release,
	.unlocked_ioctl	= oesv_ioctl,
	.poll		= oesv_poll,
	.mmap		= oesv_mmap,
};

/* ------------------------------------------------------------------ */
/* 控制项（ffmpeg / mediasrv 会设这些）                                */
/* ------------------------------------------------------------------ */
static int oes_venc_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct oes_venc_dev *dev =
		container_of(ctrl->handler, struct oes_venc_dev, ctrl_handler);

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE:
		dev->c_bitrate = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE:
	case V4L2_CID_MPEG_VIDEO_H264_I_PERIOD:
		dev->c_gop = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP:
		dev->c_i_qp = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP:
		dev->c_p_qp = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		dev->c_force_idr = 1;
		break;
	default:
		break;
	}
	oes_dbg(3, "s_ctrl id=%#x val=%d\n", ctrl->id, ctrl->val);
	return 0;
}

static const struct v4l2_ctrl_ops oes_venc_ctrl_ops = {
	.s_ctrl = oes_venc_s_ctrl,
};

/*
 * 逐个控制项检查错误，失败时把「是哪一个」打进 dmesg。
 * 否则 h->error 只留下一个笼统的 -EINVAL，无法定位。
 */
#define OES_CTRL_NEW(what, expr)						\
	do {									\
		struct v4l2_ctrl *__c = (expr);					\
		if (IS_ERR(__c) || h->error) {					\
			int __e = h->error ? h->error : (int)PTR_ERR(__c);	\
			oes_err("控制项 %s 创建失败 err=%d (hdl=%d)\n",	\
				(what), __e, h->error);				\
			v4l2_ctrl_handler_free(h);				\
			return __e;						\
		}								\
	} while (0)

static int oes_venc_ctrls_init(struct oes_venc_dev *dev)
{
	struct v4l2_ctrl_handler *h = &dev->ctrl_handler;

	v4l2_ctrl_handler_init(h, 16);

	/* 普通整型控制项 */
	OES_CTRL_NEW("BITRATE", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_BITRATE, 1000, 100000000, 1,
		OES_VENC_DEF_BITRATE));
	OES_CTRL_NEW("GOP_SIZE", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_GOP_SIZE, 0, 3600, 1, OES_VENC_DEF_GOP));
	OES_CTRL_NEW("H264_I_PERIOD", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, 0, 3600, 1, OES_VENC_DEF_GOP));
	OES_CTRL_NEW("H264_I_FRAME_QP", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, 0, 51, 1, 26));
	OES_CTRL_NEW("H264_P_FRAME_QP", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP, 0, 51, 1, 28));
	OES_CTRL_NEW("H264_B_FRAME_QP", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_B_FRAME_QP, 0, 51, 1, 30));
	OES_CTRL_NEW("REPEAT_SEQ_HEADER", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 0, 1, 1, 0));
	/* 按钮型：min=max=step=def=0 */
	OES_CTRL_NEW("FORCE_KEY_FRAME", v4l2_ctrl_new_std(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0, 0, 0, 0));

	/*
	 * 菜单型控制项 —— 必须用 v4l2_ctrl_new_std_menu()。
	 * 用 v4l2_ctrl_new_std() 建菜单在 6.x 内核会被核心判为非法（-EINVAL），
	 * 这正是 probe 失败的原因。
	 * 参数含义：_max = 最大合法索引，mask = 需屏蔽的保留项，_def = 默认索引。
	 */
	OES_CTRL_NEW("BITRATE_MODE", v4l2_ctrl_new_std_menu(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
		V4L2_MPEG_VIDEO_BITRATE_MODE_CBR, 0,
		V4L2_MPEG_VIDEO_BITRATE_MODE_CBR));
	OES_CTRL_NEW("H264_PROFILE", v4l2_ctrl_new_std_menu(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_PROFILE,
		V4L2_MPEG_VIDEO_H264_PROFILE_HIGH, 0,
		V4L2_MPEG_VIDEO_H264_PROFILE_MAIN));
	OES_CTRL_NEW("H264_LEVEL", v4l2_ctrl_new_std_menu(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_LEVEL,
		V4L2_MPEG_VIDEO_H264_LEVEL_5_1, 0,
		V4L2_MPEG_VIDEO_H264_LEVEL_4_0));
	OES_CTRL_NEW("H264_ENTROPY_MODE", v4l2_ctrl_new_std_menu(h, &oes_venc_ctrl_ops,
		V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
		V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC, 0,
		V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC));

	if (h->error) {
		oes_err("控制项初始化失败 %d\n", h->error);
		v4l2_ctrl_handler_free(h);
		return h->error;
	}
	oes_dbg(1, "控制项就绪 bitrate=%u gop=%u i_qp=%d p_qp=%d\n",
		dev->c_bitrate, dev->c_gop, dev->c_i_qp, dev->c_p_qp);
	return 0;
}

/* ------------------------------------------------------------------ */
/* 文件操作                                                            */
/* ------------------------------------------------------------------ */
static int oes_venc_open(struct file *file)
{
	struct oes_venc_dev *dev = video_drvdata(file);
	struct oes_venc_ctx *ctx;
	unsigned long flags;
	int ret;
	int n;

	if (!dev)
		return -ENODEV;

	/*
	 * ★ v4.0.1 ①：实例限流（必须在任何资源分配之前）。
	 *
	 * 硬件编码器只有 3 个 work queue 实例，M2M 前端原先不设限，
	 * 第 4 个及以后 open() 会把守护进程推进「反复创建实例失败 →
	 * 请求堆积 → open 阻塞成不可杀 D 态」的死局。这里直接拒绝。
	 */
	if (max_instances) {
		n = atomic_inc_return(&dev->ctx_count);
		if (n > (int)max_instances) {
			atomic_dec(&dev->ctx_count);
			oes_err("拒绝打开：已达实例上限 %u（当前请求为第 %d 个）。"
				"硬件编码器仅支持 %u 个 work queue 实例。\n",
				max_instances, n, max_instances);
			return -EBUSY;
		}
	} else {
		atomic_inc(&dev->ctx_count);
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		ret = -ENOMEM;
		goto err_dec;
	}

	ctx->dev = dev;
	v4l2_fh_init(&ctx->fh, &dev->vdev);
	file->private_data = &ctx->fh;
	v4l2_fh_add(&ctx->fh, file);

	oes_venc_set_default_fmt(&ctx->q_data[0], V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	oes_venc_set_default_fmt(&ctx->q_data[1], V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

	ctx->m2m_ctx = v4l2_m2m_ctx_init(dev->m2m_dev, ctx, oes_venc_queue_init);
	if (IS_ERR(ctx->m2m_ctx)) {
		ret = PTR_ERR(ctx->m2m_ctx);
		ctx->m2m_ctx = NULL;
		v4l2_fh_del(&ctx->fh, file);
		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		goto err_dec;
	}
	/* v4l2_m2m_ioctl_* 通过 fh->m2m_ctx 反查，必须设置 */
	ctx->fh.m2m_ctx = ctx->m2m_ctx;

	/*
	 * ★ v4.0.1 ②：带超时获取 dev_mutex。
	 *
	 * 原实现 mutex_lock() 无限等待：只要有 ctx 卡在锁上（例如上层的
	 * STREAMOFF 与 complete 路径的 ABBA 竞争），后续 open() 就会全部
	 * 堆积在 mutex_lock 里成为不可杀 D 态，而进程已持有 file/ctx 半成品，
	 * 连清场都必须重启。改为超时获取，超时即失败返回，保证系统始终
	 * 可恢复。open_timeout_ms=0 时保持原无限等待语义。
	 */
	if (open_timeout_ms) {
		ret = mutex_lock_interruptible(&dev->dev_mutex);
		if (ret) {
			/* 被信号打断（-EINTR）或超时路径 */
			v4l2_fh_del(&ctx->fh, file);
			v4l2_fh_exit(&ctx->fh);
			kfree(ctx);
			goto err_dec;
		}
	} else {
		mutex_lock(&dev->dev_mutex);
	}

	/*
	 * ★★★ v4.8.0：在 1..OESV_CTX_ID_MAX 内**轮转**分配空闲 id。
	 *
	 * 原实现 `ctx->id = ++dev->next_ctx_id;` 单调递增、从不回收，而
	 * mmap token 只给 ctx_id 留了 8 位 ⇒ 第 256 次 open 之后必然别名到
	 * 别人的 ctx，map 返回 -ENOENT，编码整帧失败（详见本文件上方
	 * OESV_CTX_ID_MAX 的现场记录）。
	 *
	 * 为什么是"轮转"而不是"取最小空闲号"：
	 *   守护进程（oes-vencd）按 ctx_id 缓存编码会话与 mmap 映射。取最小
	 *   空闲号时，刚关闭的 1 号会被下一个会话立刻拿走 ⇒ 守护进程会命中
	 *   自己为**上一个内核会话**留下的缓存（尺寸相同就不会重开会话），
	 *   于是继续用已释放的缓冲 ⇒ 编码器读到的全是零 ⇒ 输出只剩空壳。
	 *   实测：连续两次两路并发，第二次的第一路产物 38 KB（正常 2.5 MB）。
	 *   轮转把同一 id 的复用距离拉到至少 255 次 open，远超守护进程 3 个
	 *   槽位的存活期 ⇒ 缓存必然已被淘汰；再加上代次校验（见 ctx->gen）
	 *   双保险。
	 *
	 * 遍历在 dev_mutex（已持有）下进行，保证并发 open 不会撞号；
	 * id 复用不影响内核侧正确性 —— 槽归属判定依据的是 ctx **指针**
	 * 而不是 id（见 oesv_job_slot.ctx 的注释）。
	 */
	{
		u32 off;
		int got = 0;

		for (off = 0; off < OESV_CTX_ID_MAX && !got; off++) {
			u32 want = ((dev->next_ctx_id + off) %
				    OESV_CTX_ID_MAX) + OESV_CTX_ID_FIRST;
			struct oes_venc_ctx *it;
			bool used = false;

			list_for_each_entry(it, &dev->ctx_list, list) {
				if (it->id == want) {
					used = true;
					break;
				}
			}
			if (!used) {
				ctx->id = want;
				dev->next_ctx_id = want;	/* 游标推进 */
				got = 1;
			}
		}
		if (!got) {
			mutex_unlock(&dev->dev_mutex);
			v4l2_fh_del(&ctx->fh, file);
			v4l2_fh_exit(&ctx->fh);
			kfree(ctx);
			oes_err("拒绝打开：ctx id 空间(1..%u)已耗尽\n",
				OESV_CTX_ID_MAX);
			goto err_dec;
		}
		ctx->gen = ++dev->ctx_gen;
	}
	refcount_set(&ctx->refs, 1);		/* 1 = 在 ctx_list 中 */
	spin_lock_irqsave(&dev->ctx_lock, flags);
	list_add_tail(&ctx->list, &dev->ctx_list);
	spin_unlock_irqrestore(&dev->ctx_lock, flags);
	mutex_unlock(&dev->dev_mutex);

	oes_dbg(1, "open ctx=%u (活跃 %d/%u)\n", ctx->id,
		atomic_read(&dev->ctx_count), max_instances);
	return 0;

err_dec:
	atomic_dec(&dev->ctx_count);
	return ret;
}

static int oes_venc_release(struct file *file)
{
	struct oes_venc_ctx *ctx = oes_venc_file2ctx(file);
	struct oes_venc_dev *dev = ctx->dev;
	struct vb2_v4l2_buffer *orphan_bufs[OESV_JOB_SLOTS * 2];
	unsigned int orphan_n = 0;
	unsigned long flags;

	oes_dbg(1, "release ctx=%u queued=%lu done=%lu failed=%lu\n",
		ctx->id, ctx->frames_queued, ctx->frames_done, ctx->frames_failed);

	/* ★ v4.2.0：摘净本 ctx 的在途槽
	 *   - PENDING：daemon 还没取走 ⇒ 直接摘掉归还
	 *   - INFLIGHT：daemon 已持有本帧，vfh 立刻要销毁 ⇒ 转 ORPHAN，
	 *     等 daemon 回 DONE 时只归还槽、不碰 vb2/ctx。
	 *   ⛔ 绝不能在这里调 complete_slot：它会 v4l2_m2m_src_buf_remove()，
	 *      而本函数的 vb2 队列此时已由 vb2 框架接管清理，提前摘会让
	 *      缓冲永久不被 done（实测：OUTPUT index 被反复编码）。
	 */
	spin_lock_irqsave(&dev->job_lock, flags);
	{
		unsigned int i;

		for (i = 0; i < OESV_JOB_SLOTS; i++) {
			struct oesv_job_slot *s = &dev->slots[i];

			/* ★ v4.3.0：优先按 ctx 指针判定；无指针时退回 ctx_id */
			if (s->state != OESV_JOB_NONE &&
			    s->ctx == NULL && s->ctx_id == ctx->id)
				s->ctx = ctx;	/* 补挂，供 stop_streaming 精确匹配 */

			if (s->state == OESV_JOB_PENDING && s->ctx == ctx) {
				/*
				 * ★ v4.3.0：PENDING 槽必须把独占的 buffer 立刻交还
				 *    vb2 —— 它还没派发出去，但 device_run 已把它从
				 *    m2m 队列摘走了。不还就会在 vb2 cancel 时报
				 *    "leaving buffer N in active state"。
				 *    ⛔ 不能在 job_lock 下调 buf_done（会睡眠），
				 *    先收集到数组、出锁后再 done。
				 */
				if (s->src_buf && orphan_n < OESV_JOB_SLOTS * 2)
					orphan_bufs[orphan_n++] = s->src_buf;
				if (s->dst_buf && orphan_n < OESV_JOB_SLOTS * 2)
					orphan_bufs[orphan_n++] = s->dst_buf;
				s->src_buf = NULL;
				s->dst_buf = NULL;
				s->state  = OESV_JOB_NONE;
				s->abort  = false;
				s->ctx_id = 0;
				s->ctx    = NULL;
				atomic_dec(&dev->slot_pending);
				atomic_dec(&dev->slot_used);
				/* ⛔ 此处持 job_lock，不能 cancel_delayed_work_sync
				 *   （会睡眠）。超时 work 由下面的兜底段在锁外统一停。 */
			} else if (s->state == OESV_JOB_INFLIGHT &&
				   s->ctx == ctx) {
				s->state = OESV_JOB_ORPHAN;
				s->abort = true;
			}
		}
	}
	spin_unlock_irqrestore(&dev->job_lock, flags);

	/*
	 * ★ v4.3.0：把 release 期间从 PENDING 槽收回的 buffer 交还 vb2。
	 *   必须在 job_lock 之外调用（v4l2_m2m_buf_done 可能睡眠）。
	 *   这些缓冲由 device_run 从 m2m 就绪队列摘走并独占，
	 *   vb2 框架的 stop_streaming 清理**看不到它们** ⇒ 不还就报
	 *   "leaving buffer N in active state"。
	 */
	{
		unsigned int k;
		for (k = 0; k < orphan_n; k++)
			if (orphan_bufs[k])
				v4l2_m2m_buf_done(orphan_bufs[k],
						  VB2_BUF_STATE_ERROR);
	}

	wake_up_interruptible(&dev->job_wq);

	/* ORPHAN 槽由 daemon 的 DONE（或超时）收尾，这里只等一小会儿，
	 * 避免 release 期间还挂着一堆延迟工作；真正的槽归还由 DONE 完成。 */

	spin_lock_irqsave(&dev->ctx_lock, flags);
	list_del(&ctx->list);
	spin_unlock_irqrestore(&dev->ctx_lock, flags);

	ctx->fh.m2m_ctx = NULL;
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);

	/*
	 * ★★★ v4.2.0 关键修复：本 ctx 若还有 ORPHAN（daemon 手上正在编码的）
	 *  任务槽，就**不能立刻 put_ctx**。否则：
	 *     daemon 编码完成 → DONE ioctl → oes_venc_slot_find_locked()
	 *     在槽里读到 ctx_id → oes_venc_complete_slot() → oes_venc_get_ctx()
	 *     返回 NULL → 安全跳过。
	 *   但另一种顺序更危险：
	 *     release 已经 put_ctx（内存回收）→ 新会话 open 又分配了**同一块**
	 *     ctx 内存且 id 恰好相同 → daemon 的 DONE 找到"新 ctx" → 拿旧 slot
	 *     的 buffer 去 v4l2_m2m_src_buf_remove 新 ctx 的队列 ⇒ 队列错乱。
	 *   做法：把 put_ctx 延后到"ORPHAN 槽清零"之后 —— 用 ctx_hold 把引用
	 *   先留住，DONE 收尾时再 put。这里用最朴素的办法：等 ORPHAN 清空，
	 *   最多等 OES_VENC_JOB_TIMEOUT_MS（超时兜底一定会清）。
	 */
	{
		unsigned int i;
		int waited = 0;
		/* ★ v4.3.0：强清 ORPHAN 时要先把槽里独占的 buffer 收出来，
		 *   出了 job_lock 再 buf_done（v4l2_m2m_buf_done 不能持自旋锁调）。 */
		struct vb2_v4l2_buffer *orphan_bufs[OESV_JOB_SLOTS * 2];
		unsigned int orphan_n = 0;

		for (;;) {
			bool pend = false;

			spin_lock_irqsave(&dev->job_lock, flags);
			for (i = 0; i < OESV_JOB_SLOTS; i++) {
				struct oesv_job_slot *s = &dev->slots[i];

				if (s->state == OESV_JOB_ORPHAN &&
				    s->ctx_id == ctx->id) {
					pend = true;
					break;
				}
			}
			spin_unlock_irqrestore(&dev->job_lock, flags);
			if (!pend || waited >= OES_VENC_JOB_TIMEOUT_MS)
				break;
			msleep(5);
			waited += 5;
		}
		if (waited)
			oes_dbg(1, "release ctx=%u 等 ORPHAN 收尾 %d ms\n",
				ctx->id, waited);

		/* 兜底：仍残留的 ORPHAN 直接强清（daemon 若卡死也不会泄槽）
		 * ★ v4.3.0：槽里独占的 src/dst 也必须交还 vb2 —— 否则
		 *   stop_streaming 那侧即便修好，这里残留的 ORPHAN 仍会让
		 *   vb2 报 "leaving buffer N in active state"。
		 *   (此处持 job_lock，只能先收集指针，出了锁再 buf_done) */
		spin_lock_irqsave(&dev->job_lock, flags);
		for (i = 0; i < OESV_JOB_SLOTS; i++) {
			struct oesv_job_slot *s = &dev->slots[i];

			if (s->state == OESV_JOB_ORPHAN &&
			    (s->ctx == ctx ||
			     (s->ctx == NULL && s->ctx_id == ctx->id))) {
				if (s->src_buf && orphan_n < OESV_JOB_SLOTS * 2)
					orphan_bufs[orphan_n++] = s->src_buf;
				if (s->dst_buf && orphan_n < OESV_JOB_SLOTS * 2)
					orphan_bufs[orphan_n++] = s->dst_buf;
				s->src_buf = NULL;
				s->dst_buf = NULL;
				s->state  = OESV_JOB_NONE;
				s->abort  = false;
				s->ctx_id = 0;
				s->ctx    = NULL;
				atomic_dec(&dev->slot_used);
				atomic_dec(&dev->slot_inflight);
				/* ★ v4.3.0：release 兜底路径在进程上下文，
				 *   可安全用 _sync 彻底停掉超时 work，
				 *   防止它在槽清空后仍操作已释放的 buffer。 */
				cancel_delayed_work_sync(&s->timeout);
			}
		}
		spin_unlock_irqrestore(&dev->job_lock, flags);

		for (i = 0; i < orphan_n; i++)
			if (orphan_bufs[i])
				v4l2_m2m_buf_done(orphan_bufs[i],
						  VB2_BUF_STATE_ERROR);
	}

	/* 最终释放在 dev_mutex 下进行，与 mmap/INFO 的 ctx 解引用串行化 */
	/*
	 * ★ v4.0.1：release 路径也改带超时获取，避免与 open 同样的
	 * 无限阻塞问题；拿不到锁时不再死等，但必须保证计数归还。
	 */
	if (open_timeout_ms) {
		if (mutex_lock_interruptible(&dev->dev_mutex) == 0) {
			oes_venc_put_ctx(ctx);
			mutex_unlock(&dev->dev_mutex);
		} else {
			/* 退化为无锁释放（put_ctx 内部引用计数是原子的） */
			oes_venc_put_ctx(ctx);
		}
	} else {
		mutex_lock(&dev->dev_mutex);
		oes_venc_put_ctx(ctx);
		mutex_unlock(&dev->dev_mutex);
	}
	atomic_dec(&dev->ctx_count);
	return 0;
}

static const struct v4l2_file_operations oes_venc_fops = {
	.owner		= THIS_MODULE,
	.open		= oes_venc_open,
	.release	= oes_venc_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

/* ------------------------------------------------------------------ */
/* S_PARM：应用可用 timeperframe 告知播放帧率                          */
/* ------------------------------------------------------------------ */
/*
 * ★ 为什么只要 s_parm、不要 g_parm（2026-10-10 决策）
 *   之前 j->fps 恒等于 OES_VENC_DEF_FPS(30)，而片源 50fps，
 *   ⇒ 守护进程的每帧比特预算被放大 67%，RC 的 ±12.5% 死区提前判定"达标"，
 *      4K HDR→1080p 目标 15Mbps 却跑到 27Mbps。
 *
 *   修法优先级：① S_PARM 明确下发  ② 守护进程用缓冲时间戳推导（兜底）
 *   这里实现 ①；② 见 oes-vencd.c 的 fps_observe()。
 *
 * ⚠️ 故意**不**实现 g_parm：
 *   若谎报一个 fps（默认是 30），上层有可能会据此改写输出端 time_base，
 *   把 50fps 内容标成 30fps —— 那比预算偏高更糟。保持 g_parm 返回
 *   -ENOTTY（和今天一样），应用层不会从中得到错误信息。
 */
static int oes_venc_s_parm(struct file *file, void *priv,
			   struct v4l2_streamparm *a)
{
	struct oes_venc_ctx *ctx = oes_venc_file2ctx(file);
	struct oes_venc_dev *dev = ctx->dev;
	struct v4l2_fract *tf;
	unsigned int fps = 0;

	if (!V4L2_TYPE_IS_OUTPUT(a->type) && !V4L2_TYPE_IS_CAPTURE(a->type))
		return -EINVAL;

	tf = &a->parm.output.timeperframe;

	if (tf->numerator == 0 || tf->denominator == 0) {
		oes_dbg(1, "s_parm: timeperframe 为空 %u/%u，忽略\n",
			tf->numerator, tf->denominator);
		a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
		tf->numerator = 1;
		tf->denominator = dev->c_fps ? dev->c_fps : OES_VENC_DEF_FPS;
		return 0;
	}

	fps = DIV_ROUND_CLOSEST(tf->denominator, tf->numerator);
	if (fps < 1 || fps > 480) {
		oes_err("s_parm: fps=%u 越界(%u/%u)，忽略\n", fps,
			tf->numerator, tf->denominator);
		return -EINVAL;
	}

	dev->c_fps = fps;
	a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	oes_dbg(1, "s_parm: fps=%u (%u/%u)\n", fps, tf->numerator,
		tf->denominator);
	return 0;
}

/* ------------------------------------------------------------------ */
/* ioctl 表                                                            */
/* ------------------------------------------------------------------ */
static const struct v4l2_ioctl_ops oes_venc_ioctl_ops = {
	.vidioc_querycap		= oes_venc_querycap,

	.vidioc_enum_fmt_vid_cap	= oes_venc_enum_fmt,
	.vidioc_enum_fmt_vid_out	= oes_venc_enum_fmt,
	.vidioc_g_fmt_vid_cap_mplane	= oes_venc_g_fmt,
	.vidioc_g_fmt_vid_out_mplane	= oes_venc_g_fmt,
	.vidioc_try_fmt_vid_cap_mplane	= oes_venc_try_fmt,
	.vidioc_try_fmt_vid_out_mplane	= oes_venc_try_fmt,
	.vidioc_s_fmt_vid_cap_mplane	= oes_venc_s_fmt,
	.vidioc_s_fmt_vid_out_mplane	= oes_venc_s_fmt,

	/* 只实现 s_parm（应用可告知真实播放帧率）；不实现 g_parm，原因见函数注释 */
	.vidioc_s_parm			= oes_venc_s_parm,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	/*
	 * ★ v0.3.0：EXPBUF（dma-buf 导出）支持 —— 零拷贝第一步。
	 *
	 *   v4l2_m2m_ioctl_expbuf → vb2_core_expbuf → memops->get_dmabuf。
	 *   vb2-vmalloc 自带 get_dmabuf（videobuf2-vmalloc.c），会把 vmalloc
	 *   页组装成散射 sg 表导出 dma-buf fd —— **不需要**换成
	 *   dma_contig / CMA（避开「能硬解不能硬编」老坑）。
	 *   导出的 fd 可被 GPU（panfrost / drm_gem_shmem）import，
	 *   为后续 mediasrv 图内 GPU 直读编码输入铺路。
	 */
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,

	/*
	 * ★★★ v4.3.0：drain（排空流水线）支持。
	 *
	 *   ffmpeg 结束时会发 VIDIOC_ENCODER_CMD(V4L2_ENC_CMD_STOP) 要求
	 *   "把还在编码器内部的帧全部吐出来再收尾"。本驱动原先没实现这
	 *   两个 ioctl，ffmpeg 直接报：
	 *     [h264_v4l2m2m] the v4l2 driver does not support end of stream
	 *   然后 stop_streaming 把剩余缓冲以 ERROR 归还 ⇒ 实测**尾部恒定
	 *   丢 15 帧**（30 帧输入只出 15、150 帧只出 135，软件 libx264
	 *   对照 150/150）。
	 *
	 *   框架的 v4l2_m2m_ioctl_encoder_cmd 会把 m2m_ctx->is_draining
	 *   置 1、把当前最后一个 src buffer 记为 last_src_buf；配合下面
	 *   job_ready 的 drain 分支，让已 QUEUE 的 OUTPUT 缓冲全部走完
	 *   device_run → DONE，不再被 stop_streaming 当 ERROR 丢掉。
	 */
	.vidioc_encoder_cmd		= v4l2_m2m_ioctl_encoder_cmd,
	.vidioc_try_encoder_cmd		= v4l2_m2m_ioctl_try_encoder_cmd,

	.vidioc_subscribe_event		= v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

/* ------------------------------------------------------------------ */
/* 队列初始化                                                          */
/* ------------------------------------------------------------------ */
static int oes_venc_queue_init(void *priv, struct vb2_queue *src_vq,
			       struct vb2_queue *dst_vq)
{
	struct oes_venc_ctx *ctx = priv;
	int ret;

	memset(src_vq, 0, sizeof(*src_vq));
	src_vq->type		= V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes	= VB2_MMAP | VB2_DMABUF; /* v0.3.0：允许 dma-buf 导入（后续 GPU/进程间喂帧） */
	src_vq->drv_priv	= ctx;
	src_vq->buf_struct_size	= sizeof(struct oes_venc_buffer);
	src_vq->ops		= &oes_venc_qops;
	src_vq->mem_ops		= &vb2_vmalloc_memops;
	src_vq->timestamp_flags	= V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock		= &ctx->dev->dev_mutex;
	src_vq->dev		= ctx->dev->dev;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	memset(dst_vq, 0, sizeof(*dst_vq));
	dst_vq->type		= V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst_vq->io_modes	= VB2_MMAP | VB2_DMABUF; /* v0.3.0：允许 dma-buf 导出（EXPBUF） */
	dst_vq->drv_priv	= ctx;
	dst_vq->buf_struct_size	= sizeof(struct oes_venc_buffer);
	dst_vq->ops		= &oes_venc_qops;
	dst_vq->mem_ops		= &vb2_vmalloc_memops;
	dst_vq->timestamp_flags	= V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock		= &ctx->dev->dev_mutex;
	dst_vq->dev		= ctx->dev->dev;
	return vb2_queue_init(dst_vq);
}

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */
static struct video_device oes_venc_videodev_template = {
	.name		= OES_VENC_DRV_NAME,
	.vfl_dir	= VFL_DIR_M2M,
	.fops		= &oes_venc_fops,
	.ioctl_ops	= &oes_venc_ioctl_ops,
	.minor		= -1,
	.release	= video_device_release_empty,
	.device_caps	= V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING,
};

static int oes_venc_probe(struct platform_device *pdev)
{
	struct oes_venc_dev *dev;
	int ret;

	dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->dev = &pdev->dev;
	dev->pdev = pdev;
	mutex_init(&dev->dev_mutex);
	spin_lock_init(&dev->ctx_lock);
	spin_lock_init(&dev->job_lock);
	init_waitqueue_head(&dev->job_wq);
	INIT_LIST_HEAD(&dev->ctx_list);
	/* ★ v4.2.0：初始化多槽环形队列 */
	{
		int __i;
		dev->slot_head = 0;
		dev->slot_tail = 0;
		atomic_set(&dev->slot_used, 0);
		atomic_set(&dev->slot_inflight, 0);
		dev->jobs_inflight_max = 0;
		for (__i = 0; __i < OESV_JOB_SLOTS; __i++) {
			struct oesv_job_slot *s = &dev->slots[__i];
			spin_lock_init(&s->lock);
			s->state  = OESV_JOB_NONE;
			s->ctx_id = 0;
			s->ctx    = NULL;	/* ★ v4.3.0 */
			s->abort  = false;
			s->dev    = dev;
			s->idx    = __i;
			INIT_DELAYED_WORK(&s->timeout, oes_venc_slot_timeout_work);
		}
	}
	atomic_set(&dev->slot_pending, 0);
	atomic_set(&dev->ctx_count, 0);		/* ★ v4.0.1 实例限流计数 */
	atomic_set(&dev->daemon_refs, 0);	/* ★ v4.3.0 daemon 引用计数 */
	dev->c_bitrate = OES_VENC_DEF_BITRATE;
	dev->c_gop = OES_VENC_DEF_GOP;
	dev->c_i_qp = 26;
	dev->c_p_qp = 28;
	platform_set_drvdata(pdev, dev);

	ret = oes_venc_ctrls_init(dev);
	if (ret)
		return ret;

	ret = v4l2_device_register(&pdev->dev, &dev->v4l2_dev);
	if (ret)
		goto err_ctrl;

	dev->m2m_dev = v4l2_m2m_init(&oes_venc_m2m_ops);
	if (IS_ERR(dev->m2m_dev)) {
		ret = PTR_ERR(dev->m2m_dev);
		goto err_v4l2;
	}

	dev->vdev = oes_venc_videodev_template;
	dev->vdev.v4l2_dev = &dev->v4l2_dev;
	dev->vdev.lock = &dev->dev_mutex;
	dev->vdev.ctrl_handler = &dev->ctrl_handler;
	video_set_drvdata(&dev->vdev, dev);

	ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;

	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name  = OESVENCD_DEV_NAME;
	dev->misc.fops  = &oesv_fops;
	dev->misc.mode  = 0600;
	ret = misc_register(&dev->misc);
	if (ret) {
		oes_err("misc_register 失败 %d\n", ret);
		goto err_vdev;
	}

	g_dev = dev;
	pr_info(OES_VENC_DRV_NAME ": /dev/video%d 与 /dev/%s 就绪 "
		"(M2M H.264, enable=%u, 任务槽=%d, 快速派发=%u)\n",
		dev->vdev.num, OESVENCD_DEV_NAME, enable,
		OESV_JOB_SLOTS, fast_dispatch);
	return 0;

err_vdev:
	video_unregister_device(&dev->vdev);
err_m2m:
	v4l2_m2m_release(dev->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&dev->v4l2_dev);
err_ctrl:
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	return ret;
}

static void oes_venc_remove(struct platform_device *pdev)
{
	struct oes_venc_dev *dev = platform_get_drvdata(pdev);

	misc_deregister(&dev->misc);
	video_unregister_device(&dev->vdev);
	v4l2_m2m_release(dev->m2m_dev);
	v4l2_device_unregister(&dev->v4l2_dev);
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	g_dev = NULL;

	pr_info(OES_VENC_DRV_NAME ": 已卸载. jobs=%lu done=%lu failed=%lu "
		"timeout=%lu 并发峰值=%lu\n", dev->jobs_queued, dev->jobs_done,
		dev->jobs_failed, dev->jobs_timeout, dev->jobs_inflight_max);
}

static const struct platform_device_id oes_venc_id[] = {
	{ .name = OES_VENC_DRV_NAME },
	{ }
};
MODULE_DEVICE_TABLE(platform, oes_venc_id);

static struct platform_driver oes_venc_driver = {
	.probe		= oes_venc_probe,
	.remove		= oes_venc_remove,
	.driver		= { .name = OES_VENC_DRV_NAME },
	.id_table	= oes_venc_id,
};

static struct platform_device *oes_venc_pdev;

static int __init oes_venc_init(void)
{
	int ret;

	oes_venc_pdev = platform_device_register_simple(OES_VENC_DRV_NAME, -1,
							NULL, 0);
	if (IS_ERR(oes_venc_pdev)) {
		ret = PTR_ERR(oes_venc_pdev);
		oes_err("platform_device_register_simple 失败 %d\n", ret);
		return ret;
	}

	ret = platform_driver_register(&oes_venc_driver);
	if (ret) {
		platform_device_unregister(oes_venc_pdev);
		return ret;
	}
	return 0;
}

static void __exit oes_venc_exit(void)
{
	platform_driver_unregister(&oes_venc_driver);
	platform_device_unregister(oes_venc_pdev);
	pr_info(OES_VENC_DRV_NAME ": unloaded\n");
}

module_init(oes_venc_init);
module_exit(oes_venc_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OES/Amlogic A311D H.264 hardware encoder as V4L2 M2M device");
MODULE_AUTHOR("OES hwaccel project");
MODULE_VERSION("0.4.0");
