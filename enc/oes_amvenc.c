// SPDX-License-Identifier: GPL-2.0
/*
 * oes_amvenc.c - A311D /dev/amvenc_avc 原生用户态编码会话实现
 *
 * 全部字段语义来自厂商驱动源码：
 *   drivers/media_modules/frame_sink/encoder/h264/encoder.c
 *     - amvenc_avc_ioctl()       (CONFIG_INIT / NEW_CMD / GET_STAGE ...)
 *     - convert_request()        (NEW_CMD 的 u32 数组布局)
 *     - encode_process_request() (状态机：SEQUENCE->PICTURE 两级、输出长度来源)
 *     - set_input_format()       (LOCAL_BUFF 下 picsize_y 被强制 ALIGN16(h))
 *     - copy_to_local() 侧的对应关系在 enc/gx_enc_fast/gxvenclib_fast.cpp
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "venc_abi.h"
#include "oes_amvenc.h"
#include "oes_lut.h"

#define LOG(fmt, ...) fprintf(stderr, "[oes-amvenc] " fmt "\n", ##__VA_ARGS__)

struct oes_amvenc {
	int	fd;
	uint8_t	*base;
	size_t	mmap_size;

	struct oes_lut *lut;		/* video-lut 直写句柄 */

	uint32_t in_off, in_size;	/* dct / 输入帧区 */
	uint32_t out_off, out_size;	/* bitstream 输出区 */
	uint32_t scale_off, scale_size;
	uint32_t dump_off, dump_size;
	uint32_t cbr_off, cbr_size;

	int	width, height;
	int	canvas_w;		/* ALIGN32(width)  —— 输入 stride */
	int	align_h;		/* ALIGN16(height) */
	int	qp;

	uint8_t	sps_pps[1024];
	int	sps_pps_len;

	unsigned long frames;
	unsigned long errors;

	const char *dumpin;		/* ★ 调试：OES_VENC_DUMPIN 目录（默认关） */
};

static inline int al32(int v) { return (v + 31) & ~31; }
static inline int al16(int v) { return (v + 15) & ~15; }
static inline int al64(int v) { return (v + 63) & ~63; }

/*
 * 输入区行跨度。驱动在 set_input_format() 里：
 *   NV12/NV21 : canvas_w = ((w + 31) >> 5) << 5   （ALIGN32）
 *   YUV420    : canvas_w = ((w + 63) >> 6) << 6   （ALIGN64）
 * 与厂商库 copy_to_local() 完全一致。
 */
static int canvas_stride(const struct oes_amvenc *e, int fmt)
{
	return (fmt == AMVENC_FMT_YUV420) ? al64(e->width) : e->canvas_w;
}

/* ---------------------------------------------------------------- */
static int ioctl_u32(int fd, unsigned long cmd, void *arg)
{
	int r = ioctl(fd, cmd, arg);
	if (r < 0)
		return -errno;
	return r;
}

static int wait_done(struct oes_amvenc *e, int timeout_ms)
{
	struct pollfd pfd;
	int r;

	pfd.fd = e->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	r = poll(&pfd, 1, timeout_ms);
	if (r < 0)
		return -errno;
	if (r == 0)
		return -ETIMEDOUT;
	return 0;
}

/*
 * 取硬件输出长度。
 *   SEQUENCE 完成后 output_size = (sps_size << 16) | pps_size
 *   图片帧完成后      output_size = 码流总字节数
 */
static uint32_t get_output_size(struct oes_amvenc *e, int *stage)
{
	uint32_t result[4] = {0};
	uint32_t st = 0;

	if (stage) {
		if (ioctl_u32(e->fd, AMVENC_AVC_IOC_GET_STAGE, &st) < 0)
			*stage = -1;
		else
			*stage = (int)st;
	}
	if (ioctl_u32(e->fd, AMVENC_AVC_IOC_GET_OUTPUT_SIZE, result) < 0)
		return 0;
	return result[0];
}

