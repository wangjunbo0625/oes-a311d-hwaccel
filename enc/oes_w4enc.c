/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_w4enc.c - Wave420L HEVC 编码会话（用户态）
 *
 * 走 /dev/HevcEnc（Amlogic 原厂 Wave420L 驱动）+ vpuapi。
 *
 * 三个必须遵守的事实（本机实测，改了会挂）：
 *   1. /dev/HevcEnc 的 dma-buf mmap 在本内核上不可用（pgoff>0 一律 EINVAL），
 *      因此 vdi 层的 virt_addr 恒为 0，所有数据搬运走 oes_vcopy2 的
 *      OES_VCOPY_WRITE/READ ioctl（见 vdi/linux/vdi.c 的 oes_vc_copy）。
 *      ⇒ 本文件只调 vdi_write_memory / vdi_read_memory，绝不自己 mmap。
 *   2. vpuapi 是**进程级单例**（实例池、register 映射、固件都是全局的），
 *      所以本模块用一把全局互斥锁串行化所有 API 调用。多路转码时确实会
 *      排队，但 W4 本身只有 1 个 core，排队不影响总吞吐。
 *   3. 电源域与父时钟必须由 oes-hevc-power.service 先开好（bit24/25 +
 *      bit12/13，四路父时钟全开）。本文件不碰电源——碰了会和内核里的
 *      encoder/vpu 驱动抢状态。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>

#include "vpuapi.h"
#include "vdi.h"
#include "oes_w4enc.h"

/* ------------------------------------------------------------------ *
 * 分段计时（2026-11-12）：OES_W4_PROF=1 时每 60 帧输出一次平均值。
 * 目的：分清「源帧写入 / 硬件编码等待 / 码流回读」三段各占多少，
 *       定位链路 1080p 只有 19fps（单体 48fps）的真实瓶颈。
 * 生产环境不设该变量 ⇒ 除一次 getenv 外零开销。
 * ------------------------------------------------------------------ */
static long g_prof_copyin, g_prof_enc, g_prof_copyout;
static long g_prof_frames;
static int  g_prof_on = -1;

static inline long w4_now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/* vpuapifunc.h 里的内部枚举，公开头文件不含，这里给等价定义 */
#ifndef SRC_BUFFER_ALLOCATED
#define SRC_BUFFER_ALLOCATED	1	/* 缓冲已分配，可写 */
#endif
#ifndef SRC_BUFFER_USE_ENCODE
#define SRC_BUFFER_USE_ENCODE	3	/* 已送 VPU */
#endif

#define FW_ENV			"OES_W4_FW"
#define FW_DEFAULT		"/usr/local/oes-hwaccel/wave/monet.bin"
#define W4_CORE			0
#define MAX_RECON		8
#define MAX_SRC			4
#define NUM_BS_BUF		2
/* 码流缓冲：1080p 单帧 IDR 约 300~600KB，给 4MB 足够；按分辨率再放大 */
#define BS_BUF_MIN		(4u << 20)

struct oes_w4enc {
	EncHandle	handle;
	int		core;

	int		w, h;		/* 显示宽高 */
	int		stride;		/* 源帧 stride（32 对齐） */
	int		fbw, fbh;	/* 源帧对齐宽高（8 对齐） */

	int		fps, gop, bitrate, qp;

	EncOpenParam	op;
	EncOutputInfo	oi;

	vpu_buffer_t	vbStream[NUM_BS_BUF];
	vpu_buffer_t	vbRecon[MAX_RECON];
	FrameBuffer	fbRecon[MAX_RECON];
	vpu_buffer_t	vbSrc[MAX_SRC];
	FrameBuffer	fbSrc[MAX_SRC];
	int		n_recon, n_src;

	int		bs_idx, src_idx;
	unsigned long	frames, errors;
	int		ready;
};

/* vpuapi 全局状态 ⇒ 所有调用串行 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* 固件只加载一次（进程内） */
static int	g_fw_loaded;
static Uint16	*g_bitcode;
static Uint32	g_bitcode_words;

