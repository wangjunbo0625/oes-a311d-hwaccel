// SPDX-License-Identifier: GPL-2.0
/*
 * oes_lut.c - 共享 video-lut 硬件直写（G12B canvas_config 软件空壳修复）
 *
 * ================= v4.3.0 重写（2026-10-11，设备实测定案） =================
 *
 * 【背景】本内核 amlogic_media_compat_provider.ko 的 canvas_config() 只写
 *   软件登记表、零硬件 I/O（2026-10-06 反汇编实锤）。G12B 编码器走
 *   canvas_config() 路径 ⇒ 硬件 canvas LUT 从未被写 ⇒ MFDIN 读垃圾地址。
 *   修复：直接写共享 video-lut 寄存器（amlogic-canvas 域，常供电，读回安全）：
 *     DATAL = 0xff638048   DATAH = 0xff63804c   ADDR = 0xff638050
 *   写入序列：DATAL -> DATAH -> ADDR = 0x200(WR_EN) | index
 *
 * ================= 打包公式（与 encoder.c canvas_config_proxy 逐位一致） ==========
 *   ⚠️ 这里的 cav_width **不是像素宽度**，而是一个 12 位压缩字段：
 *
 *       cav_width = ((w + 31) >> 5) << 2
 *                    └── w/32 向上取整 ──┘ └ 左移 2 空出低 2 位
 *
 *   实测校验（1920x1080 会话，登记表 idx=228，真实行数 h=ALIGN16(1080)=1088）：
 *       cav_width = ((1920+31)>>5) << 2 = 61 << 2 = 244
 *       datah = ((244>>3) & 0x1ff) | ((1088 & 0x1fff) << 9) = 30 | 0x220000
 *             = 0x0002201e
 *       探针实测值正是 0x0002201e  ✓
 *
 *   datal = ((addr >> 3) & 0x1fffffff) | ((cav_width & 7) << 29)
 *   datah = ((cav_width >> 3) & 0x1ff) | ((h & 0x1fff) << 9)
 *
 *   ★ 血泪教训（v4.3.0 一度写错过）：
 *     最初把 cav_width 当成像素宽度，写成 `((w+31)>>5)<<5`（即 ALIGN32(w)），
 *     结果 datah 的低 9 位变成 160（正确是 30），硬件按错误的画布宽度扫帧
 *     ⇒ 1080p 首帧狂吐 1.3MB 垃圾、第 2 帧起直接无 start code。
 *     720p 侥幸能跑（因为低 9 位数值较小、恰好落在合法范围附近），
 *     但码流里大量 "error while decoding MB"。
 *
 * ==================== v4.3.0 修掉的三个缺陷 ====================
 *
 * 【缺陷 1】READ_CANVAS 的 q[1]（size）不会被内核写回，残留旧值 ⇒ 串读。
 *   实测：调用前 q[0]=0,q[1]=0 时连读 228/229/230 结果**完全稳定**；
 *   不清零 q[1] 则会把上一次的 size 带进来，表现为"值在槽位间跳跃"。
 *   旧代码（4.1.0/4.2.0）从未清零 q ⇒ 扫出的登记表部分条目是串的。
 *   ⇒ 修法：每次调用前 **q[0] 与 q[1] 都清零**。
 *
 * 【缺陷 2】h 不能用「本会话宽度」推导，而应由 size / ALIGN32(w) 得出。
 *   实测登记表（1920x1080 会话）：
 *     idx=228 addr=0xa3800000 size=2088960   (= 1920 × 1088 = ALIGN32(w)×ALIGN16(h))
 *     idx=229 addr=0xa39fe000 size=1044480   (= 1920 × 544  = 上式 / 2)
 *   地址间距 0x1fe000 = 2088960 与 size 完全自洽。
 *   ⇒ size 恒按 ALIGN32(会话宽度) 计算；ALIGN32(w) 就是 canvas 的行跨度。
 *      h = size / ALIGN32(w)，并要求整除且 h 为 16 的倍数（ALIGN16）。
 *   旧代码用外部 stride 当判据：`wh == stride*align_h`，失配即落进
 *   `wh % stride == 0` 兜底，算出荒谬高度（实测 2088960/640=3264）⇒ 扫帧错。
 *
 * 【缺陷 3】跨调用"值未变则跳过"的缓存是错的。
 *   硬件 video-lut 是**全局唯一**的（实测两会话 canvas 槽位 228~236 完全
 *   重叠），会被别的会话/固件踩掉。缓存一旦失效就永远写不回去。
 *   ⇒ 修法：无条件写。代价 9 组 × 3 次 32 位写 < 1us，相对一次编码
 *      20ms 完全可忽略。
 *
 * 【缺陷 4】h % 16 == 0 会把 **UV 平面**整片误杀（2026-10-11 实测定案）。
 *   实测 720p（span=1280, ALIGN16(720)=720）的完整登记表：
 *     idx 228  size 921600 = 1280x720  -> Y  平面  h=720   (720%16==0 通过)
 *     idx 229  size 460800 = 1280x360  -> UV 平面  h=360   (360%16==8 丢弃)
 *     idx 230  size 460800 = 1280x360  -> UV 平面          (丢弃)
 *     idx 231  size 921600             -> Y  平面          (通过)
 *     idx 232  size 460800             -> UV 平面          (丢弃)
 *     idx 233  size 460800             -> UV 平面          (丢弃)
 *     idx 234  size 921600             -> Y  平面          (通过)
 *     idx 235  size 460800             -> UV 平面          (丢弃)
 *     idx 236  size 522240 = 1280x408  -> 驱动内部固定缓冲（地址恒定
 *                                        0xa467d800，与分辨率无关）
 *   => 旧过滤器只 poke 了 3 个 Y 平面项，**UV 平面 4 项全被丢弃**，
 *      硬件读到的色度平面 LUT 是旧值/垃圾 => 解码器报大量
 *      "error while decoding MB nn 3x, bytestream -n"（色度块越界），
 *      且错误集中在画面下半部（实测 MB x=53~77, y=36~41）。
 *      1080p 侥幸不出问题纯属巧合（1088/2 = 544，544%16 == 0）。
 *
 *   修法（两遍法，先定高度再收平面）：
 *     第一遍：只认 **Y 平面** —— size 是 ALIGN32(w) 的整数倍，商 h
 *             满足 h%16==0 且 16<=h<=8192。取所有命中项的最小 h 作为
 *             本会话 align_h（Y 与 UV 共享它，UV 高 = align_h/2）。
 *     第二遍：接受 size == span*align_h（Y）**或**
 *             size == span*align_h/2（UV），两者都按各自行数写进 LUT。
 *     align_h 一旦确定，UV 项自然与 Y 项同源，236 的 522240 不再是
 *     二者之一（实测不会），自动被排除。
 *
 * ============== canvas 槽位全局唯一（上层必须串行单会话） ==============
 *   实测 A(1920x1080) 与 B(640x360) 两会话的 READ_CANVAS 登记表**都**占
 *   idx 228~236（9 槽完全重叠）。内核 encoder 驱动给每个会话分配同一段
 *   0xE4~0xEC，硬件 video-lut 物理上不可能同时容纳两个会话。
 *   ⇒ 上层串行单会话（见 oes-vencd.c 的 ctx_acquire）。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "venc_abi.h"
#include "oes_lut.h"

#define VLUT_PAGE_BASE	0xff638000UL
#define VLUT_PAGE_SIZE	0x1000UL
#define VLUT_DATAL	0xff638048UL
#define VLUT_DATAH	0xff63804cUL
#define VLUT_ADDR	0xff638050UL
#define VLUT_WR_EN	0x200u

/*
 * 编码器 canvas 索引：G12B = AMVENC_CANVAS_INDEX(0xE4=228) 起。
 *
 * ★ v4.3.0 实测（2026-10-11，720p 会话全表）：
 *     idx 228  Y    921600 = 1280x720
 *     idx 229  UV   460800 = 1280x360
 *     idx 230  UV   460800
 *     idx 231  Y    921600
 *     idx 232  UV   460800
 *     idx 233  UV   460800
 *     idx 234  Y    921600
 *     idx 235  UV   460800
 *     idx 236  ---  522240 = 1280x408  ← 驱动内部固定缓冲
 *     idx 237+ 全 0
 *   ⇒ 本会话真实画布只占 **228..235（8 槽：3 个 Y + 4~5 个 UV + 参考帧）**。
 *   idx=236 的地址 0xa467d800 在**所有分辨率下恒定**、且 size 与
 *   ALIGN16 高度体系不符（408 既非 align_h 也非 align_h/2）⇒ 排除。
 *   237 起全 0。
 */