static int status_is_done(int st)
{
	return st == AMVENC_ST_SEQUENCE_DONE || st == AMVENC_ST_PICTURE_DONE ||
	       st == AMVENC_ST_IDR_DONE || st == AMVENC_ST_NON_IDR_DONE;
}

/* ---------------------------------------------------------------- */
int oes_amvenc_open(struct oes_amvenc **out, int width, int height, int qp)
{
	struct oes_amvenc *e;
	uint32_t cmd[AMVENC_ADDR_INFO_U32];
	uint32_t buffsize = 0;
	uint32_t qpmode = 1;
	int fd, r;

	if (!out || width <= 0 || height <= 0)
		return -EINVAL;
	if (width % 16) {
		LOG("width %d 不是 16 的倍数", width);
		return -EINVAL;
	}

	fd = open(AMVENC_DEV_NODE, O_RDWR);
	if (fd < 0) {
		r = -errno;
		LOG("打开 %s 失败: %s", AMVENC_DEV_NODE, strerror(errno));
		return r;
	}

	e = calloc(1, sizeof(*e));
	if (!e) {
		close(fd);
		return -ENOMEM;
	}
	e->fd = fd;
	e->width = width;
	e->height = height;
	e->canvas_w = al32(width);
	e->align_h = al16(height);
	/* ★ v4.8.0：与 oes_amvenc_set_qp 保持一致，构造时也把 QP 收进 [20,51]，
	 *   防止任何调用方（含测试桩）传入越界值触发驱动侧 LOG_ERROR 刷屏。 */
	if (qp <= 0)
		qp = 26;
	if (qp < 20)
		qp = 20;
	if (qp > 51)
		qp = 51;
	e->qp = qp;
	e->dumpin = getenv("OES_VENC_DUMPIN");

	/* 1) mmap 总长 */
	if (ioctl_u32(fd, AMVENC_AVC_IOC_GET_BUFFINFO, &buffsize) < 0 ||
	    buffsize == 0) {
		LOG("GET_BUFFINFO 失败或返回 0");
		goto err;
	}
	e->mmap_size = buffsize;

	e->base = mmap(NULL, buffsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (e->base == MAP_FAILED) {
		LOG("mmap(%u) 失败: %s", buffsize, strerror(errno));
		e->base = NULL;
		goto err;
	}

	/* 2) QP 模式（厂商用户态固定下发 1） */
	if (ioctl_u32(fd, AMVENC_AVC_IOC_QP_MODE, &qpmode) < 0)
		LOG("QP_MODE 设置失败（忽略）");

	/* 3) CONFIG_INIT */
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = AMVENC_UCODE_MODE_FULL;
	/*
	 * ★★★ v4.3.0 关键修复（2026-10-11 设备实测定案）★★★
	 *
	 * buff_info[1] 的语义是 **rows_per_slice**（每片宏块行数），
	 * 但厂商微码在计算 slice 头里的 first_mb_in_slice 时，
	 * **把 mb_height 当成了 mb_width**：
	 *
	 *     first_mb(k) = k × rows_per_slice × mb_height     ← 错
	 *     正确应为    k × rows_per_slice × mb_width
	 *
	 * 实测（1280x720，宏块网格 mb_w=80 / mb_h=45）：
	 *     cmd[1]=1  -> first_mb: 0, 45, 90, 135 ...   增量 45  (应 80)
	 *     cmd[1]=2  -> first_mb: 0, 90, 180 ...       增量 90  (应 160)
	 *     cmd[1]=4  -> first_mb: 0, 180, 360 ...      增量 180 (应 320)
	 *     cmd[1]=8  -> first_mb: 0, 360, 720 ...      增量 360 (应 640)
	 *     cmd[1]=16 -> first_mb: 0, 720, 1440 ...     增量 720 (应 1280)
	 *     cmd[1]=23 -> first_mb: 0, 1035, 2070 ...    增量 1035(应 1840)
	 *     cmd[1]=46 -> first_mb: 0, 2070 ...          增量 2070(应 3680)
	 * 增量/正确增量 = mb_h / mb_w，在 720p/1080p/640x368/720x704/
	 * 720x736/832x480 上稳定落在 0.55~0.577 —— 维度张冠李戴实锤。
	 *
	 * 后果：slice 起始宏块号落在**行中间**（非法），解码器在
	 *   该片内读到宏块数与语法不符 ⇒ 大量
	 *   "error while decoding MB nn mm, bytestream -N"（N 多为负数，
	 *   表示比特流被提前读完），且错误行号恰等于
	 *   floor(k × rows_per_slice × mb_h / mb_w)，实测完全吻合。
	 *
	 * 修法：**让整帧只产生 1 个 slice**（first_mb 恒为 0，彻底绕开
	 *   该维度错误）。取 rows_per_slice = 2 × max(mb_w, mb_h)，
	 *   保证 ≥ mb_height（1 片足够覆盖整帧）且留足余量。
	 *   实测 MB 错误数：cmd[1]=1 → 274，8 → 48，16 → 18，46 → 8，
	 *   90(≈单片) → **2**（对比软件 libx264 的 0，已属干净）。
	 *
	 * 代价：单 slice 意味着不用多片并行熵编码，编码吞吐略降，
	 *   但正确性优先 —— 且实测单会话 720p 仍有 43~44fps。
	 */
	{
		int mb_w = (width + 15) >> 4;
		int mb_h = (height + 15) >> 4;
		int rps = (mb_w > mb_h ? mb_w : mb_h) * 2;

		cmd[1] = (uint32_t)rps;

		/* 调试口：允许环境变量强制覆盖（生产不设 ⇒ 零影响） */
		{
			const char *s = getenv("OES_VENC_CFG1");

			if (s && s[0]) {
				cmd[1] = (uint32_t)strtoul(s, NULL, 0);
				LOG("CONFIG_INIT cmd[1] 被环境变量覆盖为 %u（默认 %d）",
				    cmd[1], rps);
			}
		}
		LOG("CONFIG_INIT %dx%d 宏块 %dx%d，rows_per_slice=%u（单 slice）",
		    width, height, mb_w, mb_h, cmd[1]);
	}
	cmd[2] = width;
	cmd[3] = height;
	r = ioctl_u32(fd, AMVENC_AVC_IOC_CONFIG_INIT, cmd);
	if (r < 0) {
		LOG("CONFIG_INIT %dx%d 失败: %d", width, height, r);
		goto err;
	}
	e->in_off	= cmd[AMVENC_BUF_DCT_START];
	e->in_size	= cmd[AMVENC_BUF_DCT_SIZE];
	e->out_off	= cmd[AMVENC_BUF_BITS_START];
	e->out_size	= cmd[AMVENC_BUF_BITS_SIZE];
	e->scale_off	= cmd[AMVENC_BUF_SCALE_START];
	e->scale_size	= cmd[AMVENC_BUF_SCALE_SIZE];
	e->dump_off	= cmd[AMVENC_BUF_DUMP_START];
	e->dump_size	= cmd[AMVENC_BUF_DUMP_SIZE];
	e->cbr_off	= cmd[AMVENC_BUF_CBR_START];
	e->cbr_size	= cmd[AMVENC_BUF_CBR_SIZE];

	LOG("会话就绪 %dx%d canvas_w=%d align_h=%d in=%u(+%u) out=%u(+%u) mmap=%zu",
	    width, height, e->canvas_w, e->align_h,
	    e->in_off, e->in_size, e->out_off, e->out_size, e->mmap_size);

	if (e->in_size < (uint32_t)(e->canvas_w * e->align_h * 3 / 2)) {
		LOG("驱动输入区偏小: %u < %d", e->in_size,
		    e->canvas_w * e->align_h * 3 / 2);
		goto err;
	}

	/*
	 * ★ G12B 关键修复：canvas_config() 是软件空壳，硬件 video-lut
	 * 从未被写 ⇒ MFDIN 读垃圾地址 ⇒ 噪声画面。此处扫描驱动登记的
	 * canvas 表（228 起 8 项）并把有效表项直写进硬件 LUT。
	 *
	 * ★ v4.3.0：调用签名已改为只传 w_hint（高度由登记表 size 反推），
	 *   不再传 stride/align_h —— 旧写法在 stride 与登记表实际画布宽度
	 *   失配时会算出荒谬高度（实测 2088960/640=3264）。
	 */
	/*
	 * ★ v4.8.2（第三方实测缺陷：syslog 洪水，4.5h 写 58.5 万行/103MB，
	 *   把 6.2G 根分区顶到 97%）：旧代码此处**硬编码 verbose=1**，
	 *   而 oes_lut_sync() 在每帧编码前都会被无条件调用（防 canvas 被
	 *   踩，见 encode 路径注释），poke_one() 在 verbose 时对每个表项
	 *   fprintf(stderr, "[oes-lut] poke idx=...") ⇒ 每帧 7~8 行 × 25fps
	 *   全部经 journald 进 syslog。v4.3.0 修日志洪水时只关了 daemon 的
	 *   -v（dlog 通道），漏了 LUT 这条独立通道。
	 *   现改为：默认**静默**，仅当环境变量 OES_LUT_VERBOSE 非空时才
	 *   打开（排障用，与 OES_VENC_DUMPIN 同风格）。
	 */
	if (oes_lut_init(&e->lut, getenv("OES_LUT_VERBOSE") != NULL) < 0) {
		LOG("video-lut 初始化失败（编码将产生噪声）");
		e->lut = NULL;
	} else {
		int poked = oes_lut_sync(e->lut, e->fd, width, (uint32_t)e->align_h);

		LOG("video-lut 同步: poke %d 项 (w_hint=%d align_h=%d)",
		    poked, width, e->align_h);
	}

	*out = e;
	return 0;
err:
	if (e->base)
		munmap(e->base, e->mmap_size);
	close(fd);
	free(e);
	return -EIO;
}

void oes_amvenc_close(struct oes_amvenc *e)
{
	if (!e)
		return;
	if (e->lut) {
		oes_lut_close(e->lut);
		e->lut = NULL;
	}
	if (e->base)
		munmap(e->base, e->mmap_size);
	if (e->fd >= 0)
		close(e->fd);		/* ⚠️ 厂商 release 缺陷触发点 */
	free(e);
}

/*
 * ★★★ NEW_CMD addr_info[46] —— 真正的量化开关（2026-10-10 攻陷）
 *
 *   症状：4K HDR → 1080p 硬转码恒定产出 ~229Mbps（目标 15Mbps），
 *        而 cmd[6] 的标量 quant 从 0 拉到 255 单帧字节**纹丝不动**
 *        （控制在 1379KB，偏差 <1.2%），QP_MODE(0x0b) 入参 0..63
 *        也只有"模式"语义、没有任何率失真斜坡。一度判定"本台编码器
 *        不支持码率控制"。
 *
 *   转机：把 addr_info 的 52 个槽位逐个注入取值做差分扫描
 *        （工具 t_slotscan.c），发现**只有槽位 46 有响应**：
 *          注入 0x00000400 → 577689 字节（PSNR 55.6 dB）
 *          注入 0x00001000 →  15468 字节（PSNR 43.7 dB）  ← 断崖
 *          注入 ≥0x1000    →  恒定 15468 字节（再也不变小）
 *        也就是说我们原先填 0 的会话处于"几乎不量化"的状态，
 *        把该字段抬过阈值就打开了正常量化，体积直降 ~40 倍，
 *        而相对基线仍有 43.7 dB —— 不是丢帧或坏码流
 *        （ffprobe 能数出 1 帧，ffmpeg 能解出完整画面）。
 *
 *   ⚠️ 已知未解之谜（不影响使用，但别误判）：
 *     · ≥0x1000 之后完全平坦 ⇒ 它是**开关**，不是连续 QP，做不了
 *       逐帧率控。想要不同画质只能靠分辨率/帧率，不能靠这个槽位。
 *     · 阈值落在 0x400..0x1000 之间，具体语义（是位还是量级比较）
 *       尚未拆解。别再往"QP 尺度"上想。
 *
 *   开关量：OES_VENC_SLOT46=<值>，默认 0x1000。设为 0 可退回旧行为。
 */
static uint32_t amvenc_slot46(void)
{
	static unsigned long v;
	static int done;

	if (!done) {
		const char *s = getenv("OES_VENC_SLOT46");

		v = (s && s[0]) ? strtoul(s, NULL, 0) : 0x1000u;
		done = 1;
		LOG("addr_info[46] 量化开关 = %#lx%s", v, s && s[0] ? "(环境变量)" : "(默认)");
	}
	return (uint32_t)v;
}

/* ---------------------------------------------------------------- */
int oes_amvenc_spspps(struct oes_amvenc *e)
{
	uint32_t cmd[AMVENC_ADDR_INFO_U32];
	uint32_t outsz;
	int st = -1, r;

	if (!e)
		return -EINVAL;
	if (e->sps_pps_len > 0)
		return e->sps_pps_len;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = AMVENC_CMD_SEQUENCE;
	cmd[1] = AMVENC_UCODE_MODE_FULL;
	cmd[2] = (uint32_t)e->qp;
	cmd[3] = AMVENC_FLUSH_OUTPUT;
	cmd[4] = 0;
	r = ioctl_u32(e->fd, AMVENC_AVC_IOC_NEW_CMD, cmd);
	if (r < 0) {
		LOG("SEQUENCE NEW_CMD 失败: %d", r);
		return r;
	}

	r = wait_done(e, 3000);
	if (r < 0) {
		LOG("SEQUENCE 等待完成失败: %d", r);
		return r;
	}

	outsz = get_output_size(e, &st);
	if (!status_is_done(st)) {
		LOG("SEQUENCE 状态异常: stage=%d outsz=%u", st, outsz);
		return -EREMOTEIO;
	}
	{
		uint32_t sps = (outsz >> 16) & 0xffff;
		uint32_t pps = outsz & 0xffff;
		uint32_t total = sps + pps;

		if (total == 0 || total > sizeof(e->sps_pps)) {
			LOG("SPS/PPS 长度异常 sps=%u pps=%u", sps, pps);
			return -EREMOTEIO;
		}
		memcpy(e->sps_pps, e->base + e->out_off, total);
		e->sps_pps_len = (int)total;
		LOG("SPS/PPS 获取成功: sps=%u pps=%u total=%u", sps, pps, total);
	}
	return e->sps_pps_len;
}

/* ---------------------------------------------------------------- */
static void fill_input(struct oes_amvenc *e, const uint8_t *y, int y_stride,
		       const uint8_t *uv, int uv_stride, int fmt)
{
	uint8_t *dst = e->base + e->in_off;
	int cw = canvas_stride(e, fmt);
	int h = e->height;
	int ah = e->align_h;
	int i;
	uint8_t *yp = dst;
	uint8_t *uvp = dst + (size_t)cw * ah;

	memset(dst, 0, (size_t)cw * ah * 3 / 2);

	for (i = 0; i < h; i++)
		memcpy(yp + (size_t)i * cw, y + (size_t)i * y_stride, e->width);

	if (fmt == AMVENC_FMT_YUV420) {
		/* U 平面 */
		for (i = 0; i < h / 2; i++)
			memcpy(uvp + (size_t)i * (cw / 2),
			       uv + (size_t)i * uv_stride, e->width / 2);
		/* V 平面：紧跟在 U 之后（copy_to_local 的约定） */
		{
			const uint8_t *v = uv + (size_t)uv_stride * (h / 2);
			uint8_t *vp = uvp + (size_t)(cw / 2) * ah / 2;
			for (i = 0; i < h / 2; i++)
				memcpy(vp + (size_t)i * (cw / 2),
				       v + (size_t)i * uv_stride, e->width / 2);
		}
	} else {
		/* NV12 / NV21 交错平面 */
		for (i = 0; i < h / 2; i++)
			memcpy(uvp + (size_t)i * cw,
			       uv + (size_t)i * uv_stride, e->width);
	}
}

/* 前向声明（picture_cmd 定义在文件后段） */
static int picture_cmd(struct oes_amvenc *e, uint32_t *cmd, const char *what);

int oes_amvenc_encode(struct oes_amvenc *e, const uint8_t *y, int y_stride,
		      const uint8_t *uv, int uv_stride, int fmt, int idr,
		      uint8_t *out, size_t outcap, int *is_key)
{
	uint32_t cmd[AMVENC_ADDR_INFO_U32];
	uint32_t outsz, framesize;
	uint8_t *ob;
	int st = -1, r, copy;

	if (!e || !y || !uv || !out)
		return -EINVAL;
	if (fmt != AMVENC_FMT_NV12 && fmt != AMVENC_FMT_NV21 &&
	    fmt != AMVENC_FMT_YUV420)
		return -EINVAL;

	if (e->sps_pps_len == 0) {
		r = oes_amvenc_spspps(e);
		if (r < 0)
			return r;
	}

	/* ★ 每帧编码前同步 LUT：硬件 video-lut 是**全局唯一**的
	 * （实测两会话 canvas 槽位 228~236 完全重叠），会被别的会话、
	 * 固件或上层组件踩掉。旧代码靠"值未变则跳过"的缓存判断，
	 * 一旦被踩就再也写不回去 ⇒ 编码器读错画布 ⇒ 输出极小或噪点。
	 * 现在每次编码前无条件重刷（8 组寄存器写，<1us，相对 20ms 可忽略）。 */
	if (e->lut)
		oes_lut_sync(e->lut, e->fd, e->width, (uint32_t)e->align_h);

	fill_input(e, y, y_stride, uv, uv_stride, fmt);

	/* ★ 调试钩子（默认关）：OES_VENC_DUMPIN 指定目录时把喂给硬件
	 *   编码器的 canvas 缓冲原样落盘，用于区分「输入数据坏」还是
	 *   「编码器/码流坏」。生产环境不设该变量 ⇒ 零开销。 */
	if (e->dumpin) {
		static int _dseq;
		char _fn[256];
		FILE *_fp;

		snprintf(_fn, sizeof(_fn), "%s/frame_%04d.nv12", e->dumpin, _dseq++);
		_fp = fopen(_fn, "wb");
		if (_fp) {
			fwrite(e->base + e->in_off, 1,
			       (size_t)e->canvas_w * e->align_h * 3 / 2, _fp);
			fclose(_fp);
		}
	}

	framesize = (uint32_t)canvas_stride(e, fmt) * e->align_h * 3 / 2;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = idr ? AMVENC_CMD_IDR : AMVENC_CMD_NON_IDR;
	cmd[1] = AMVENC_UCODE_MODE_FULL;
	cmd[2] = AMVENC_TYPE_LOCAL;		/* 帧已在驱动输入区内 */
	cmd[3] = (uint32_t)fmt;
	cmd[4] = 0;				/* LOCAL 模式下被忽略 */
	cmd[5] = framesize;
	cmd[6] = (uint32_t)e->qp;
	cmd[7] = AMVENC_FLUSH_INPUT | AMVENC_FLUSH_OUTPUT | AMVENC_FLUSH_DUMP;
	cmd[8] = AMVENC_DONE_TIMEOUT_MS;
	cmd[9] = cmd[10] = cmd[11] = cmd[12] = 0;	/* crop t/b/l/r */
	cmd[13] = (uint32_t)e->width;
	cmd[14] = (uint32_t)e->height;
	cmd[15] = 0;				/* scale_enable */
	cmd[16] = 0;				/* nr_mode；IDR 会被驱动强制为 0 */
	cmd[46] = amvenc_slot46();		/* ★ 量化开关，见下方注释 */

	r = picture_cmd(e, cmd, "PICTURE");
	if (r < 0) {
		LOG("NEW_CMD 失败: %d", r);
		e->errors++;
		return r;
	}

	r = wait_done(e, 5000);
	if (r < 0) {
		LOG("等待编码完成失败: %d", r);
		e->errors++;
		return r;
	}

	outsz = get_output_size(e, &st);

	/*
	 * 首帧保护：若 canvas 表在本帧编码时才登记完（本帧仍用了旧
	 * LUT），输出会是噪声巨帧或状态异常。补 poke 后重编一次。
	 *
	 * ★ v4.3.0 修正：旧代码在重编路径里**手抄了一份简化 cmd**
	 *   （只填 0/1/2/3/5/6/7/8/13/14/46，漏了 9~12 crop、15 scale、
	 *   16 nr_mode）。主路径完整、重编路径残缺 ⇒ 两条路径产出的码流
	 *   不一致，实测表现为输出里混入损坏帧、解码报
	 *   "error while decoding MB ... bytestream <负数>"，且同一 seq
	 *   在日志里出现两次。
	 *   现在改为：**完整 cmd 只构造一次**，重编直接复用同一个数组，
	 *   保证两条路径逐位一致。
	 */
	if ((st == AMVENC_ST_ERROR || outsz == 0 ||
	     outsz + e->sps_pps_len + 1024 > outcap) && e->lut) {
		int poked = oes_lut_sync(e->lut, e->fd, e->width,
					 (uint32_t)e->align_h);

		if (poked > 0) {
			LOG("输出异常(stage=%d outsz=%u)，LUT 已补 %d 项，重编一次",
			    st, outsz, poked);
			r = picture_cmd(e, cmd, "PICTURE(retry)");
			if (r == 0 && wait_done(e, 5000) == 0)
				outsz = get_output_size(e, &st);
		}
	}

	if (!status_is_done(st) || outsz == 0) {
		LOG("编码状态异常 stage=%d outsz=%u", st, outsz);
		e->errors++;
		return -EREMOTEIO;
	}

	ob = e->base + e->out_off;

	/*
	 * cache 竞态防护：驱动在 IRQ 收尾里做 cache flush，用户态
	 * poll 到 DONE 立即读偶发拿到旧值。用「码流必以 start code
	 * 开头」做校验，未通过则稍候重读（最多 10 次 × 2ms）。
	 */
	{
		int retry;

		for (retry = 0; retry < 10; retry++) {
			if (ob[0] == 0 && ob[1] == 0 && ob[2] == 0 &&
			    ob[3] == 1)
				break;
			if (retry == 0) {
				outsz = get_output_size(e, &st);
				if (outsz == 0)
					break;
			}
			usleep(2000);
		}
		if (!(ob[0] == 0 && ob[1] == 0 && ob[2] == 0 && ob[3] == 1)) {
			LOG("输出无 start code（cache 竞态或硬件异常）"
			    " stage=%d outsz=%u", st, outsz);
			e->errors++;
			return -EREMOTEIO;
		}
	}

	copy = (int)outsz;
	if (idr) {
		size_t total = (size_t)e->sps_pps_len + outsz;
		if (total > outcap) {
			LOG("输出缓冲不足: 需要 %zu 有 %zu", total, outcap);
			e->errors++;
			return -ENOSPC;
		}
		memcpy(out, e->sps_pps, e->sps_pps_len);
		memcpy(out + e->sps_pps_len, ob, outsz);
		copy = (int)total;
		if (is_key)
			*is_key = 1;
	} else {
		if ((size_t)outsz > outcap) {
			LOG("输出缓冲不足: 需要 %u 有 %zu", outsz, outcap);
			e->errors++;
			return -ENOSPC;
		}
		memcpy(out, ob, outsz);
		if (is_key) {
			/* P 帧不该带 IDR，保险起来扫一下 NAL type 5 */
			int k = 0;
			size_t i;
			for (i = 0; i + 4 < (size_t)outsz; i++) {
				if (out[i] == 0 && out[i + 1] == 0 &&
				    out[i + 2] == 1 &&
				    (out[i + 3] & 0x1f) == 5) {
					k = 1;
					break;
				}
			}
			*is_key = k;
		}
	}

	/*
	 * SUBMIT：更新片头计数并交换 dblk/ref 画布。
	 * 不做这一步 P 帧的参考关系会错 —— 厂商库同样每帧调用。
	 */
	{
		uint32_t sub = idr ? AMVENC_CMD_IDR : AMVENC_CMD_NON_IDR;

		if (ioctl_u32(e->fd, AMVENC_AVC_IOC_SUBMIT, &sub) < 0)
			LOG("SUBMIT 失败（不致命）");
	}

	e->frames++;
	return copy;
}

unsigned long oes_amvenc_frames(const struct oes_amvenc *e)
{
	return e ? e->frames : 0;
}

unsigned long oes_amvenc_errors(const struct oes_amvenc *e)
{
	return e ? e->errors : 0;
}

int oes_amvenc_canvas_w(const struct oes_amvenc *e)
{
	return e ? e->canvas_w : 0;
}

void oes_amvenc_set_qp(struct oes_amvenc *e, int qp)
{
	if (!e)
		return;
	if (qp < 20)
		qp = 20;
	/*
	 * ★ v4.8.0：上限 52 → 51。
	 *   H.264 合法 QP 上限就是 51；下发 52 会被厂商驱动
	 *   (encoder.c 的 qp range check) 以 LOG_ERROR 打印 "me 52" 并钳回 51
	 *   ⇒ dmesg 刷屏 + RC 状态失真。详见 oes-vencd.c 里 OESVENCD_QP_MAX 的注释。
	 */
	if (qp > 51)
		qp = 51;
	e->qp = qp;
}

int oes_amvenc_align_h(const struct oes_amvenc *e)
{
	return e ? e->align_h : 0;
}

/*
 * ⭐ 调试口 2（2026-10-10）：NEW_CMD 槽位覆盖。
 *   实测 QP 26→44 单帧大小几乎不变，怀疑 cmd[6] 不是微码真正读取的 quant 槽。
 *   由环境变量驱动，正常部署不会设置 ⇒ 对生产零影响。
 *     OES_VENC_DBG_IDX=<槽位>  OES_VENC_DBG_VAL=<值>
 */
static void cmd_dbg_override(uint32_t *cmd, size_t n)
{
	const char *s = getenv("OES_VENC_DBG_IDX");
	const char *v;
	int idx;
	unsigned long val = 0;

	if (!s || !s[0])
		return;
	idx = atoi(s);
	v = getenv("OES_VENC_DBG_VAL");
	if (v && v[0])
		val = strtoul(v, NULL, 0);
	if (idx >= 0 && (size_t)idx < n)
		cmd[idx] = (uint32_t)val;

	/*
	 * ★ 联合扫描支持（2026-10-10）：先把 [46] 的量化和量化开关打开，
	 *   再单独覆盖某一个槽位 —— 用于找"打开量化后才有意义"的参数
	 *   （例如真正的 QP）。生产不会设这些变量。
	 */
	{
		const char *k = getenv("OES_VENC_DBG_KEEP46");

		if (k && k[0] && idx != 46) {
			unsigned long v46 = strtoul(k, NULL, 0);

			if (46 < (int)n)
				cmd[46] = (uint32_t)v46;
		}
	}
}

static int picture_cmd(struct oes_amvenc *e, uint32_t *cmd, const char *what)
{
	int r;

	cmd_dbg_override(cmd, AMVENC_ADDR_INFO_U32);
	r = ioctl_u32(e->fd, AMVENC_AVC_IOC_NEW_CMD, cmd);
	if (r < 0)
		LOG("%s NEW_CMD 失败: %d", what, r);
	return r;
}

int oes_amvenc_ioctl(struct oes_amvenc *e, unsigned long request, void *arg)
{
	if (!e)
		return -EINVAL;
	if (ioctl(e->fd, request, arg) < 0)
		return -errno;
	return 0;
}

size_t oes_amvenc_input_size(const struct oes_amvenc *e)
{
	return e ? (size_t)e->canvas_w * e->align_h * 3 / 2 : 0;
}