static void w4log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "[w4enc] ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static int load_bitcode(void)
{
	const char *path = getenv(FW_ENV);
	FILE *f;
	long n;
	Uint16 *buf;

	if (g_fw_loaded)
		return 0;
	if (!path || !*path)
		path = FW_DEFAULT;

	f = fopen(path, "rb");
	if (!f) {
		w4log("固件打开失败 %s: %s", path, strerror(errno));
		return -1;
	}
	if (fseek(f, 0, SEEK_END) < 0 ||
	    (n = ftell(f)) <= 0 ||
	    fseek(f, 0, SEEK_SET) < 0) {
		w4log("固件尺寸读取失败 %s", path);
		fclose(f);
		return -1;
	}
	buf = (Uint16 *)malloc((size_t)n);
	if (!buf) {
		fclose(f);
		return -1;
	}
	if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
		w4log("固件读取不完整 %s", path);
		free(buf);
		fclose(f);
		return -1;
	}
	fclose(f);

	g_bitcode = buf;
	g_bitcode_words = (Uint32)(n / 2);
	g_fw_loaded = 1;
	w4log("固件已加载 %s (%ld 字节, %u words)", path, n, g_bitcode_words);
	return 0;
}

static void fill_open_param(EncOpenParam *op, const struct oes_w4enc *e)
{
	EncHevcParam *p = &op->EncStdParam.hevcParam;

	memset(op, 0, sizeof(*op));
	op->bitstreamFormat	= STD_HEVC;
	op->picWidth		= e->w;
	op->picHeight		= e->h;
	op->frameRateInfo	= e->fps > 0 ? e->fps : 30;
	op->bitRate		= e->bitrate;
	op->gopSize		= e->gop > 0 ? e->gop : 60;
	op->MESearchRange	= 3;
	op->rcInitDelay		= 0;
	op->vbvBufferSize	= 0;
	op->meBlkMode		= 0;
	op->frameSkipDisable	= 1;
	op->sliceMode.sliceMode		= 1;	/* 1 slice per picture */
	op->sliceMode.sliceSizeMode	= 1;
	op->sliceMode.sliceSize		= 115;
	op->intraRefreshNum	= 0;
	op->rcIntraQp		= -1;
	op->userQpMax		= -1;
	op->userGamma		= (Uint32)(0.75 * 32768);
	op->rcIntervalMode	= 1;		/* frame level */
	op->mbInterval		= 0;
	op->MEUseZeroPmv	= 0;
	op->intraCostWeight	= 400;

	op->coreIdx		= e->core;
	op->cbcrOrder		= CBCR_ORDER_NORMAL;
	op->cbcrInterleave	= 1;		/* NV12 */
	op->frameEndian		= 0;
	op->streamEndian	= 0;
	op->sourceEndian	= 0;
	op->ringBufferEnable	= FALSE;

	/* ---- HEVC 标准参数 ---- */
	p->profile		= HEVC_PROFILE_MAIN;
	p->level		= 0;
	p->tier			= 0;
	p->internalBitDepth	= 8;
	op->srcBitDepth		= 8;
	p->chromaFormatIdc	= 0;		/* 420 */
	p->losslessEnable	= 0;
	p->constIntraPredFlag	= 0;
	p->enableAFBCD		= 0;
	p->useLongTerm		= 0;

	p->gopPresetIdx		= PRESET_IDX_IPPPP;	/* 全 P，低延迟 */
	p->decodingRefreshType	= 1;			/* IDR */
	p->intraPeriod		= e->gop > 0 ? e->gop : 60;
	p->intraQP		= e->qp;
	p->confWinTop = p->confWinBot = p->confWinLeft = p->confWinRight = 0;
	p->independSliceMode = 0;
	p->independSliceModeArg = 0;
	p->dependSliceMode = 0;
	p->dependSliceModeArg = 0;
	p->intraRefreshMode = 0;
	p->intraRefreshArg = 0;
	p->useRecommendEncParam = 1;

	/* 码率控制 */
	op->rcEnable		= e->bitrate > 0 ? TRUE : FALSE;
	op->initialDelay	= 3000;
	p->intraQpOffset	= 0;
	p->initBufLevelx8	= 1;
	p->bitAllocMode		= 0;
	{
		int i;

		for (i = 0; i < MAX_GOP_NUM; i++)
			p->fixedBitRatio[i] = 1;
	}
	p->cuLevelRCEnable	= 0;
	p->hvsQPEnable		= 1;
	p->hvsQpScale		= 2;
	p->hvsQpScaleEnable	= 1;

	p->minQp = 8;  p->maxQp = 51;  p->maxDeltaQp = 10;
	p->minQpI = 8; p->maxQpI = 51;
	p->minQpP = 8; p->maxQpP = 51;
	p->minQpB = 8; p->maxQpB = 51;
	p->hvsMaxDeltaQp	= 10;

	p->gopParam.enTemporalLayerQp	= 0;
	p->gopParam.tidQp0	= 30;
	p->gopParam.tidQp1	= 33;
	p->gopParam.tidQp2	= 36;
	p->gopParam.tidPeriod0	= 60;
	p->gopParam.customGopSize = 0;
	p->gopParam.useDeriveLambdaWeight = 0;

	p->transRate		= 0;
	p->numTicksPocDiffOne	= 0;
	p->timeScale		= op->frameRateInfo * 1000;
	p->numUnitsInTick	= 1000;
	p->vuiParam.vuiParamFlags = 0;	/* 0 = 不编 VUI（省帧头，且播放器不挑） */

	p->chromaCbQpOffset	= 0;
	p->chromaCrQpOffset	= 0;
	p->initialRcQp		= 63;
	p->nrYEnable = p->nrCbEnable = p->nrCrEnable = 0;
	p->nrNoiseEstEnable	= 0;
	p->intraMinQp		= 8;
	p->intraMaxQp		= 51;
	p->rcWeightParam	= 2;
	p->rcWeightBuf		= 128;
	p->ctuOptParam.roiEnable	= 0;
	p->ctuOptParam.roiDeltaQp	= 3;
	p->ctuOptParam.ctuQpEnable	= 0;
}