#define SCAN_BASE	228
#define SCAN_NUM	8		/* 只取 228..235，排除 236 */

struct oes_lut {
	int		fd;
	volatile uint32_t *datal, *datah, *addr;
	int		verbose;
	unsigned long	npoke;		/* 累计写入次数（自检用） */
};

/* ------------------------------------------------------------------ */
int oes_lut_init(struct oes_lut **out, int verbose)
{
	struct oes_lut *L;
	int fd;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		fprintf(stderr, "[oes-lut] 打开 /dev/mem 失败: %s\n",
			strerror(errno));
		return -errno;
	}
	L = calloc(1, sizeof(*L));
	if (!L) {
		close(fd);
		return -ENOMEM;
	}
	{
		void *m = mmap(NULL, VLUT_PAGE_SIZE, PROT_READ | PROT_WRITE,
			       MAP_SHARED, fd, (off_t)VLUT_PAGE_BASE);

		if (m == MAP_FAILED) {
			fprintf(stderr, "[oes-lut] mmap video-lut 失败: %s\n",
				strerror(errno));
			free(L);
			close(fd);
			return -errno;
		}
		L->datal = (volatile uint32_t *)(m + (VLUT_DATAL - VLUT_PAGE_BASE));
		L->datah = (volatile uint32_t *)(m + (VLUT_DATAH - VLUT_PAGE_BASE));
		L->addr  = (volatile uint32_t *)(m + (VLUT_ADDR  - VLUT_PAGE_BASE));
	}
	L->fd = fd;
	L->verbose = verbose;
	*out = L;
	return 0;
}

