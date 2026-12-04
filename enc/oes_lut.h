/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_lut.h - 共享 video-lut 硬件直写（G12B canvas_config 软件空壳修复）
 *
 * ★ v4.3.0（2026-10-11）重写要点：
 *   - READ_CANVAS 不幂等，改为**单遍遍历、读到即用**；
 *   - 不再依赖外部 stride 推导高度，改为由登记表 size 反推 cav_width；
 *   - 去掉"值未变则跳过"缓存（硬件 LUT 全局共享，会被别人踩）。
 */
#ifndef _OES_LUT_H_
#define _OES_LUT_H_

#include <stdint.h>

struct oes_lut;

/* 打开 /dev/mem 并映射 video-lut 寄存器窗口。verbose != 0 时打印每次 poke。 */
int  oes_lut_init(struct oes_lut **out, int verbose);

/* 关闭并释放。 */
void oes_lut_close(struct oes_lut *L);

/*
 * 扫描编码器 canvas 登记表（READ_CANVAS，228 起 9 项），把有效表项同步进
 * 硬件 video-lut。
 *
 * ★ v4.9.1 语义：**调用方必须传入本会话的真实画布高度 align_h**。
 *
 *   ⚠️ v4.3.0~v4.9.0 的「扫描反推」在 1080p 上有致命缺陷：
 *     第一遍用「size/span 的商且 %16==0」猜 Y 平面高度并取**最小**，
 *     而 1080p 的 UV 平面高度 = ALIGN16(1080)/2 = 544 恰好也是 16 的
 *     倍数 ⇒ align_h 被误判成 544 ⇒ Y 平面槽（228/231/234）一个都
 *     不写，硬件沿用上一个会话（如 720p）的 Y 条目（错误地址 + 1280
 *     步长）扫 1920 宽画布 ⇒ 亮度梳状条纹、隔行粉/红（色度却正确）。
 *     720p/360p 的 UV 高（360/184）不是 16 的倍数，侥幸躲过。
 *     实测指纹：1080p 会话 poke 5 项（应 8 项，Y 3 项缺失）。
 *
 *   现在高度由会话直接给出（驱动登记表本来就按 ALIGN16(h) 登记，
 *   见 oes_amvenc 的 align_h = al16(height)），本函数只做「精确匹配」：
 *     size == span*align_h   → Y 平面，按 (span, align_h) 写
 *     size == span*align_h/2 → UV 平面，按 (span, align_h/2) 写
 *   既排除驱动内部固定缓冲（idx 236），也排除跨会话残留。
 *
 *   amvenc_fd : /dev/amvenc_avc 的 fd
 *   width     : 本会话真实编码宽度（= CONFIG_INIT 传入的 width）
 *   align_h   : 本会话画布高度 = ALIGN16(height)（Y 平面真实行数）
 *
 * 返回本次实际 poke 次数（登记表未就绪时为 0，调用方下一帧重试）。
 */
int  oes_lut_sync(struct oes_lut *L, int amvenc_fd, int width, uint32_t align_h);

/* 统计：累计 poke 次数。 */
void oes_lut_stats(struct oes_lut *L, unsigned long *npoke);

#endif /* _OES_LUT_H_ */