static void free_all(struct oes_w4enc *e)
{
	int i;

	for (i = 0; i < NUM_BS_BUF; i++)
		if (e->vbStream[i].size)
			vdi_free_dma_memory(e->core, &e->vbStream[i]);
	for (i = 0; i < e->n_recon; i++)
		if (e->vbRecon[i].size)
			vdi_free_dma_memory(e->core, &e->vbRecon[i]);
	for (i = 0; i < e->n_src; i++)
		if (e->vbSrc[i].size)
			vdi_free_dma_memory(e->core, &e->vbSrc[i]);
}

/* 读 /proc/meminfo 的 CmaFree（KB）；读不到返回 -1 */
static long cma_free_kb(void)
{
	FILE *f;
	char line[160];
	long v = -1;

	f = fopen("/proc/meminfo", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "CmaFree: %ld kB", &v) == 1)
			break;
	}
	fclose(f);
	return v;
}

/*
 * ★★★ 紧急回收 CMA ★★★
 *
 * 【为什么需要】本机 DTB 把 linux,cma 标成了 "map reusable"（896MB），
 *   意思是普通内核分配可以借用这块物理内存。于是系统跑一阵、文件缓存
 *   涨到 2GB 后，CmaFree 会被挤到只剩十几 MB（实测两次：13.2MB / 30.3MB）。
 *
 * 【后果】编码器一个 1080p 会话要 ~22MB CMA。硬分配失败时原厂驱动的
 *   失败路径处理不干净，会直接把整机拖挂 —— 2026-11-12 连崩三次的
 *   真正根因就是这个，不是 VPU_DeInit，也不是 ABI 不匹配。
 *
 * 【做法】只丢 page cache（/proc/sys/vm/drop_caches 写 1）。实测能把
 *   CmaFree 从 13MB 拉回 465MB。**不清 slab**（写 3 会连带回收 dentry/
 *   inode，转码期间每次命中都要重建，代价没必要）。
 *   调用时机被限制在「余量不足」这一分支里，正常转码零开销。
 */
static void cma_reclaim(void)
{
	int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);

	if (fd < 0)
		return;
	if (write(fd, "1\n", 2) < 0)
		;
	close(fd);
}