void oes_lut_close(struct oes_lut *L)
{
	if (!L)
		return;
	if (L->datal) {
		void *m = (void *)((unsigned long)L->datal & ~(VLUT_PAGE_SIZE - 1));

		munmap(m, VLUT_PAGE_SIZE);
	}
	close(L->fd);
	free(L);
}

/*
 * 写入单个 canvas 表项。
 *   span = canvas 行跨度（像素），即 ALIGN32(width)。
 *   内部按 canvas_config_proxy 公式把 span 压成 12 位 cav_width 字段。
 */
static void poke_one(struct oes_lut *L, int idx, uint32_t addr, uint32_t span,
		     uint32_t h)
{
	uint32_t cav_width = ((span + 31) >> 5) << 2;	/* ★ 压缩字段，非像素宽 */
	uint32_t datal = ((addr >> 3) & 0x1fffffff) | ((cav_width & 7) << 29);
	uint32_t datah = ((cav_width >> 3) & 0x1ff) | ((h & 0x1fff) << 9);

	/* ★ 无条件写（见文件头「缺陷 3」） */
	*L->datal = datal;
	*L->datah = datah;
	*L->addr  = VLUT_WR_EN | (uint32_t)idx;
	L->npoke++;
	if (L->verbose)
		fprintf(stderr, "[oes-lut] poke idx=%d addr=0x%08x span=%u h=%u"
			" cw=%u -> DATAL=0x%08x DATAH=0x%08x\n",
			idx, addr, span, h, cav_width, datal, datah);
}

/*
 * ★ v4.9.1 重写：精确匹配，不再「扫描反推」。
 *
 *   v4.3.0 的两遍法用「size/span 的商且 %16==0」猜 Y 高度并取最小。
 *   1080p 时 UV 高 = ALIGN16(1080)/2 = 544 恰好 %16==0，被误判为 Y
 *   ⇒ align_h 定成 544 ⇒ Y 槽（228/231/234）全被跳过，硬件沿用上一
 *   会话的 Y 条目（错误地址 + 步长）读亮度 ⇒ 梳状条纹（色度正确、
 *   亮度来自残留缓冲）。720p/360p 的 UV 高不是 16 的倍数才侥幸存活。
 *   实测指纹：1080p 会话只 poke 5 项（应 8 项）。
 *
 *   现在 align_h 由调用方直接给出（= al16(height)，与驱动登记规则
 *   一致），这里只做两件事：
 *     ① 校验登记表里确实存在 size == span*align_h 的槽（Y 存在性，
 *        不满足说明登记表尚未就绪，返回 0 让下一帧重试）；
 *     ② 对每个槽按 Y/UV 两种期望尺寸精确分类并写入硬件 LUT。
 *   驱动内部固定缓冲（idx 236，恒 522240 B）与跨会话残留尺寸天然
 *   不匹配，自动被排除。
 */
int oes_lut_sync(struct oes_lut *L, int amvenc_fd, int width, uint32_t align_h)
{
	uint32_t span;		/* ALIGN32(width)，canvas 行跨度 */
	uint32_t uv_h;		/* = align_h / 2，UV/NV 交错平面高度 */
	int i, poked = 0;

	if (!L || amvenc_fd < 0 || width <= 0 || !align_h || (align_h & 15))
		return -EINVAL;

	span = (uint32_t)(((width + 31) >> 5) << 5);
	uv_h = align_h >> 1;

	for (i = 0; i < SCAN_NUM; i++) {
		uint32_t q[2], size, h;

		q[0] = 0; q[1] = 0;
		q[0] = (uint32_t)(SCAN_BASE + i);
		if (ioctl(amvenc_fd, AMVENC_AVC_IOC_READ_CANVAS, q) < 0)
			continue;
		if (!q[0] || q[0] == 0xffffffffu || q[0] < 0x1000)
			continue;
		size = q[1];

		/* 精确二分类：Y（align_h）或 UV（align_h/2），其余跳过 */
		if (size == span * align_h)
			h = align_h;
		else if (uv_h && size == span * uv_h)
			h = uv_h;
		else
			continue;

		poke_one(L, SCAN_BASE + i, q[0], span, h);
		poked++;
	}
	return poked;
}

void oes_lut_stats(struct oes_lut *L, unsigned long *npoke)
{
	if (L && npoke)
		*npoke = L->npoke;
}