/*
 * ★★★ 上电前置检查（2026-11-12，7 次崩机后新增）★★★
 *
 * Wave420L 的父时钟 / 电源域 / 缓存一致拷贝通道分别由三个模块建立：
 *   oes_fclk_on（四路父时钟）→ oes_wave_on2（退出睡眠 + 解除隔离）
 *   → oes_vcopy2（DCache 刷新的物理拷贝）
 * 缺任何一个，编码器就处于未上电/隔离/无时钟状态。此时哪怕只是 open 设备
 * 后写一个寄存器，也会让 AXI 总线挂死 —— 整机楔死、SSH/Web/ping 全断、
 * 无任何日志、rmmod 也挂，只能断电。
 *
 * 实测：11-12 全部 7 次"崩机"都是开机时 /vol1 尚未挂载完，上电脚本把三个
 * .ko 判为"缺少"而跳过（RemainAfterExit 让 systemd 永不重试）造成的。
 * 硬件从未损坏：补上 insmod 后 640x480 / 720p 编码全部零错误通过。
 *
 * ⇒ 这里做硬性闸门：状态文件不在或模块缺失就直接返回 -ENODEV，
 *   让上层降级到 H.264/软编，**绝不去碰设备**。
 *   OES_W4_SKIP_PWRCHK=1 可跳过（仅限排障，跳过即承担挂机风险）。
 */
#define PWR_STATE_FILE	"/run/oes-hevc.ready"

static int module_loaded(const char *name)
{
	FILE *f = fopen("/proc/modules", "r");
	char line[256];
	size_t n = strlen(name);
	int found = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, name, n) && (line[n] == ' ' || line[n] == '\t')) {
			found = 1;
			break;
		}
	}
	fclose(f);
	return found;
}

static int hevc_power_ready(void)
{
	static const char *need[] = { "oes_fclk_on", "oes_wave_on2", "oes_vcopy2" };
	int i;

	if (getenv("OES_W4_SKIP_PWRCHK")) {
		w4log("⚠ 已跳过上电前置检查（OES_W4_SKIP_PWRCHK=1）");
		return 1;
	}
	if (access(PWR_STATE_FILE, R_OK) != 0) {
		w4log("拒绝开会话：%s 不存在 ⇒ oes-hevc-power 未成功上电",
		      PWR_STATE_FILE);
		return 0;
	}
	for (i = 0; i < (int)(sizeof(need) / sizeof(need[0])); i++) {
		if (!module_loaded(need[i])) {
			w4log("拒绝开会话：模块 %s 未加载 ⇒ 编码器未上电，"
			      "此时写寄存器会导致整机挂死", need[i]);
			return 0;
		}
	}
	return 1;
}

int oes_w4enc_open(struct oes_w4enc **out, int w, int h, int fps, int gop,
		   int bitrate, int qp)
{
	struct oes_w4enc *e;
	EncInitialInfo init;
	FrameBufferAllocInfo alloc;
	RetCode ret;
	int i, fb_size, src_size;

	if (!out)
		return -EINVAL;

	if (!hevc_power_ready())
		return -ENODEV;

	e = (struct oes_w4enc *)calloc(1, sizeof(*e));
	if (!e)
		return -ENOMEM;

	e->core		= W4_CORE;
	e->w		= w;
	e->h		= h;
	e->fps		= fps > 0 ? fps : 30;
	e->gop		= gop > 0 ? gop : 60;
	e->bitrate	= bitrate > 0 ? bitrate : 0;
	e->qp		= (qp >= 12 && qp <= 48) ? qp : 26;

	/*
	 * ★★★ CMA 水位守卫。本机预留 linux,cma 896MB + codec-mm-cma 308MB，
	 *   但开机后可分配余量实测只有 ~187MB。一个 1080p HEVC 会话需要
	 *   minFrameBufferCount(约5) + 源帧(2) 共约 7 块 YUV420，约 22MB。
	 *   余量不足时硬分配失败会留下半初始化状态，极端情况拖垮整机；
	 *   这里提前拒绝，让上层熔断降级到 H.264，绝不硬闯。
	 */
	{
		long fb		= (long)((w + 31) & ~31) * ((h + 7) & ~7) * 3 / 2;
		long need_kb	= fb / 1024 * 7 + 20480;	/* 7 块 + 20MB 安全垫 */
		long free_kb	= cma_free_kb();

		if (free_kb >= 0 && free_kb < need_kb) {
			/*
			 * ★ 先回收 page cache（本机 CMA 被文件缓存挤占是常态），
			 *   回收后仍不够才拒绝。绝不硬分配 —— 硬分配失败会挂机。
			 */
			cma_reclaim();
			free_kb = cma_free_kb();
			w4log("CMA 回收后 %ldKB（需要 %ldKB，%dx%d）",
			      free_kb, need_kb, w, h);
			if (free_kb >= 0 && free_kb < need_kb) {
				w4log("CMA 仍不足，拒绝开会话：%ldKB < %ldKB",
				      free_kb, need_kb);
				free(e);
				return -ENOSPC;
			}
		}
	}

	pthread_mutex_lock(&g_lock);

	if (load_bitcode() < 0) {
		pthread_mutex_unlock(&g_lock);
		free(e);
		return -ENOENT;
	}

	ret = VPU_InitWithBitcode(e->core, g_bitcode, g_bitcode_words);
	if (ret != RETCODE_SUCCESS && ret != RETCODE_CALLED_BEFORE) {
		w4log("VPU_InitWithBitcode 失败 0x%x", ret);
		pthread_mutex_unlock(&g_lock);
		free(e);
		return -EIO;
	}

	fill_open_param(&e->op, e);

	e->fbw = (w + 7) & ~7;
	e->fbh = (h + 7) & ~7;
	e->stride = (w + 31) & ~31;

	/* 码流缓冲 */
	for (i = 0; i < NUM_BS_BUF; i++) {
		e->vbStream[i].size = BS_BUF_MIN;
		if (vdi_allocate_dma_memory(e->core, &e->vbStream[i]) < 0) {
			w4log("码流缓冲分配失败");
			goto fail;
		}
	}
	e->op.bitstreamBuffer	= e->vbStream[0].phys_addr;
	e->op.bitstreamBufferSize = e->vbStream[0].size;

	ret = VPU_EncOpen(&e->handle, &e->op);
	if (ret != RETCODE_SUCCESS) {
		w4log("VPU_EncOpen 失败 0x%x", ret);
		goto fail;
	}

	ret = VPU_EncGetInitialInfo(e->handle, &init);
	if (ret != RETCODE_SUCCESS) {
		w4log("VPU_EncGetInitialInfo 失败 0x%x", ret);
		VPU_EncClose(e->handle);
		e->handle = NULL;
		goto fail;
	}

	/* recon 帧缓冲 */
	e->n_recon = init.minFrameBufferCount;
	if (e->n_recon > MAX_RECON)
		e->n_recon = MAX_RECON;
	fb_size = VPU_GetFrameBufSize(e->core, e->stride, e->fbh,
				      COMPRESSED_FRAME_MAP, FORMAT_420, 1, NULL);
	if (fb_size <= 0)
		fb_size = e->stride * e->fbh * 3 / 2;
	w4log("初始信息: minFrameBuf=%d minSrcFrame=%d recon=%d B",
	      init.minFrameBufferCount, init.minSrcFrameCount, fb_size);

	for (i = 0; i < e->n_recon; i++) {
		e->vbRecon[i].size = (Uint32)fb_size;
		if (vdi_allocate_dma_memory(e->core, &e->vbRecon[i]) < 0) {
			w4log("recon 缓冲分配失败");
			goto fail;
		}
		e->fbRecon[i].bufY  = e->vbRecon[i].phys_addr;
		e->fbRecon[i].bufCb = (PhysicalAddress)-1;
		e->fbRecon[i].bufCr = (PhysicalAddress)-1;
		e->fbRecon[i].size  = (Uint32)fb_size;
		e->fbRecon[i].updateFbInfo = TRUE;
	}

	/*
	 * ★ Wave420L 的 recon 帧缓冲**只能**压缩格式：vpuapi 的
	 *   ProductVpuRegisterFramebuffer() 在 HEVC_ENC 分支里硬性要求
	 *   mapType == COMPRESSED_FRAME_MAP，否则直接返回
	 *   RETCODE_NOT_SUPPORTED_FEATURE(0x13)。
	 */
	ret = VPU_EncRegisterFrameBuffer(e->handle, e->fbRecon, e->n_recon,
					 e->stride, e->fbh, COMPRESSED_FRAME_MAP);
	if (ret != RETCODE_SUCCESS) {
		w4log("VPU_EncRegisterFrameBuffer 失败 0x%x", ret);
		VPU_EncClose(e->handle);
		e->handle = NULL;
		goto fail;
	}

	/* 源帧缓冲（供 vdi_write_memory 写入） */
	memset(&alloc, 0, sizeof(alloc));
	alloc.mapType		= LINEAR_FRAME_MAP;
	alloc.format		= FORMAT_420;
	alloc.cbcrInterleave	= 1;
	alloc.stride		= e->stride;

	src_size = VPU_GetFrameBufSize(e->core, e->stride, e->fbh,
				       LINEAR_FRAME_MAP, FORMAT_420, 1, NULL);
	if (src_size <= 0)
		src_size = e->stride * e->fbh * 3 / 2;
	/* 源缓冲按 stride*height*1.5 精确铺，写满即可 */
	src_size = e->stride * e->fbh * 3 / 2;

	e->n_src = init.minSrcFrameCount > 0 ? init.minSrcFrameCount : 2;
	if (e->n_src > MAX_SRC)
		e->n_src = MAX_SRC;

	for (i = 0; i < e->n_src; i++) {
		e->vbSrc[i].size = (Uint32)src_size;
		if (vdi_allocate_dma_memory(e->core, &e->vbSrc[i]) < 0) {
			w4log("源帧缓冲分配失败");
			VPU_EncClose(e->handle);
			e->handle = NULL;
			goto fail;
		}
		e->fbSrc[i].bufY  = e->vbSrc[i].phys_addr;
		e->fbSrc[i].bufCb = (PhysicalAddress)-1;
		e->fbSrc[i].bufCr = (PhysicalAddress)-1;
		e->fbSrc[i].size  = (Uint32)src_size;
		e->fbSrc[i].updateFbInfo = TRUE;
		e->fbSrc[i].srcBufState = SRC_BUFFER_ALLOCATED;
	}

	/* 源帧必须走官方分配（填 mapType/stride/format 等内部字段） */
	{
		FrameBufferAllocInfo ai;

		memset(&ai, 0, sizeof(ai));
		ai.mapType	= LINEAR_FRAME_MAP;
		ai.format	= FORMAT_420;
		ai.cbcrInterleave = 1;
		ai.stride	= e->stride;
		ai.height	= e->fbh;
		ai.endian	= 0;
		ai.type		= FB_TYPE_PPU;
		ai.num		= e->n_src;
		ai.nv21		= 0;
		ret = VPU_EncAllocateFrameBuffer(e->handle, ai, e->fbSrc);
		if (ret != RETCODE_SUCCESS) {
			w4log("VPU_EncAllocateFrameBuffer 失败 0x%x", ret);
			VPU_EncClose(e->handle);
			e->handle = NULL;
			goto fail;
		}
	}

	e->ready = 1;
	pthread_mutex_unlock(&g_lock);
	w4log("会话就绪 %dx%d stride=%d fb=%dx%d recon=%d src=%d qp=%d rc=%d",
	      w, h, e->stride, e->fbw, e->fbh, e->n_recon, e->n_src,
	      e->qp, e->bitrate);

	*out = e;
	return 0;

fail:
	free_all(e);
	free(e);
	pthread_mutex_unlock(&g_lock);
	return -EIO;
}

void oes_w4enc_close(struct oes_w4enc *e)
{
	if (!e)
		return;

	pthread_mutex_lock(&g_lock);
	if (e->handle) {
		VPU_EncClose(e->handle);
		e->handle = NULL;
	}
	free_all(e);
	/*
	 * ★★★ 绝对不能调 VPU_DeInit ★★★
	 *
	 * 原厂文档要求 VPU_Init / VPU_DeInit 成对，但 VPU_DeInit 内部会
	 * vdi_release() → close(/dev/HevcEnc)。本机原厂驱动的 release 回调
	 * 会关掉编码器电源域，**实测直接整机挂死**（2026-11-12 两次崩机，
	 * 其中一次就是只跑完一个 720p 会话就挂）。
	 *
	 * 结论：这个 fd 必须从守护进程启动起一直常开，close 一次都不行。
	 * 会话切换只做 EncClose（纯寄存器/实例级），不动设备。
	 * 由此带来的状态残留，用「全局单会话 + 让路租约」在上层规避
	 * （见 oes-vencd.c 的 hevc_close_others）。
	 */
	pthread_mutex_unlock(&g_lock);

	w4log("会话关闭 帧=%lu 错=%lu", e->frames, e->errors);
	free(e);
}

int oes_w4enc_encode(struct oes_w4enc *e, const uint8_t *y, int y_stride,
		     const uint8_t *uv, int uv_stride, int fmt, int idr,
		     uint8_t *out, size_t outcap, int *is_key)
{
	EncParam ep;
	RetCode ret;
	int idx, bs, reason, loop;
	size_t ylen, uvlen;
	uint8_t *dst;
	long tp0 = 0, tp1 = 0, tp2 = 0;

	if (!e || !e->ready || !e->handle)
		return -EINVAL;
	if (is_key)
		*is_key = 0;
	if (g_prof_on < 0)
		g_prof_on = getenv("OES_W4_PROF") ? 1 : 0;
	if (g_prof_on)
		tp0 = w4_now_us();

	/* 只支持 NV12/NV21（硬件原生），YUV420 由调用方转好 */
	if (fmt != OES_W4_FMT_NV12 && fmt != OES_W4_FMT_NV21)
		return -EINVAL;

	ylen  = (size_t)y_stride * (size_t)e->h;
	uvlen = (size_t)uv_stride * (size_t)((e->h + 1) / 2);
	if (ylen + uvlen > e->vbSrc[0].size) {
		w4log("输入超出缓冲 %zu+%zu > %u", ylen, uvlen, e->vbSrc[0].size);
		return -EINVAL;
	}

	pthread_mutex_lock(&g_lock);

	idx = e->src_idx;
	e->src_idx = (e->src_idx + 1) % e->n_src;

	/* 目标物理基址：Y 平面起点，UV 紧随其后（NV12 交织布局） */
	dst = (uint8_t *)(uintptr_t)e->vbSrc[idx].phys_addr;
	if (vdi_write_memory(e->core, (unsigned int)(uintptr_t)dst, (unsigned char *)y,
			     (int)ylen, 0) < 0) {
		w4log("Y 平面写入失败");
		e->errors++;
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}
	if (vdi_write_memory(e->core,
			     (unsigned int)(uintptr_t)dst + (unsigned int)ylen,
			     (unsigned char *)uv, (int)uvlen, 0) < 0) {
		w4log("UV 平面写入失败");
		e->errors++;
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}
	if (g_prof_on)
		tp1 = w4_now_us();	/* 源帧拷贝结束 */

	memset(&ep, 0, sizeof(ep));
	ep.srcIdx		= idx;
	ep.sourceFrame		= &e->fbSrc[idx];
	ep.sourceFrame->sourceLBurstEn = 0;
	ep.sourceFrame->srcBufState = SRC_BUFFER_USE_ENCODE;
	ep.srcEndFlag		= 0;
	ep.quantParam		= e->qp;
	ep.forcePicQpEnable	= 1;
	ep.forcePicQpI		= e->qp;
	ep.forcePicQpP		= e->qp;
	ep.forcePicQpB		= e->qp;
	/*
	 * ★★ 绝不能设 forcePicTypeEnable ★★
	 *   PIC_TYPE_I 是「I 帧」，不是「IDR」。一旦置位，固件会按"强制 I"
	 *   覆盖掉 decodingRefreshType 的 IDR 语义 ⇒ 整个流里**一个 IDR 都没有**
	 *   （实测 NAL 全是 type=1 TRAIL_R），ffprobe 直接报
	 *   "Invalid data found when processing input"。
	 *   IDR 由 openParam 的 intraPeriod + decodingRefreshType=1 交给固件
	 *   自动产生；首帧固件必定输出 IDR。需要"立刻来一个关键帧"时改走
	 *   VPU_EncGiveCommand(ENC_SET_FORCE_IDR)，而不是强制帧类型。
	 */
	ep.forcePicTypeEnable	= 0;
	ep.forcePicType		= PIC_TYPE_P;
	ep.codeOption.implicitHeaderEncode = 1;	/* IDR 自动带 VPS/SPS/PPS */
	ep.codeOption.encodeAUD	= 0;
	ep.codeOption.encodeEOS	= 0;
	memset(&ep.ctuOptParam, 0, sizeof(ep.ctuOptParam));

	bs = (e->bs_idx + 1) % NUM_BS_BUF;
	e->bs_idx = bs;
	ep.picStreamBufferAddr = e->vbStream[bs].phys_addr;
	ep.picStreamBufferSize = e->vbStream[bs].size;

	ret = VPU_EncStartOneFrame(e->handle, &ep);
	if (ret != RETCODE_SUCCESS) {
		w4log("VPU_EncStartOneFrame 失败 0x%x", ret);
		e->errors++;
		e->fbSrc[idx].srcBufState = SRC_BUFFER_ALLOCATED;
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}

	for (loop = 0; loop < 200; loop++) {
		reason = VPU_WaitInterrupt(e->core, 100);
		if (reason == -1)
			continue;
		if (reason & (1 << INT_WAVE_ENC_PIC)) {
			VPU_ClearInterrupt(e->core);
			break;
		}
		if (reason)
			VPU_ClearInterrupt(e->core);
	}
	if (loop >= 200) {
		w4log("编码中断超时");
		e->errors++;
		e->fbSrc[idx].srcBufState = SRC_BUFFER_ALLOCATED;
		pthread_mutex_unlock(&g_lock);
		return -ETIMEDOUT;
	}

	memset(&e->oi, 0, sizeof(e->oi));
	ret = VPU_EncGetOutputInfo(e->handle, &e->oi);
	if (ret != RETCODE_SUCCESS) {
		w4log("VPU_EncGetOutputInfo 失败 0x%x", ret);
		e->errors++;
		e->fbSrc[idx].srcBufState = SRC_BUFFER_ALLOCATED;
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}

	e->fbSrc[idx].srcBufState = SRC_BUFFER_ALLOCATED;
	e->frames++;
	if (g_prof_on)
		tp2 = w4_now_us();	/* 硬件编码结束（Start+Wait+GetOutput） */

	if (!e->oi.bitstreamSize || e->oi.bitstreamSize > outcap ||
	    !e->oi.bitstreamBuffer) {
		pthread_mutex_unlock(&g_lock);
		return 0;
	}

	if (vdi_read_memory(e->core, (unsigned int)e->oi.bitstreamBuffer,
			    out, (int)e->oi.bitstreamSize, 0) < 0) {
		w4log("码流读取失败 %u", e->oi.bitstreamSize);
		e->errors++;
		pthread_mutex_unlock(&g_lock);
		return -EIO;
	}

	if (g_prof_on) {
		long tp3 = w4_now_us();

		g_prof_copyin  += tp1 - tp0;
		g_prof_enc     += tp2 - tp1;
		g_prof_copyout += tp3 - tp2;
		if (++g_prof_frames % 60 == 0) {
			w4log("PROF[60] 源拷贝=%.2fms 硬件编码=%.2fms 码流回读=%.2fms 合计=%.2fms",
			      g_prof_copyin / 60.0, g_prof_enc / 60.0,
			      g_prof_copyout / 60.0,
			      (g_prof_copyin + g_prof_enc + g_prof_copyout) / 60.0);
			g_prof_copyin = g_prof_enc = g_prof_copyout = 0;
		}
	}

	if (is_key)
		*is_key = (idr || e->frames == 1) ? 1 : 0;

	ret = (RetCode)e->oi.bitstreamSize;
	pthread_mutex_unlock(&g_lock);
	return (int)ret;
}

void oes_w4enc_set_qp(struct oes_w4enc *e, int qp)
{
	if (!e)
		return;
	if (qp < 12)
		qp = 12;
	if (qp > 48)
		qp = 48;
	e->qp = qp;
}

unsigned long oes_w4enc_frames(const struct oes_w4enc *e)
{
	return e ? e->frames : 0;
}

unsigned long oes_w4enc_errors(const struct oes_w4enc *e)
{
	return e ? e->errors : 0;
}
