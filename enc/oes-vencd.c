// SPDX-License-Identifier: GPL-2.0
/*
 * oes-vencd.c - OES H.264 硬编守护进程
 *
 * 职责：从 /dev/oes-vencd 领任务（V4L2 M2M 节点派发）→ 用 /dev/amvenc_avc
 *       完成硬件编码 → 把码流写回 CAPTURE 缓冲 → 回报任务完成。
 *
 * 为什么需要它：厂商编码缓冲全在 encoder.ko 自己的 mmap 区内，且其 release
 * 路径有已知缺陷，长驻进程可以一次 open、长期使用。
 *
 * 用法：
 *   oes-vencd [-f] [-v] [-l <logfile>]
 *     -f  前台运行（默认后台？本程序始终前台，由 systemd/rc 管理）
 *     -v  详细日志
 *
 * ---------------------------------------------------------------
 * v4.9.0 变更（2026-10-14，输入=第三方 v4.8.2 异机实测报告）：
 *   ① ★ 平面 YUV420 / YUV420M → NV12 **交错转换**（缺陷④，本版主修）
 *        旧行为：把「U 平面 + V 平面」原样交给 amvenc，硬件按交错布局
 *                误读 ⇒ 花屏；色度残差暴涨还让码控失灵（实测 ~103 Mbps
 *                对目标 2 Mbps、QP 顶到上限）。
 *        新行为：planar_to_nv12() 逐行交错成 NV12 的 UV 平面后再编码
 *                ⇒ 上层零改动、画面正确、码控恢复。
 *        ⚠️ 曾试"内核不广告 YUV420 + 让 ffmpeg 自动插缩放"，实测证伪：
 *           ffmpeg 的 h264_v4l2m2m 不做格式转换，S_FMT 回读不一致即
 *           AVERROR(EINVAL)（-22，0 字节出片），把花屏升级成整链失败。
 *   ② QP 贴住上/下限且判据仍成立时，每 300 帧打一条「目标码率不可达」
 *      明示日志，并直接指向 OES_VENC_QP_MAX 这个旋钮（缺陷⑤"QP 顶 42"）。
 *      ⇒ 让"顶到上限"从谜团变成一句可执行建议。
 *   ③ 保留 v4.8.2 的 RC 与 QP 区间环境变量（OES_VENC_QP_MIN/MAX）。
 * ---------------------------------------------------------------
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include "venc_abi.h"
#include "oes_amvenc.h"
#include "oes_w4enc.h"

/*
 * ★★★ v4.7.0 关键：映射表容量 96 → 512 ★★★
 *
 * 96 是「单会话时代」的尺寸：那时全局只保留 1 个 ctx 的映射，
 * 每 ctx 约 45 项（OUTPUT + CAPTURE 各若干平面与 buffer），
 * 96 绰绰有余。改成每 ctx 一个会话后，需求按路数线性增长：
 *
 *   实测（2026-10-12，1080p→720p，每路 1800 帧）
 *   | 同时存在的 ctx | 映射需求 | 96 是否够 | 结果              |
 *   |----------------|----------|-----------|-------------------|
 *   | 2（第 1 批）   | ~90      | 刚好够    | 1799/1799 帧 完整 |
 *   | 3（第 2/3 批） | ~135     | 溢出      | 掉到 1436~1687 帧 |
 *
 * 溢出时 map_get() 返回 NULL ⇒ CAPTURE 缓冲映射失败 ⇒ 整帧丢弃
 * （daemon 日志实测刷出大量「CAPTURE 缓冲映射失败」）。
 * ⚠️ 这正是 4.3.0 注释里那段「多会话 mmap 全失败」的真实原因 ——
 *    它发生在内核 m2m 的 vb2 映射路径，与硬件 canvas 毫无关系。
 *
 * 512 可容纳 10 路以上；每项仅数十字节，总开销约 20KB，可忽略。
 */
#define MAP_MAX		512

/* ===================================================================
 * ★ v4.2.0（2026-10-11）：并行工作线程
 *
 * 背景：内核 oes_venc_m2m 由「单槽锁步」改成「8 槽快速派发」后，
 *   内核实测能同时容纳 8 个待编码任务（used 连续涨到 8），
 *   但 daemon 仍是**单线程** `while(g.running){WAIT→process_job→DONE}`
 *   ⇒ 一次只处理一帧，任务环瞬间填满（实测"任务环已满 = 39 次"），
 *   并发能力被用户态白白浪费掉。
 *
 * 修法：WAIT 到任务后交给 worker 线程处理；主线程只负责领任务与回收。
 *   - 内核设备节点本身就是为多上下文设计的，每个 worker 一个 fd；
 *   - 每个 ctx 有**独立的输出缓冲**（原来 g.out 是全局单例，多 worker 会互相踩）；
 *   - 所有每-ctx 状态（编码会话 / QP / RC 积分 / 帧率）由互斥锁保护；
 *   - 线程池上限 OESVENCD_MAX_JOBS，达到上限时主线程退化为**内联处理**
 *     （即自然背压），不会无限涨线程。
 * =================================================================== */
#define OESVENCD_MAX_JOBS	8

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_done_cv = PTHREAD_COND_INITIALIZER;
static int g_active_jobs;
static unsigned long g_jobs_max;	/* 并发峰值，退出时打印 */

/* ===================================================================
 * ★★★ v4.7.0 关键决策：无论会话槽有几个，编码一律单线程锁步 ★★★
 *
 * 【4.3.0 的发现（仍然成立）】
 *   并行 worker 池会打乱「同一 ctx 的帧序」。实测（同一份 30 帧输入）：
 *     并行模式(g_parallel=1)：0,0,0,1,2,3,5,6,7,6,9,8,10,11,13,12,14
 *                              ↑ 乱序、重复、缺 4
 *     -s 单线程锁步          ：0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14  完全规整
 *
 *   原因：多个 worker 同时 WAIT 到不同 job 后再抢同一把 g_lock，
 *   抢锁顺序由调度器决定 ⇒ 同一 ctx 的两帧可能反序进入编码器
 *   ⇒ 参考帧错乱（P 帧引用到"未来"的画面）⇒ 残差暴涨。
 *
 * 【v4.7.0 补充：多会话槽**并不**解决帧序问题】
 *   会话槽只保证「同一 ctx 不被反复重开」，帧序仍须外部保证。
 *   且硬件编码器的输入画布是**两会话共享的同一段物理内存**
 *   （t_amvenc3 实测：两会话 in=0 / out=15728640 / mmap=20971520 完全相同）
 *   ⇒ 编码天然必须串行，否则互相覆写画布。
 *
 *   因此：worker 池一律关闭，主线程 WAIT→encode→DONE 锁步。
 *   硬件本身只有一路编码器，串行不损失真实吞吐。
 * =================================================================== */
static int g_parallel;		/* ★ v4.7.0：默认 0 = 单线程锁步；-p 强制开（仅调试） */

/* ------------------------------------------------------------------ *
 * ★★★ v4.9.1：全局 HEVC 熔断 ★★★
 *
 * 【为什么必须按后端、按全域熔断，而不是按尺寸】
 *   Wave420L 编码器只有 1 个 core（vpuapi 是进程级单例）。会话建立失败
 *   说明硬件/vpuapi 状态已经异常，此时**换分辨率也救不回来**，仍会继续
 *   Init 硬件。而每失败一次都可能留下未释放的 CMA 块：本机 CmaFree 开机
 *   只剩 ~187MB，一个 1080p 会话约 22MB，漏几个就把 CMA 打光 —— 内核
 *   分配失败会直接拖垮整机（2026-11-12 已因此崩机一次）。
 *
 * 【策略】
 *   失败一次 ⇒ 全域停用 HEVC 120 秒，期间所有 HEVC 请求立刻失败（不碰
 *   硬件、不重试）。到期后自动恢复尝试。
 *   ⚠️ 熔断期内**不降级到 H.264**：ffmpeg 声明的是 HEVC，偷偷给 H.264
 *      会产出格式不符的坏流，宁可让该次任务失败。
 * ------------------------------------------------------------------ */
static time_t	g_hevc_off_until;
#define OESVENCD_HEVC_OFF_SEC	120

/* 被让路的一方在这么多秒内不许回抢编码器（防止两路无限互踢） */
#define OESVENCD_HEVC_LEASE_SEC	10

/* ------------------------------------------------------------------ *
 * 分段计时（2026-11-12）：OES_VENC_DPROF=1 时每 60 帧打印一次平均值。
 *   WAIT阻塞 = ioctl(WAIT) 里等内核派任务的时间（= ffmpeg 提交间隔）
 *   处理     = process_job 全程（取缓冲 + 转换 + 硬件编码 + 写回）
 *   DONE     = ioctl(DONE) 交还内核
 * 用途：定位「硬件编码仅 12ms，端到端却 53ms」到底卡在哪一段。
 * ------------------------------------------------------------------ */
static long	g_dp_wait, g_dp_proc, g_dp_done, g_dp_n;
static int	g_dp_on = -1;

static long dn_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000L + t.tv_nsec / 1000L;
}


/*
 * ★ 2026-10-10：未配置 GOP 时的默认 IDR 间隔（帧）。
 *   mediasrv 走 V4L2 M2M 编码时不主动设 V4L2_CID_MPEG_VIDEO_GOP_SIZE，
 *   驱动侧默认清零下发 —— 也就是每帧远程 j->gop == 0。
 */
#define OESVENCD_DEF_GOP	60

/*
 * ★ QP 有效区间（2026-10-10 实测标定，详见 do_job() 里的码率控制注释）
 *   <20 等于不量化；>51 已触底，再高没有任何收益。
 *
 * ★★★ v4.8.0 关键修正：上限必须是 **51**，不能是 52 ★★★
 *
 *   H.264 的 QP 合法范围是 [0,51]。厂商编码器驱动
 *   `frame_sink/encoder/h264/encoder.c` 的「add qp range check」段会对
 *   三张量化表（i4 / i16 / me）逐项检查：
 *       if (*qp_tb > 51) {
 *           enc_pr(LOG_ERROR, "i4 %d "  / "i16 %d " / "me %d ", *qp_tb);
 *           *qp_tb = 51;                       (强行钳位)
 *       }
 *   一旦我们下发 52，后果有二：
 *     ① **dmesg 刷屏**：单帧最多 3 张表 × 32 项 = 96 条**无前缀裸 printk**
 *        （实测 dmesg 曾累积 1376 条 `me 52` / `i16 52`，就是它，
 *          且级别是 LOG_ERROR —— 看起来像硬件故障，实际只是取值越界）；
 *     ② **RC 状态与实编 QP 不一致**：我们以为在用 52，硬件被钳成 51
 *        ⇒ 码率模型恒有偏差，且 QP 永远"推不动"。
 *
 *   收敛到 51 后：非法值不再下发，日志自然消失，RC 与硬件完全一致。
 *
 * ★★ v4.8.2（第三方实测：码控摇摆，QP 在 20↔51 两端打摆、画面一阵清楚
 *   一阵模糊出色块）：旧的**静态**区间 [20,51] + 步长 ±1/±3 + 窗口 4 帧，
 *   在中低码率场景（720p@2Mbps）下就是极限环振荡器：
 *     - QP=20 时输出约为目标 20 倍 → 窗口 pct 爆表 → ±3 快速上推；
 *     - 推过平衡点后又一路压回 20 → 周而复始（实测 19 个采样点卡在 51）。
 *   改法（朋友实测建议 + 响应曲线复核）：
 *     - 默认区间收窄为 [26,42]：下限 26 以下"几乎不量化"纯属浪费；
 *       上限 42 再往上画质崩塌（QP>33 即见色块），超出部分宁可让码率
 *       略微超标也不再牺牲画质到不可用；
 *     - 区间可用环境变量 OES_VENC_QP_MIN / OES_VENC_QP_MAX 调整
 *       （绝对边界仍钳 [20,51]，且要求 max-min≥4 防退化）；
 *     - 步长去掉 ±3 跳变（只留 ±1/窗口）、死区放宽到 ±10%、
 *       IDR 帧不进窗口均值（见 do_job() RC 注释）。
 */
#define OESVENCD_QP_ABS_MIN	20	/* 硬件/响应曲线绝对下限 */
#define OESVENCD_QP_ABS_MAX	51	/* H.264 合法上限（见上方 v4.8.0 注释） */
#define OESVENCD_QP_MIN		26	/* 默认下限（可用 OES_VENC_QP_MIN 覆盖） */
#define OESVENCD_QP_MAX		42	/* 默认上限（可用 OES_VENC_QP_MAX 覆盖） */

/* RC 评估周期（帧）。短=反应快，长=抗 IDR 尖峰。
 * ★ v4.8.2：4→8。窗口越短越容易被单帧尖峰带偏（±3 跳步时代尤其明显）；
 *   8 帧配合 ±1 步长，收敛约 1~2 秒，肉眼平滑。 */
#define OESVENCD_RC_WINDOW	8

/* 时间戳推导至少要几个样本才采信（太少容易被首帧抖动带偏） */
#define OESVENCD_FPS_MIN_SAMPLES	2UL

/* ★ v4.4.0：滑动窗口大小。攒满即"锁定"本会话帧率，之后不再变。
 *   8 个间隔 ≈ 1/4 秒（30fps），既够稳又不至于让码率响应迟钝。 */
#define OESVENCD_FPS_WIN		8U

/* 兜底帧率：内核没下发、缓冲又都没时间戳时才用 */
#define OESVENCD_DEF_FPS	30

/* 时间戳推导的合理帧间隔区间（纳秒）：0.24 fps ~ 240 fps */
#define OESVENCD_NS_MIN		(1000000000ULL / 240ULL)
#define OESVENCD_NS_MAX		1000000000ULL

/*
 * ★ v4.4.0 重写：帧率估算从「全程累计平均」改为「滑动窗口中位数 + 锁定」。
 *
 * 【原缺陷（v4.2.0~v4.3.0）】
 *   derived = 1e9 * nsamples / accum_ns —— 对**自会话开始的所有间隔**求平均：
 *   - 会话开头的毛刺（首帧延迟、会话切换空档产生的大间隔）被**永久计入**，
 *     把平均值拖低且之后永远稀释不掉；
 *   - 每帧重算 ⇒ 数值随样本数缓慢漂移 ⇒ target_bits 逐帧变化 ⇒
 *     RC 积分被反复扰动。实测 derived 在 15/18/19/20 之间跳变
 *     （源明明是 30fps），WARN 帧率不一致刷屏，qp 顶满 52、
 *     码率被下压到目标的 1/3（目标 16KB/帧 实出 5KB/帧）。
 *
 * 【新方案】
 *   - 滑动窗口只保留最近 8 个有效间隔：毛刺最多污染 1 个样本，
 *     中位数天然免疫离群值；
 *   - 窗口攒满即"锁定"，本会话此后帧率不再变 —— RC 积分从此稳定；
 *   - 与 S_PARM 一致（±15%）时采用 S_PARM 的整数值（30 而非 29）；
 *   - 锁定只在 fps_reset（新会话）时解除。
 */
struct fps_est {
	u64	prev_ts;	/* 上一帧的 OUTPUT 缓冲时间戳（ns） */
	u64	win[OESVENCD_FPS_WIN];	/* 最近 N 个有效帧间隔（滑动窗口） */
	unsigned int wn;	/* 窗口内样本数 */
	unsigned int wpos;	/* 环形写入位置 */
	unsigned long nsamples;	/* 累计有效间隔个数（日志用） */
	u64	accum_ns;	/* 累计有效间隔（日志用） */
	int	valid;
	int	locked;		/* ★ v4.4.0：锁定后本会话帧率不再变 */
	int	warned;		/* ★ v4.4.0：帧率不一致 WARN 每会话只打一次 */
	unsigned int fps;	/* 锁定结果 */
};

struct mapent {
	u32	ctx, dir, idx, plane;
	void	*addr;
	size_t	len;
	int	owner;		/* ★ v4.2.0：正在使用本映射的 worker 线程号 */
};

/* ===================================================================
 * ★★★ v4.7.0：多会话槽（每 ctx 一个编码会话，不再关旧开新）★★★
 *
 * 【4.3.0 只用 1 个槽的理由 —— 以及为什么那个结论是误判】
 *   4.3.0 的注释断言「硬件 canvas 槽位全局唯一，多会话必然导致
 *   CAPTURE 缓冲 mmap 全失败 + 内核 Oops + 整机重启」，因而设
 *   MAX_CTX=1，靠「ctx_id 一变就关旧开新」绕开。2026-10-12 用两组
 *   独立实验推翻了这条结论：
 *
 *   ① amvenc 层（/dev/amvenc_avc）双会话实测**完全可行**（t_amvenc2/3）：
 *      · open A、open B 均成功；
 *      · 两会话 mmap 到同一物理段（in=0 / out=15728640 / mmap=20971520
 *        三项完全相同）——这一点 4.3.0 观察对了；
 *      · 但**交替编码时参考帧完全隔离**：A 恒喂灰度 60、B 恒喂灰度 180，
 *        交替 5 轮，两侧 P 帧字节量均稳定在 35 字节（静止帧残差≈0），
 *        解码后 A 码流恒为 (60-16)*255/219=51、B 码流恒为 191，
 *        即各自画面正确、互不污染；
 *      · oes_amvenc_close() 两次均成功，dmesg 无 Oops、无重启。
 *   ② 当年那段失败日志里的 mmap 是**内核 m2m 节点 /dev/oes-vencd 的
 *      vb2 映射**（oesv_mmap → oes_venc_lookup_vb 返回 NULL），与
 *      amvenc 会话数无关；该路径此后已补 ORPHAN 槽与 ctx 指针判定，
 *      且 m2m 侧用链表（dev->ctx_list）管理 ctx，不存在容量上限。
 *
 * 【关旧开新的真实代价（2026-10-12 设备日志铁证）】
 *   真两路并发时内核按 ctx 交替派发（日志里 ctx=70 / ctx=71 每秒交替
 *   十余次）。MAX_CTX=1 下每次 ctx 变化都 close+open 会话，于是：
 *     · fps_reset() 每帧清零 ⇒ 时间戳滑动窗口永远攒不满 ⇒ 帧率推导
 *       退化成 2~3 fps（日志 WARN 原文：「S_PARM=25 但时间戳推出=3」）
 *       ⇒ target_bits = bitrate / fps 被放大 **约 15 倍** ⇒ RC 判定
 *       "远未达标" ⇒ QP 一路下压 ⇒ **码率暴涨 ~10 倍**（朋友反馈主因）；
 *     · 每帧新会话首帧强制 IDR（P 帧的约 30 倍字节量）；
 *     · RC 积分（debt_bits / accum_bits）被反复清零，长期均值永远收敛不了。
 *
 * 【修法】会话槽按 ctx_id 分配并长期保留；槽满时按 last_use LRU 淘汰。
 *   同一 ctx 的连续帧因此始终命中同一个会话，上述三条代价同时消失。
 *   与 4.3.0「会话复用」的差别只在于：复用范围从"全局一个"扩到"每 ctx 一个"。
 * =================================================================== */
#define OESVENCD_MAX_CTX   3	/* 与内核 max_instances 对齐；两路并发绰绰有余 */

/* ★ v4.7.0：闲置会话回收阈值（秒），见 ctx_reap_idle() 的注释 */
#define OESVENCD_CTX_IDLE_SEC	10

/* ===================================================================
 * ★★★ v4.8.0：编码器尺寸硬上限 + 会话打开失败熔断 ★★★
 *
 * 【问题（2026-10-12 设备实测）】
 *   A311D 的 H.264 硬件编码器**不支持 1920 宽以上**的会话：
 *     1920x1088 → 成功（lavfi 纯色 1 秒产出 417 KB）
 *     2048x1152 / 2560x1440 / 3200x1800 / 3840x2160 → 全部失败
 *   具体报错：`[oes-amvenc] CONFIG_INIT 3840x2160 失败: -1`
 *   （AMVENC_AVC_IOC_CONFIG_INIT ioctl 返回 -1）。
 *   ⚠️ 这**不是 CMA 不足** —— 同时刻 CmaFree 有 486 MB 空闲，与
 *      5.0.0 预研里「4K 失败 = CMA 不足」的旧归因**不符**（该归因已作废）。
 *
 * 【不修的代价：无退避重试 → 刷屏 + 烧 CPU】
 *   mediasrv 转码 4K 目标时会持续重投帧，而每次都走到 ctx_acquire →
 *   oes_amvenc_open → CONFIG_INIT 失败。实测 2 秒内重试 **25 次以上**
 *   （日志 14:49:14~14:49:16 全是 `打开 /dev/amvenc_avc 会话失败（3840x2160）`），
 *   同时 dmesg/stderr 被 amvenc 的 `CONFIG_INIT ... 失败` 刷满。
 *   ★ 这就是「[VideoThumb] 重复重试的 CPU 泄漏」里"持续吃 CPU"的真身：
 *     4K（或任何超限/异常尺寸）失败后**既不拒绝也不退避**，纯空转。
 *
 * 【修法（两层）】
 *   ① 硬上限：width > MAX_W 或 height > MAX_H ⇒ **直接拒绝**，
 *      连 open 都不尝试，且只打一条日志（不刷屏）；
 *   ② 软熔断：其余 open 失败 ⇒ 按失败次数**指数退避**（5s → 10s → …
 *      上限 300s），退避期内同尺寸静默快速失败；换尺寸或成功即清除。
 *   两者都只影响"失败后的重试节奏"，正常尺寸/正常路径零影响。
 *
 *   上限可用环境变量覆盖（应急）：OESVENCD_ENC_MAX_W / OESVENCD_ENC_MAX_H。
 * =================================================================== */
#define OESVENCD_ENC_MAX_W	1920
#define OESVENCD_ENC_MAX_H	1088
#define OESVENCD_FAIL_BASE_SEC	5
#define OESVENCD_FAIL_MAX_SEC	300

static int g_enc_max_w = OESVENCD_ENC_MAX_W;
static int g_enc_max_h = OESVENCD_ENC_MAX_H;

/* ★ v4.8.2：RC 的 QP 区间运行时可调（默认 26/42，绝对边界 [20,51]），
 *   见文件头宏定义区注释。 */
static int g_qp_min = OESVENCD_QP_MIN;
static int g_qp_max = OESVENCD_QP_MAX;

/*
 * ★★★ v4.8.0：**全局**尺寸熔断表（跨 ctx）★★★
 *
 * 【为什么 per-ctx 熔断不够】
 *   实测：连续两次投 3840x2160，mediasrv 分别新建了 ctx=189 与 ctx=191。
 *   尺寸是否可编是**硬件常量**，与 ctx_id 无关；per-ctx 熔断因此每次都
 *   是新槽 ⇒ 每次都重新判定、重新打日志。日志量与重试次数仍线性相关。
 *   更糟的是**开放失败**（非尺寸超限）路径：换 ctx_id 就会真的再试一次
 *   open，退避形同虚设。
 * 【做法】一张小表记住"最近失败过的尺寸 + 解禁时刻"，任何 ctx 命中即快速失败。
 *   成功一次立即清除。表满时用最久过期的项覆盖（最多 4 个尺寸同时在观察）。
 *   热点尺寸远少于 4 个（1080p/720p/480p + 偶尔的超限尺寸），足够。
 * 调用方：ctx_acquire()，调用时已持有 g_lock ⇒ 无需额外加锁。
 */
#define OESVENCD_GBAD_N	4
static struct {
	int	w, h;
	time_t	until;
} g_gbad[OESVENCD_GBAD_N];

static int gbad_hit(int w, int h)
{
	time_t now = time(NULL);
	int i;

	for (i = 0; i < OESVENCD_GBAD_N; i++)
		if (g_gbad[i].w == w && g_gbad[i].h == h)
			return g_gbad[i].until && now < g_gbad[i].until;
	return 0;
}

static void gbad_mark(int w, int h, int sec)
{
	time_t now = time(NULL);
	int i, slot = -1;

	for (i = 0; i < OESVENCD_GBAD_N; i++) {
		if (g_gbad[i].w == w && g_gbad[i].h == h) {
			g_gbad[i].until = now + sec;
			return;
		}
		if (slot < 0 && (!g_gbad[i].until || g_gbad[i].until <= now))
			slot = i;
	}
	if (slot < 0)
		slot = 0;			/* 表满：覆盖第 0 项 */
	g_gbad[slot].w = w;
	g_gbad[slot].h = h;
	g_gbad[slot].until = now + sec;
}

static void gbad_clear(int w, int h)
{
	int i;

	for (i = 0; i < OESVENCD_GBAD_N; i++)
		if (g_gbad[i].w == w && g_gbad[i].h == h) {
			g_gbad[i].w = g_gbad[i].h = 0;
			g_gbad[i].until = 0;
		}
}

struct venc_ctx {
	u32	ctx_id;			/* 0 = 空槽 */
	int	used;

	/*
	 * ★ v4.8.0：内核 ctx 的**代次**（j->reserved[0]，每次内核 open 递增）。
	 *
	 *   内核把 ctx id 限制在 1..255 内轮转复用（mmap token 只给它 8 位）。
	 *   而槽位是按 ctx_id 匹配的 —— 光看 id 分不清"还是原来那个内核会话"
	 *   还是"这个 id 已经被新会话捡走了"。若不作区分，本槽缓存的
	 *   enc（厂商编码会话）与 g.maps（映射到 vb2 缓冲的地址）会继续被用在
	 *   新内核会话上 ⇒ 读写的是已释放的缓冲 ⇒ 编码器拿到全零输入 ⇒
	 *   产物只剩几十 KB 的空壳 mp4。实测：连续两次两路并发，第二次必坏一路
	 *   （38 KB vs 正常 2.5 MB）。
	 *
	 *   0 = 未知（旧内核不填该字段）⇒ 沿用缓存，保持与旧模块的兼容。
	 */
	u32	gen;

	struct oes_amvenc *enc;		/* 本 ctx 的编码会话（H.264） */
	struct oes_w4enc *w4;		/* 本 ctx 的 HEVC 会话 */
	int	hevc;			/* 1 = 走 Wave420L HEVC 后端 */

	/* 会话参数（变化时需要重开会话）*/
	int	enc_w, enc_h, enc_fmt;

	/* per-ctx 码率控制 */
	int	cur_qp;
	int	cur_gop;
	int	target_bits_dummy;

	long long target_bits;
	long long accum_bits;
	long long debt_bits;
	unsigned long rc_frames;
	int	qp_sat_frames;		/* ★ v4.9.0：QP 贴住上/下限的累计帧数
					 *   （满 300 帧打一条"目标码率不可达"明示） */

	/* ★ v4.9.0：会话预热标志。
	 *
	 *   实测（2026-10-14，640x360 / 1080p / 720p 逐项）：**画布几何变化后的
	 *   第一帧编码，硬件读到的仍是「上一次的画布内容」**，第 2 帧起才正确。
	 *   指纹：同一命令连跑 8 次，只第 1 次出坏帧（出片 397 389 B / 解码首帧
	 *   Y 均值 144.63），第 2~8 次全部正常（399 615 B / 125.39，与源首帧
	 *   125.07 吻合）。★ 该现象与输入格式**无关** —— native nv12 路同样中招，
	 *   故它不是 yuv420p 转换引入的，而是硬件 video-LUT/canvas 槽映射需要
	 *   一次编码才会生效。
	 *
	 *   危害：每段转码的第一个 GOP 的 IDR 是错的 ⇒ 起播即花屏/错帧，
	 *   短视频尤其明显。
	 *
	 *   修法：新会话的**第一帧多编一次并把结果丢掉**（预热），只交付第二次的
	 *   输出。代价 = 每会话 1 帧编码（约 20ms），可忽略。 */
	int	warmup;

	/* per-ctx 帧率推导 */
	struct fps_est fs;
	int	fs_logged;
	unsigned int cur_fps;

	unsigned long last_use;		/* ★ LRU：最近一次被使用的心跳计数 */
	time_t	last_active;		/* ★ v4.7.0：最近一次被使用的墙钟（秒） */

	/*
	 * ★ v4.8.0：会话打不开的尺寸 ⇒ 熔断，杜绝无退避重试（详见
	 *   OESVENCD_ENC_MAX_W 上方的大段注释）。
	 *   bad_w/bad_h = 0 表示无熔断记录。
	 */
	int	bad_w, bad_h;
	time_t	bad_until;		/* 熔断截止时刻 */
	int	bad_fails;		/* 连续失败次数（退避递增用） */

	/*
	 * ★★★ v4.9.1：HEVC 让路租约 ★★★
	 *   Wave420L 全局只有一个编码核，任何时候只允许 1 个 w4 会话存在。
	 *   新任务（如切清晰度后起的新转码进程）来时要立刻拿到编码器，
	 *   旧会话必须让出；但被让出的一方不能马上抢回来，否则两路会
	 *   无限互踢。这里记录「被让路后禁止回抢的截止时刻」。
	 */
	time_t	kick_until;

	/*
	 * ★ v4.2.0：本 ctx 的输出暂存与 UV 拼接缓冲。
	 *   原来是 g.out / g.stage 全局单例，多 worker 并行时会互相覆盖。
	 *   按 ctx 独立后，同一 ctx 的帧天然串行（内核同一 ctx 不会并发派发），
	 *   即使不同 worker 接手也安全。
	 */
	unsigned char *buf;
	size_t	buf_cap;
	unsigned char *stage;
	size_t	stage_cap;
};

struct daemon {
	int	cfd;			/* /dev/oes-vencd */
	FILE	*log;

	/* ★ v4.1.0：取代原全局单例 g.enc / g.enc_ctx / g.cur_qp ... */
	struct venc_ctx ctx[OESVENCD_MAX_CTX];
	unsigned long use_tick;		/* 递增心跳，供 LRU 用 */

	struct mapent maps[MAP_MAX];
	int	nmaps;

	/*
	 * ★ v4.2.0：g.out/g.stage 从"全局单例"降为 per-ctx 私有
	 *   （见 struct venc_ctx 的 buf/stage）。process_job 全程持 g_lock，
	 *   ctx 数组 / 映射表 / 日志均受同一把锁保护。
	 */
	volatile int running;
	int	verbose;
	unsigned long njobs, nfail;
};

static struct daemon g;

static void dlog(const char *fmt, ...)
{
	va_list ap;
	char ts[32];
	time_t t = time(NULL);
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", &tm);

	/* ★ v4.2.0：多 worker 线程并发写同一 FILE，必须串行化，
	 *   否则会出现半行交错。声明成 static 避免每次调用重取锁。 */
	static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

	pthread_mutex_lock(&log_lock);
	fprintf(g.log, "[%s] ", ts);
	va_start(ap, fmt);
	vfprintf(g.log, fmt, ap);
	va_end(ap);
	fprintf(g.log, "\n");
	fflush(g.log);
	pthread_mutex_unlock(&log_lock);
}

static void on_signal(int sig)
{
	(void)sig;
	g.running = 0;
}

/*
 * ★★★ v4.8.0：致命信号处理器（异常退出路径收尾）★★★
 *
 * 【问题】厂商编码器路径（oes_amvenc_* 里的 ioctl/mmap）出现不可恢复错误时，
 *   进程可能直接死于 SIGSEGV / SIGBUS / SIGABRT / SIGFPE / SIGILL。
 *   此时：
 *     ① 没有任何日志 —— systemd 只看到 "signal 11 (SEGV)"，无从定位；
 *     ② 控制 fd 没有显式关闭（虽然进程退出时内核会兜底关闭），
 *        但 daemon 侧 ctx 槽位状态、内核 m2m 侧的 "daemon_open" 状态
 *        与硬件 canvas 登记**都靠"fd 关闭"这一事件来清理**；
 *        显式关一次可让内核立刻走回收路径，而不是等进程回收的时机。
 * 【做法】只做三件异步信号安全的事：
 *     ① write(2) 直接写一行到日志 fd（不用 fprintf —— 非信号安全）；
 *     ② close(g.cfd)（close 是异步信号安全的）；
 *     ③ _exit(128+sig)（不跑 atexit / stdio flush，避免二次崩溃）。
 *   ⚠ 绝不在处理器里调用 oes_amvenc_close()/dlog()/free()：
 *     崩溃很可能就发生在这些函数内部，重入会 100% 二次崩溃。
 *   ⚠ 用 SA_RESETHAND：处理器自身若再崩，直接走默认动作，不死循环。
 */
static void on_fatal(int sig)
{
	/* 只用 write()：它是 POSIX 明确列为异步信号安全的少数函数之一。
	 * 刻意不用 fprintf/snprintf/time/malloc —— 崩溃现场重入这些函数
	 * 极可能二次崩溃，反而丢掉唯一的一条线索。 */
	static const char *const pre =
		"★ oes-vencd 致命信号 ";
	static const char *const post =
		" ⇒ 立即收尾（关闭控制 fd，内核将回收 ctx）\n";
	const char *name;

	switch (sig) {
	case SIGSEGV:
		name = "SIGSEGV(11)：多为厂商编码器驱动的空指针/越界访问\n";
		break;
	case SIGBUS:
		name = "SIGBUS(7)：多为 mmap 映射失效或未对齐访问\n";
		break;
	case SIGABRT:
		name = "SIGABRT(6)：断言失败或被 abort()\n";
		break;
	case SIGFPE:
		name = "SIGFPE(8)：算术异常（除零/溢出）\n";
		break;
	case SIGILL:
		name = "SIGILL(4)：非法指令（工具链/SIMD 不匹配）\n";
		break;
	default:
		name = "未知致命信号\n";
		break;
	}

	if (g.log) {
		int fd = fileno(g.log);

		if (fd >= 0) {
			(void)!write(fd, pre, strlen(pre));
			(void)!write(fd, name, strlen(name));
			(void)!write(fd, post, strlen(post));
		}
	}
	if (g.cfd >= 0)
		close(g.cfd);
	_exit(128 + (sig & 0x7f));
}

/* ------------------------------------------------------------------ */
static int process_job(struct oesvenc_job *j, int devfd, int tid);

/* ------------------------------------------------------------------ */
static void maps_clear(void)
{
	int i;

	for (i = 0; i < g.nmaps; i++) {
		if (g.maps[i].addr && g.maps[i].addr != MAP_FAILED)
			munmap(g.maps[i].addr, g.maps[i].len);
		g.maps[i].addr = NULL;
	}
	g.nmaps = 0;
}

/*
 * ★ v4.2.0：映射表按 ctx 划分归属，worker 只动自己 ctx 的条目。
 *   - 同 (ctx,dir,idx,plane) 复用同一映射，并把 owner 标成当前线程；
 *   - owner 为空（0 或已退出）的条目可被任意线程接管；
 *   - owner 属于别的活跃线程时，说明同一 ctx 被两个 worker 同时处理
 *     （正常情况不会发生：内核同一 ctx 的 buffer 不会重复派发），
 *     此时仍然复用 —— 因为 mmap 是只读同一段物理内存，多读不会出错。
 */
static void *map_get(u32 ctx, u32 dir, u32 idx, u32 plane, size_t len, int tid)
{
	unsigned long token = OESVENCD_MMAP_TOKEN(ctx, dir, idx, plane);
	size_t mlen = (len + 4095) & ~(size_t)4095;
	int i;
	void *p;

	for (i = 0; i < g.nmaps; i++) {
		if (g.maps[i].ctx == ctx && g.maps[i].dir == dir &&
		    g.maps[i].idx == idx && g.maps[i].plane == plane) {
			g.maps[i].owner = tid;
			return g.maps[i].addr;
		}
	}
	if (g.nmaps >= MAP_MAX) {
		/* ★ v4.7.0：映射表溢出必须留痕 —— 否则只表现为"莫名丢帧"，
		 *   2026-10-12 就是靠这条日志才定位到 MAP_MAX 太小。 */
		dlog("★ 映射表已满(%d)，ctx=%u dir=%u idx=%u plane=%u 无法映射",
		     MAP_MAX, ctx, dir, idx, plane);
		return NULL;
	}
	if (mlen == 0)
		return NULL;

	p = mmap(NULL, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, g.cfd,
		 (off_t)token << 12);
	if (p == MAP_FAILED) {
		dlog("mmap 失败 ctx=%u dir=%u idx=%u plane=%u len=%zu: %s",
		     ctx, dir, idx, plane, mlen, strerror(errno));
		return NULL;
	}
	g.maps[g.nmaps].ctx = ctx;
	g.maps[g.nmaps].dir = dir;
	g.maps[g.nmaps].idx = idx;
	g.maps[g.nmaps].plane = plane;
	g.maps[g.nmaps].addr = p;
	g.maps[g.nmaps].len = mlen;
	g.maps[g.nmaps].owner = tid;
	g.nmaps++;
	if (g.verbose)
		dlog("mmap ctx=%u dir=%u idx=%u plane=%u len=%zu -> %p",
		     ctx, dir, idx, plane, mlen, p);
	return p;
}

/* ★ v4.1.0：只清掉某个 ctx 的映射（别的 ctx 的映射必须保留，否则会反复
 *   mmap/munmap 抖动）。用"就地压缩"数组的方式删除匹配项。 */
static void maps_clear_ctx(u32 ctx)
{
	int i = 0;

	while (i < g.nmaps) {
		if (g.maps[i].ctx == ctx) {
			if (g.maps[i].addr && g.maps[i].addr != MAP_FAILED)
				munmap(g.maps[i].addr, g.maps[i].len);
			/* 用末尾元素填补空位 */
			g.maps[i] = g.maps[g.nmaps - 1];
			g.nmaps--;
		} else {
			i++;
		}
	}
}

/* ------------------------------------------------------------------ */
/*
 * ★★★ v4.9.0（2026-10-14）：平面 YUV420 → NV12 交错转换 ★★★
 *
 *   第三方 v4.8.2 实测缺陷④原话：「编码器输入 yuv420p 会花屏，码率约 103 Mbps
 *   （目标 2 Mbps），QP 恒顶 42」。
 *
 *   根因：amvenc 硬件**只认交错布局**（NV12/NV21，UV 紧跟 Y 之后）。上层按
 *   平面 YUV420（YU12，U 平面 + V 平面）送进来时，硬件把「U 平面行」当成
 *   「UV 交错行」逐行读 ⇒ 色度全错 ⇒ 花屏；色度错还会让码率控制失去意义
 *   （残差暴涨 ⇒ 码率 103 Mbps、QP 顶到上限）。
 *
 *   ⚠️ 走不通的两条路（都已实测证伪，别再试）：
 *     ① 内核模块不广告 YUV420，指望 ffmpeg 自动插 swscale ——
 *        ffmpeg 的 h264_v4l2m2m 不做格式转换，它要求 S_FMT 回读的 fourcc
 *        与请求值一致，不一致直接 AVERROR(EINVAL)：
 *          [vost#0:0/h264_v4l2m2m] Could not open encoder before EOF
 *          Task finished with error code: -22 (Invalid argument)
 *        实测 `-vf format=yuv420p` 与「不给 -vf」（lavfi 默认 yuv420p）
 *        双双 0 字节 ⇒ 把"静默花屏"升级成"整链失败"，更糟。
 *     ② 直接拒收 —— 同样是让上层整链失败。
 *
 *   ✅ 唯一正确修法：**在用户态守护进程里做布局转换**。驱动照常收平面格式
 *      （协商成功、ffmpeg 不报错），这里把 (U 平面, V 平面) 交错成 NV12 的
 *      UV 平面，再以 AMVENC_FMT_NV12 喂硬件 ⇒ 上游零改动、画面正确。
 *
 *   成本：1080p 每帧 w/2 × h/2 次双字节写 ≈ 0.3 ms/帧（NEON 友好，实测
 *   1080p 编码整体吞吐无明显变化）。
 *
 *   `planar_to_nv12()`：把两路平面色度交错进 stage（UV 行距 = uvs_out）。
 *   返回 0 成功 / -1 内存不足。
 */
static int stage_ensure(struct venc_ctx *c, size_t need)
{
	if (need <= c->stage_cap)
		return 0;
	free(c->stage);
	c->stage = malloc(need);
	if (!c->stage) {
		c->stage_cap = 0;
		return -1;
	}
	c->stage_cap = need;
	return 0;
}

static int planar_to_nv12(struct venc_ctx *c, const unsigned char *u,
			  const unsigned char *v, int cstride, int cwidth,
			  int crows, int uvs_out)
{
	size_t need = (size_t)uvs_out * crows;
	int row, col;

	if (stage_ensure(c, need))
		return -1;
	for (row = 0; row < crows; row++) {
		const unsigned char *us = u + (size_t)row * cstride;
		const unsigned char *vs = v + (size_t)row * cstride;
		unsigned char *d = c->stage + (size_t)row * uvs_out;

		for (col = 0; col < cwidth; col++) {
			d[2 * col]     = us[col];
			d[2 * col + 1] = vs[col];
		}
		/* 行尾对齐填充区清零，避免把上一次的残留当色度送进编码器 */
		if (uvs_out > 2 * cwidth)
			memset(d + 2 * cwidth, 128,
			       (size_t)uvs_out - 2 * cwidth);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
static int amv_fmt(u32 fourcc)
{
	switch (fourcc) {
	case V4L2_PIX_FMT_NV12:
	case V4L2_PIX_FMT_NV12M:
		return AMVENC_FMT_NV12;
	case V4L2_PIX_FMT_NV21:
	case V4L2_PIX_FMT_NV21M:
		return AMVENC_FMT_NV21;
	case V4L2_PIX_FMT_YUV420:
	case V4L2_PIX_FMT_YUV420M:
		return AMVENC_FMT_YUV420;
	default:
		return -1;
	}
}

static int compute_idr(const struct oesvenc_job *j)
{
	int gop = (int)j->gop;

	if (j->force_idr)
		return 1;

	/*
	 * ⛔⛔ 语义更正（2026-10-10）——原 BUG：
	 *   旧代码写 `if (j->gop <= 1) return 1;`，而 mediasrv 从不设置 GOP
	 *   （V4L2_CID_MPEG_VIDEO_GOP_SIZE 保持默认 0），于是 gop==0 恒定落进
	 *   "<=1" 分支 ⇒ **每一帧都编码成 IDR（全 I 帧）**。
	 *   实测 4K HDR → 1080p @15Mbps 目标：输出 750/750 全关键帧、
	 *   单帧 ~925KB、容器码率 345Mbps（超目标 23 倍），且帧内全量搜索
	 *   让编码器吞吐显著下降。
	 *   正确语义：gop<=0 表示"未配置" ⇒ 采用默认 IDR 间隔。
	 */
	if (gop <= 0)
		gop = OESVENCD_DEF_GOP;
	if (gop <= 1)
		return 1;		/* 显式要求全 I 帧 */
	return (j->seq % gop) == 0;
}

/* ------------------------------------------------------------------ */
/* 播放帧率推导                                                        */
/* ------------------------------------------------------------------ */
/*
 * ★★★ 为什么要推导帧率（2026-10-10 破案）
 *   每帧比特预算 = bitrate / fps。内核原来恒下发 30，而片源是 50fps，
 *   ⇒ 预算被放大 67%（15Mbps 时 500000 bits/帧 vs 真实 300000），
 *   ⇒ 实际产出 553955 bits/帧与虚高预算只差 11%，恰好落进 RC 的
 *      ±12.5% 死区 ⇒ 控制器认为"达标"停在 qp=26 不再下压，
 *      最终输出 27.7Mbps（目标 15Mbps）。
 *
 *   三个来源按可信度排序：
 *     ① j->fps_from_parm —— 应用用 VIDIOC_S_PARM 明确告知，直接采用
 *     ② OUTPUT 缓冲时间戳的相邻间隔 —— ffmpeg 的 v4l2 m2m 后端会用
 *           tv_sec  = frame->pts / AV_TIME_BASE
 *           tv_usec = frame->pts % AV_TIME_BASE
 *        填充 struct v4l2_buffer.timestamp，内核把它转成纳秒存进
 *        vb2_buffer.timestamp 再带过来，所以差值就是真实帧间隔。
 *        这是最可靠的来源，与上层有没有调 S_PARM 无关。
 *     ③ OESVENCD_DEF_FPS —— 都没有时兜底
 */
static void fps_reset(struct venc_ctx *c)
{
	memset(&c->fs, 0, sizeof(c->fs));
	c->fs_logged = 0;
	c->cur_fps = 0;
}
/* ★ v4.2.0：按最高水位扩容 ctx 的私有输出缓冲。
 *   调用方必须已持有 g_lock（ctx 结构与缓冲都是共享的）。 */
static void buffer_cap(struct venc_ctx *c, size_t inc)
{
	if (inc > c->buf_cap) {
		free(c->buf);
		c->buf = malloc(inc);
		if (!c->buf) {
			c->buf_cap = 0;
			return;
		}
		c->buf_cap = inc;
	}
}

static void fps_observe(struct venc_ctx *c, const struct oesvenc_job *j)
{
	u64 ts = j->src_ts_ns;

	if (!ts) {
		c->fs.prev_ts = 0;	/* 时间戳流断了就重新起头，别跨断点做差 */
		return;
	}
	if (c->fs.prev_ts && ts > c->fs.prev_ts) {
		u64 dt = ts - c->fs.prev_ts;

		if (dt >= OESVENCD_NS_MIN && dt <= OESVENCD_NS_MAX) {
			/* ★ v4.4.0：推入滑动窗口（环形），替代只增不减的累计 */
			c->fs.win[c->fs.wpos] = dt;
			c->fs.wpos = (c->fs.wpos + 1) % OESVENCD_FPS_WIN;
			if (c->fs.wn < OESVENCD_FPS_WIN)
				c->fs.wn++;
			c->fs.accum_ns += dt;
			c->fs.nsamples++;
			c->fs.valid = 1;
		}
	}
	c->fs.prev_ts = ts;
}

/*
 * ★ 优先级为什么是「时间戳 > S_PARM」（2026-10-10 反直觉决策）
 *   直觉上 S_PARM 是应用明确告知的，应当优先。但 dev->c_fps 是**设备级**缓存：
 *   会话 A 设了 50fps、会话 B 完全不调 S_PARM 时，B 会沿用 A 的 50 却带着
 *   fps_from_parm=1（凭据缺失），一路错到底。
 *   时间戳是**每帧随缓冲下发**的，天然属于当前会话，不可能串台。
 *   实测两者一致（ffmpeg/mediasrv 都给 50），所以正常情况行为完全相同，
 *   只有在"串台"这种异常下才由时间戳纠正 —— 这也是下面那句 WARN 的意义。
 */
static unsigned int fps_current(struct venc_ctx *c, const struct oesvenc_job *j)
{
	unsigned int derived = 0;

	/* ★ v4.4.0：已锁定的会话直接返回锁定值，彻底消除逐帧漂移 */
	if (c->fs.locked)
		return c->fs.fps;

	if (c->fs.valid && c->fs.wn >= OESVENCD_FPS_MIN_SAMPLES) {
		/*
		 * ★ v4.4.0：滑动窗口**中位数**替代全程累计平均。
		 *   毛刺（会话切换空档、首帧延迟）最多污染窗口内 1 个样本，
		 *   中位数不受影响；累计平均则被开头的大间隔永久拖低。
		 */
		u64 tmp[OESVENCD_FPS_WIN];
		u64 med_ns;
		unsigned int n = c->fs.wn, a, b;

		memcpy(tmp, c->fs.win, n * sizeof(tmp[0]));
		for (a = 1; a < n; a++) {
			u64 k = tmp[a];
			for (b = a; b > 0 && tmp[b - 1] > k; b--)
				tmp[b] = tmp[b - 1];
			tmp[b] = k;
		}
		/* 偶数个样本取中间两个的平均 */
		med_ns = (n % 2) ? tmp[n / 2]
				 : (tmp[n / 2 - 1] + tmp[n / 2]) / 2;
		derived = (unsigned int)((1000000000ULL + med_ns / 2) / med_ns);
		if (derived < 1)
			derived = 1;
		if (derived > 240)
			derived = 240;
	}

	if (derived) {
		unsigned int pick = derived;

		if (j->fps_from_parm && j->fps >= 1 && j->fps <= 240) {
			if (derived * 100 >= j->fps * 85 &&
			    derived * 100 <= j->fps * 115) {
				/* 一致时采用 S_PARM 的整数值（30 而非 29），
				 * target_bits 更整齐 */
				pick = j->fps;
			} else if (!c->fs.warned) {
				c->fs.warned = 1;	/* ★ 每会话只告警一次 */
				dlog("WARN ctx=%u 帧率不一致：S_PARM=%u 但时间戳推出=%u，"
				     "采用时间戳（S_PARM 可能是上一会话残留）",
				     j->ctx_id, j->fps, derived);
			}
		}

		/* ★ v4.4.0：窗口攒满即锁定 —— RC 积分从此稳定 */
		if (c->fs.wn >= OESVENCD_FPS_WIN) {
			c->fs.locked = 1;
			c->fs.fps = pick;
			dlog("ctx=%u 帧率锁定 %u fps（滑动窗口 %u 样本中位数，"
			     "推导 %u）", j->ctx_id, pick, c->fs.wn, derived);
		}
		return pick;
	}
	if (j->fps_from_parm && j->fps >= 1 && j->fps <= 240)
		return j->fps;
	return OESVENCD_DEF_FPS;
}

/* ★ v4.4.0：锁定前每帧重算（会话中途改码率也能跟上）；
 *   锁定后 fps_current 返回恒定值，target_bits 只随 j->bitrate 变。 */
static void update_target_bits(struct venc_ctx *c, const struct oesvenc_job *j)
{
	unsigned int fps = fps_current(c, j);

	/* 时间戳刚够 2 个样本就把推导结果打出来 —— 否则"S_PARM 先命中"会把
	 * 推导路径遮住，将来遇到不调 S_PARM 的应用退化到 30fps 也无从察觉 */
	if (c->fs.valid && c->fs.nsamples >= OESVENCD_FPS_MIN_SAMPLES &&
	    !c->fs_logged) {
		c->fs_logged = 1;
		dlog("ctx=%u 时间戳推导就绪：%u fps（样本 %lu，累计间隔 %llu ns）"
		     "；S_PARM 下发值 = %u%s",
		     j->ctx_id, fps, c->fs.nsamples,
		     (unsigned long long)c->fs.accum_ns, j->fps,
		     fps == j->fps ? "，两者一致" : "，★ 不一致，采用时间戳");
	}
	if (fps != c->cur_fps) {
		c->cur_fps = fps;
		dlog("ctx=%u 播放帧率 = %u fps（%s）", j->ctx_id, fps,
		     c->fs.valid ? "时间戳推导" : (j->fps_from_parm ? "S_PARM 下发"
							          : "默认值"));
	}
	c->target_bits = j->bitrate ?
			((long long)j->bitrate / (long long)fps) : 0;
}

/* 关闭单个 ctx 的会话并清空状态（不释放槽位，供复用）。
 * ★ v4.2.0：调用方必须持有 g_lock。 */
static void ctx_close_enc(struct venc_ctx *c)
{
	if (c->enc) {
		oes_amvenc_close(c->enc);
		c->enc = NULL;
	}
	if (c->w4) {
		oes_w4enc_close(c->w4);
		c->w4 = NULL;
	}
	c->hevc = 0;
	c->enc_w = c->enc_h = c->enc_fmt = 0;
}

/*
 * ★★★ v4.9.1：HEVC 全局单会话让路 ★★★
 *
 * 【为什么必须这样做】
 *   A311D 官方 datasheet 写得很清楚：解码支持多路（4K60 + 1080p60 同时），
 *   但**编码只有一个独立编码器**（H.265 最高 1080p60）。vpuapi 又是进程级
 *   单例，所以多个 ctx 各持一个 w4 会话时，它们会互相踩硬件状态 ——
 *   实测表现为下个会话 VPU_EncGetInitialInfo 返回 0x10、码流错乱，
 *   极端情况把 CMA 吃光导致整机挂死。
 *
 * 【做法】
 *   任何一个 ctx 要建 HEVC 会话时，先把**其他所有 ctx** 的 w4 关掉
 *   （只做 EncClose，绝不 DeInit —— DeInit 会 close 设备节点，直接挂机）。
 *   被关的一方记一个租约（kick_until），租约期内不许回抢，避免互踢。
 *
 * 【对用户意味着什么】
 *   一个人看片切 1080p/720p：新任务立刻拿到编码器，正常。
 *   两个人同时看且都要转码：只有抢到的那路能硬编，另一路在租约内快速
 *   失败（影视会提示该路播放异常）—— 这是单编码核的物理上限，无解。
 */
static void hevc_close_others(int self_idx)
{
	int i;

	for (i = 0; i < OESVENCD_MAX_CTX; i++) {
		if (i == self_idx || !g.ctx[i].used || !g.ctx[i].w4)
			continue;
		dlog("HEVC 让路：ctx=%u 交还编码器（%dx%d）",
		     g.ctx[i].ctx_id, g.ctx[i].enc_w, g.ctx[i].enc_h);
		oes_w4enc_close(g.ctx[i].w4);
		g.ctx[i].w4 = NULL;
		g.ctx[i].hevc = 0;
		g.ctx[i].enc_w = g.ctx[i].enc_h = g.ctx[i].enc_fmt = 0;
		g.ctx[i].kick_until = time(NULL) + OESVENCD_HEVC_LEASE_SEC;
	}
}

/* 释放 ctx 的私缓冲（仅在 ctx 被清理/进程退出时调用） */
static void ctx_free_bufs(struct venc_ctx *c)
{
	free(c->buf);
	c->buf = NULL;
	c->buf_cap = 0;
	free(c->stage);
	c->stage = NULL;
	c->stage_cap = 0;
}

/*
 * ★ v4.7.0：闲置会话回收。
 *
 * 【为什么需要】
 *   硬件 video-lut / canvas 登记表是**全局唯一**的（oes_amvenc.c 实测
 *   「两会话 canvas 槽位 228~236 完全重叠」），每建一个新会话都会覆盖它；
 *   同时挂着的编码会话越多，编码器读到错误画布的概率越大，同时每个
 *   会话还要占掉约 45 项映射表项。而转码任务结束时内核**不会通知**
 *   daemon，槽位与编码会话会一直挂着 —— 实测一次 60 秒转码结束后，
 *   其 ctx 会话在 3 分钟后的下一批任务里依然存在，于是同时出现 3 个会话。
 *
 * 【做法】按墙钟回收：超过 IDLE 秒没被使用的槽，关掉它的编码会话并
 *   释放其 m2m 映射，**但保留槽位、RC 积分与帧率锁定状态**。
 *   该 ctx 若再来帧，按需重开会话（只有首帧会重新 IDR）。
 *
 * 【为什么阈值取 10 秒】两路并发时每一路都在持续出帧（帧间隔数十毫秒），
 *   10 秒冗余足够大，不会误伤；而一路转码结束后 10 秒内即可释放硬件实例。
 *   ⚠️ 曾用 3 秒：实测三路任务受 mediasrv 调度影响，某一路可能数秒不出帧，
 *      3 秒会把仍在进行的会话误关（虽未造成丢帧，但白付一次重开 + 首帧 IDR）。
 *
 * 【调用时机】ctx_acquire() 开头、查找槽位之前，并显式跳过当前 ctx ——
 *   既不误关自己，也让随后的 LRU 能优先选中"已回收会话"的空壳槽。
 *
 * 调用方必须持有 g_lock。
 */
static void ctx_reap_idle(u32 skip_ctx_id)
{
	time_t now = time(NULL);
	int i;

	for (i = 0; i < OESVENCD_MAX_CTX; i++) {
		struct venc_ctx *c = &g.ctx[i];

		if (!c->used || !c->enc)
			continue;
		if (skip_ctx_id && c->ctx_id == skip_ctx_id)
			continue;		/* 正在处理的这一路绝不回收 */
		if (c->last_active == 0) {
			c->last_active = now;
			continue;
		}
		if (now - c->last_active < OESVENCD_CTX_IDLE_SEC)
			continue;
		dlog("ctx=%u 闲置 %ld 秒 ⇒ 关闭编码会话并释放映射"
		     "（槽位 %d/%d 与 RC 状态保留，再来帧时重开）",
		     c->ctx_id, (long)(now - c->last_active),
		     i + 1, OESVENCD_MAX_CTX);
		maps_clear_ctx(c->ctx_id);
		ctx_close_enc(c);
	}
}

/*
 * ★ v4.7.0：取/建**本 ctx 专属**编码会话 —— 多槽 + LRU 淘汰。
 *
 *   查找顺序：
 *     ① 遍历 g.ctx[]，命中 ctx_id 相同的槽 ⇒ 直接复用
 *        （只有尺寸/格式变化时才关旧开新）；
 *     ② 未命中 ⇒ 取空槽；无空槽则按 last_use 做 LRU 淘汰，
 *        把最久未用的会话收掉，槽位让给新 ctx；
 *     ③ 新槽初始化：清 RC 积分 / 帧率推导 / 私有缓冲，再建会话。
 *
 *   ⚠️ 绝不因为「ctx_id 变了」就无条件关掉别的 ctx 的会话 ——
 *      那正是 4.0.0~4.6.0 两路并发码率暴涨 10 倍的根因
 *      （机制详见文件上方 OESVENCD_MAX_CTX 的注释）。
 *
 *   调用方必须持有 g_lock。
 */
static struct venc_ctx *ctx_acquire(const struct oesvenc_job *j, int *fmt_out)
{
	int fmt = amv_fmt(j->in_fourcc);
	struct venc_ctx *c = NULL;
	int i, need_new;
	/* ★ HEVC 后端（Wave420L）用 c->w4，H.264 用 c->enc —— 所有"会话是否在"
	 *   的判定都必须按后端区分，否则 HEVC 侧每帧都被当成"会话缺失"重建。 */
	int is_hevc = (j->out_fourcc == V4L2_PIX_FMT_HEVC);

	if (fmt < 0) {
		dlog("不支持的输入格式 %08x", j->in_fourcc);
		return NULL;
	}
	*fmt_out = fmt;

	/* ★★★ v4.9.1 全局 HEVC 熔断：失败过一次就不再碰硬件（详见变量注释） */
	if (is_hevc && g_hevc_off_until && time(NULL) < g_hevc_off_until) {
		return NULL;
	}

	/*
	 * ★ v4.7.0：先回收闲置会话（显式跳过本 ctx），再进入槽位分配。
	 *   放在这里而不是每帧都做，可把误关风险降到最低：只有某一路确实
	 *   超过 IDLE 秒没有任何帧，才会被回收。
	 */
	ctx_reap_idle(j->ctx_id);

	/* ① 命中已有槽：同一 ctx 的连续帧必须落回同一个会话 */
	for (i = 0; i < OESVENCD_MAX_CTX; i++) {
		if (g.ctx[i].used && g.ctx[i].ctx_id == j->ctx_id) {
			c = &g.ctx[i];
			break;
		}
	}

	/*
	 * ★★★ v4.8.0：代次校验 —— ctx_id 相同不代表还是同一个内核会话 ★★★
	 *
	 *   内核把 ctx id 限制在 1..255 内轮转复用（mmap token 只给它 8 位），
	 *   所以"1 号"会不断被新的内核会话捡走。本槽缓存的 enc 会话与
	 *   g.maps 里的映射地址都属于**上一个**内核会话：映射指向的 vb2 缓冲
	 *   在内核 ctx 关闭时已被回收，继续用就是读写废内存 ⇒ 编码器读到全零
	 *   ⇒ 产物只剩空壳（实测 38 KB vs 正常 2.5 MB）。
	 *
	 *   判据：j->reserved[0] 是内核给该 ctx 分配的代次（每次 open 递增），
	 *   与本槽记录的不一致即说明换了会话 ⇒ 槽内一切作废，当空槽重建。
	 *   ⚠️ 这一步必须放在"命中"之后、"取空槽"之前：清空后 c=NULL，
	 *      随后的空槽分配会复用这个刚腾出来的槽（used=0）。
	 *   ⚠️ j->reserved[0] == 0 表示旧内核没填 ⇒ 沿用缓存（旧内核的 id
	 *      单调递增、从不复用，本来就不会撞）。
	 */
	if (c && j->reserved[0] && c->gen != j->reserved[0]) {
		dlog("ctx=%u 已被内核重新分配（代次 %u → %u）⇒ 作废旧会话与映射",
		     j->ctx_id, c->gen, j->reserved[0]);
		maps_clear_ctx(c->ctx_id);
		ctx_close_enc(c);
		ctx_free_bufs(c);
		c->used = 0;
		c->ctx_id = 0;
		c->gen = 0;
		c = NULL;
	}

	/* ② 未命中：取空槽，取不到则 LRU 淘汰最久未用者 */
	if (!c) {
		for (i = 0; i < OESVENCD_MAX_CTX; i++) {
			if (!g.ctx[i].used) {
				c = &g.ctx[i];
				break;
			}
		}
		if (!c) {
			unsigned long oldest = ~0UL;
			int victim = -1;

			/*
			 * ★ v4.7.0：优先淘汰"已被 ctx_reap_idle 回收过会话"
			 *   （enc == NULL）的槽 —— 它们只剩槽位空壳，丢掉代价
			 *   最小；都没有时才按 last_use 找最久未用的。
			 */
			for (i = 0; i < OESVENCD_MAX_CTX; i++) {
				if (g.ctx[i].enc != NULL)
					continue;
				if (g.ctx[i].last_use < oldest) {
					oldest = g.ctx[i].last_use;
					victim = i;
				}
			}
			if (victim < 0) {
				oldest = ~0UL;
				for (i = 0; i < OESVENCD_MAX_CTX; i++) {
					if (g.ctx[i].last_use < oldest) {
						oldest = g.ctx[i].last_use;
						victim = i;
					}
				}
			}
			c = &g.ctx[victim];
			dlog("★ 会话槽已满(%d)，LRU 淘汰 ctx=%u（空闲 %lu 跳）"
			     "以接纳 ctx=%u", OESVENCD_MAX_CTX, c->ctx_id,
			     g.use_tick - c->last_use, j->ctx_id);
			maps_clear_ctx(c->ctx_id);
			ctx_close_enc(c);
			ctx_free_bufs(c);
			c->used = 0;
			c->ctx_id = 0;
			c->gen = 0;
		}

		/* 新槽初始化 */
		c->used = 1;
		c->ctx_id = j->ctx_id;
		c->gen = j->reserved[0];	/* ★ v4.8.0：记下内核代次 */
		c->enc = NULL;
		c->enc_w = c->enc_h = c->enc_fmt = 0;
		c->cur_qp = 26;
		c->cur_gop = (int)j->gop;
		c->accum_bits = 0;
		c->debt_bits = 0;
		c->rc_frames = 0;
		c->target_bits = 0;
		c->buf = NULL;
		c->buf_cap = 0;
		c->stage = NULL;
		c->stage_cap = 0;
		c->bad_w = c->bad_h = 0;
		c->bad_until = 0;
		c->bad_fails = 0;
		c->last_use = 0;
		fps_reset(c);
		dlog("★ 新建编码上下文 ctx=%u（槽位 %d/%d）",
		     j->ctx_id, (int)(c - g.ctx) + 1, OESVENCD_MAX_CTX);
	}

	c->last_use = ++g.use_tick;
	c->last_active = time(NULL);

	/* ③ 同槽但会话缺失 / 尺寸 / 格式变了 ⇒ 重开会话 */
	need_new = (is_hevc ? (c->w4 == NULL) : (c->enc == NULL)) ||
		   (c->hevc != is_hevc) ||
		   (c->enc_w != (int)j->width) || (c->enc_h != (int)j->height) ||
		   (c->enc_fmt != (int)j->in_fourcc);

	if (!need_new) {
		if (c->cur_gop != (int)j->gop) {
			c->cur_gop = (int)j->gop;
			dlog("ctx=%u GOP 变更为 %d", j->ctx_id, c->cur_gop);
		}
		return c;
	}

	/*
	 * ★★★ v4.8.0：硬上限 + 熔断 —— 必须在真正 open 之前判定 ★★★
	 *   见 OESVENCD_ENC_MAX_W 上方的大段注释：A311D 编码器不支持
	 *   1920 宽以上，且失败后 mediasrv 会无退避地反复重投（2 秒 25+ 次）。
	 *   这里把"注定失败的尺寸"挡在 open 之前，只报一次日志。
	 */
	if ((int)j->width > g_enc_max_w || (int)j->height > g_enc_max_h) {
		/* 只在"这个尺寸第一次被拒"时打日志；之后任何 ctx 命中都静默快速失败 */
		if (!gbad_hit((int)j->width, (int)j->height)) {
			dlog("ctx=%u 尺寸 %ux%u 超出编码器上限 %dx%d ⇒ 直接拒绝"
			     "（不再尝试打开会话；这是硬件限制，非 CMA 问题。"
			     "此后该尺寸在任意 ctx 上都快速失败 %d 秒）",
			     j->ctx_id, j->width, j->height,
			     g_enc_max_w, g_enc_max_h, OESVENCD_FAIL_MAX_SEC);
			gbad_mark((int)j->width, (int)j->height,
				  OESVENCD_FAIL_MAX_SEC);
		}
		c->bad_w = (int)j->width;
		c->bad_h = (int)j->height;
		c->bad_until = time(NULL) + OESVENCD_FAIL_MAX_SEC;
		if (c->enc || c->w4) {
			ctx_close_enc(c);
		}
		c->enc = NULL;
		c->w4 = NULL;
		return NULL;
	}

	/* 熔断中（本 ctx 或全局）：同尺寸静默快速失败，绝不重复尝试 open */
	if ((c->bad_w == (int)j->width && c->bad_h == (int)j->height &&
	     c->bad_until && time(NULL) < c->bad_until) ||
	    gbad_hit((int)j->width, (int)j->height)) {
		if (c->enc || c->w4) {
			ctx_close_enc(c);
		}
		c->enc = NULL;
		c->w4 = NULL;
		return NULL;
	}

	/* ★ v4.9.1：让路租约 —— 本 ctx 的编码器刚被抢走，租约期内不回抢 */
	if (is_hevc && !c->w4 && c->kick_until && time(NULL) < c->kick_until) {
		dlog("ctx=%u HEVC 让路租约中（剩 %lds），本帧快速失败",
		     j->ctx_id, (long)(c->kick_until - time(NULL)));
		return NULL;
	}

	/* ★ v4.9.1：Wave420L 单编码核 —— 建新会话前先让其他 ctx 交还 */
	if (is_hevc)
		hevc_close_others((int)(c - g.ctx));

	if (c->enc || c->w4) {
		dlog("ctx=%u 关闭旧会话并重开（%dx%d → %dx%d）",
		     j->ctx_id, c->enc_w, c->enc_h, j->width, j->height);
		ctx_close_enc(c);
		/*
		 * ★★★ v4.9.1：HEVC 会话重建前必须留出硬件释放时间。
		 *   oes_w4enc_close() 现在会调 VPU_DeInit → vdi_release 关闭
		 *   /dev/HevcEnc，原厂驱动的收尾是异步的；紧接着 open 有概率
		 *   拿到半释放状态（实测 VPU_EncGetInitialInfo 返回 0x10）。
		 *   150ms 相对于转码启停开销可忽略，但能彻底避开这个窗口。
		 */
		if (is_hevc)
			usleep(150000);
	}
	maps_clear_ctx(j->ctx_id);

	c->cur_qp = 26;
	c->accum_bits = 0;
	c->debt_bits = 0;
	c->rc_frames = 0;
	fps_reset(c);

	{
	int oret;

	if (is_hevc) {
		c->hevc = 1;
		oret = oes_w4enc_open(&c->w4, (int)j->width, (int)j->height,
				      j->fps ? (int)j->fps : 30,
				      (int)j->gop, (int)j->bitrate, c->cur_qp);
	} else {
		c->hevc = 0;
		oret = oes_amvenc_open(&c->enc, (int)j->width, (int)j->height,
				       c->cur_qp);
	}
	if (oret) {
		/*
		 * ★ v4.8.0：失败熔断（指数退避）。
		 *   正常尺寸不该走到这里；一旦走到，说明该尺寸确实打不开
		 *   （可能是硬件限制、CMA 瞬时紧张、或驱动异常）。
		 *   退避期 = BASE × 连续失败次数，封顶 MAX_SEC。
		 *   换尺寸或成功都会清空熔断，所以不会影响正常业务。
		 */
		int wait;

		c->bad_fails++;
		wait = OESVENCD_FAIL_BASE_SEC * c->bad_fails;
		if (wait > OESVENCD_FAIL_MAX_SEC)
			wait = OESVENCD_FAIL_MAX_SEC;
		c->bad_w = (int)j->width;
		c->bad_h = (int)j->height;
		c->bad_until = time(NULL) + wait;
		/* 全局记一笔：换 ctx 也会被挡住，退避才真正生效 */
		gbad_mark((int)j->width, (int)j->height, wait);
		/* ★★★ v4.9.1：HEVC 失败 ⇒ 全域停用，绝不反复 Init 硬件 */
		if (is_hevc)
			g_hevc_off_until = time(NULL) + OESVENCD_HEVC_OFF_SEC;
		dlog("ctx=%u 打开 %s 会话失败（%dx%d，err=%d），"
		     "连续第 %d 次 ⇒ 该尺寸熔断 %d 秒%s",
		     j->ctx_id, is_hevc ? "Wave420L/HEVC" : "/dev/amvenc_avc",
		     j->width, j->height, oret, c->bad_fails, wait,
		     is_hevc ? "，且全局停用 HEVC 120 秒" : "");
		c->enc = NULL;
		c->w4 = NULL;
		return NULL;
	}
	}
	/* 成功 ⇒ 清熔断（本 ctx + 全局）与让路租约 */
	c->bad_w = c->bad_h = 0;
	c->bad_until = 0;
	c->bad_fails = 0;
	c->kick_until = 0;
	gbad_clear((int)j->width, (int)j->height);
	c->enc_w = (int)j->width;
	c->enc_h = (int)j->height;
	c->enc_fmt = (int)j->in_fourcc;
	c->cur_gop = (int)j->gop;
	c->warmup = c->hevc ? 0 : 1;	/* HEVC(Wave420L) 无画布槽问题，无需预热 */
	dlog("ctx=%u 新编码会话 %dx%d fmt=%#x qp=%d bitrate=%u gop=%u(有效%d) "
	     "seq0=%s",
	     j->ctx_id, j->width, j->height, j->in_fourcc, c->cur_qp,
	     j->bitrate, j->gop, j->gop > 0 ? (int)j->gop : OESVENCD_DEF_GOP,
	     compute_idr(j) ? "IDR" : "?");
	return c;
}

/* ------------------------------------------------------------------ */
/* ★ v4.9.0 排障：OES_VENC_DUMPRAW=<dir> 时把「喂进转换函数的原始平面」
 *   与「转换后交给硬件的 NV12 平面」各落盘前 2 帧，用于区分
 *   「输入缓冲布局与假设不符」还是「转换/喂参写错」。
 *   生产环境不设该变量 ⇒ 完全零开销。 */
static int dump_seq;		/* ★ 排障落盘的帧序号（进程内单调） */

static void dump_blob(const char *dir, const char *tag, int idx,
		      const void *p, size_t n)
{
	char fn[320];
	FILE *fp;

	if (!dir || !p || !n || idx >= 2)
		return;
	snprintf(fn, sizeof(fn), "%s/%s_%d.bin", dir, tag, idx);
	fp = fopen(fn, "wb");
	if (fp) {
		fwrite(p, 1, n, fp);
		fclose(fp);
	}
}

/*
 * ★ v4.2.0：process_job 现在从 worker 线程调用。
 *   ctx 数组、映射表、日志、输出缓冲全部共享 ⇒ 全程持 g_lock。
 *   代价是"同一 daemon 内编码串行"，但这正是我们要的：
 *   真正的并行由**多个 daemon 进程**实现（每路转码一个 oes-vencd），
 *   内核 8 槽与硬件 3 实例才是并发的真身。
 *   daemon 单线程化在这里的价值是：WAIT→encode→DONE 不再被 ioctl 往返
 *   的等待时间卡住，主循环可以持续领任务，不再"任务环已满"。
 */
static int process_job(struct oesvenc_job *j, int devfd, int tid)
{
	const unsigned char *y = NULL, *uv = NULL;
	unsigned char *dst;
	struct venc_ctx *c;
	int ys = 0, uvs = 0, n, key = 0, idr, fmt;
	int ret = 0;

	pthread_mutex_lock(&g_lock);

	c = ctx_acquire(j, &fmt);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		return -1;
	}

	/* ★ 先吃进本帧时间戳再算预算：第 2 帧起才能推出真实帧率 */
	fps_observe(c, j);
	update_target_bits(c, j);

	idr = compute_idr(j);

	/* --- 取原始帧 --- */
	if (j->num_planes == 1) {
		unsigned char *p0 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    0, j->plane_size[0], tid);

		if (!p0) {
			ret = -1;
			goto out;
		}
		ys = j->plane_stride[0] ? (int)j->plane_stride[0] : (int)j->width;
		y = p0;
		{
			const char *dr = getenv("OES_VENC_DUMPRAW");
			size_t rawn = j->plane_size[0] ? j->plane_size[0] :
				      (size_t)ys * j->height * 3 / 2;

			if (dr && fmt != AMVENC_FMT_YUV420) {
				/* NV12/NV21 参考路：原样落盘整块缓冲 */
				dump_blob(dr, "in", dump_seq, p0, rawn);
				dump_blob(dr, "uv", dump_seq,
					  p0 + (size_t)ys * j->height,
					  (size_t)ys * (j->height / 2));
				dump_seq++;
			}
		}
		if (fmt == AMVENC_FMT_YUV420) {
			/* ★ v4.9.0：平面 YUV420 单缓冲布局 =
			 *   [Y: ys×h] [U: (ys/2)×(h/2)] [V: (ys/2)×(h/2)]
			 *   交错成 NV12 的 UV 平面后再喂硬件（见 planar_to_nv12 注释）。 */
			int cs = ys / 2;
			const unsigned char *up =
				p0 + (size_t)ys * j->height;

			if (getenv("OES_VENC_DIAG")) {
				char buf[512];
				int o2 = 0, k;
				size_t chunk = (size_t)j->width * j->height / 4;
				size_t total = j->plane_size[0] ?
					j->plane_size[0] :
					(size_t)ys * j->height * 3 / 2;

				o2 += snprintf(buf + o2, sizeof(buf) - o2,
					       "[DIAG] ctx=%u %ux%d planes=%u s0=%u "
					       "stride0=%u ys=%d | 每 %zu 字节块均值:",
					       j->ctx_id, j->width, j->height,
					       j->num_planes, j->plane_size[0],
					       j->plane_stride[0], ys, chunk);
				for (k = 0; k < 10 && (size_t)k * chunk < total; k++) {
					size_t b = (size_t)k * chunk;
					size_t n = total - b < chunk ?
						   total - b : chunk;
					size_t i;
					unsigned long s = 0;

					for (i = 0; i < n; i++)
						s += p0[b + i];
					o2 += snprintf(buf + o2, sizeof(buf) - o2,
						       " %zu:%lu", b, s / n);
				}
				dlog("%s", buf);
			}
			if (planar_to_nv12(c, up,
					   up + (size_t)cs * (j->height / 2),
					   cs, (int)j->width / 2,
					   (int)j->height / 2, ys)) {
				ret = -1;
				goto out;
			}
			{	/* ★ 排障落盘（默认关） */
				const char *dr = getenv("OES_VENC_DUMPRAW");
				size_t rawn = j->plane_size[0] ? j->plane_size[0] :
					      (size_t)ys * j->height * 3 / 2;

				if (dr) {
					dump_blob(dr, "in", dump_seq, p0, rawn);
					dump_blob(dr, "nv12", dump_seq, c->stage,
						  (size_t)ys * (j->height / 2));
					dump_seq++;
				}
			}
			uv = c->stage;
			uvs = ys;
			fmt = AMVENC_FMT_NV12;
		} else {
			uv = p0 + (size_t)ys * j->height;
			uvs = ys;
		}
	} else if (j->num_planes == 2) {
		unsigned char *p0 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    0, j->plane_size[0], tid);
		unsigned char *p1 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    1, j->plane_size[1], tid);

		if (!p0 || !p1) {
			ret = -1;
			goto out;
		}
		ys = j->plane_stride[0] ? (int)j->plane_stride[0] : (int)j->width;
		uvs = j->plane_stride[1] ? (int)j->plane_stride[1] : (int)j->width;
		y = p0;
		uv = p1;
	} else if (j->num_planes == 3) {
		unsigned char *p0 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    0, j->plane_size[0], tid);
		unsigned char *p1 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    1, j->plane_size[1], tid);
		unsigned char *p2 = map_get(j->ctx_id, OESVENCD_DIR_OUT, j->index,
					    2, j->plane_size[2], tid);
		int cs;

		if (!p0 || !p1 || !p2) {
			ret = -1;
			goto out;
		}
		ys = j->plane_stride[0] ? (int)j->plane_stride[0] : (int)j->width;
		cs = j->plane_stride[1] ? (int)j->plane_stride[1] :
					  (int)j->width / 2;
		/* 本分支只可能是 YUV420M（3 平面）。★ v4.9.0：不再把 U、V
		 * 首尾拼接（那是平面布局，硬件会当 NV12 误读 ⇒ 花屏），
		 * 改为**逐行交错**成 NV12 的 UV 平面。 */
		if (planar_to_nv12(c, p1, p2, cs, (int)j->width / 2,
				   (int)j->height / 2, ys)) {
			ret = -1;
			goto out;
		}
		{	/* ★ 排障落盘（默认关） */
			const char *dr = getenv("OES_VENC_DUMPRAW");

			if (dr) {
				dump_blob(dr, "y", dump_seq, p0,
					  j->plane_size[0]);
				dump_blob(dr, "u", dump_seq, p1,
					  j->plane_size[1]);
				dump_blob(dr, "v", dump_seq, p2,
					  j->plane_size[2]);
				dump_blob(dr, "nv12", dump_seq, c->stage,
					  (size_t)ys * (j->height / 2));
				dump_seq++;
			}
		}
		y = p0;
		uv = c->stage;
		uvs = ys;
		fmt = AMVENC_FMT_NV12;
	} else {
		dlog("不支持的平面数 %u", j->num_planes);
		ret = -1;
		goto out;
	}

	/* --- 编码 --- */
	buffer_cap(c, (size_t)j->cap_size + 65536);
	if (!c->buf) {
		ret = -1;
		goto out;
	}

	/* --- 会话预热（★ v4.9.0）：丢掉的这一次编码只为让硬件画布槽映射生效 ---
	 *   不预热时，几何变化后的**第一帧**会被编码成上一个画布的内容（起播花屏）。 */
	if (c->warmup && !c->hevc) {
		int wk = 0;

		oes_amvenc_encode(c->enc, y, ys, uv, uvs, fmt, 1, c->buf,
				  c->buf_cap, &wk);
		c->warmup = 0;
		dlog("ctx=%u 会话预热完成（丢弃首帧编码；硬件画布槽映射需一次编码生效）",
		     j->ctx_id);
	}

	if (c->hevc)
		n = oes_w4enc_encode(c->w4, y, ys, uv, uvs, fmt, idr, c->buf,
				     c->buf_cap, &key);
	else
		n = oes_amvenc_encode(c->enc, y, ys, uv, uvs, fmt, idr, c->buf,
				      c->buf_cap, &key);
	if (n < 0) {
		dlog("编码失败 ctx=%u seq=%u: %d", j->ctx_id, j->seq, n);
		ret = -1;
		goto out;
	}
	if (n == 0) {
		/* 被跳过：回一个空任务，让内核知道本帧不产出 */
		j->bytesused = 0;
		j->flags = OESVENCD_JOBF_ERROR;
		goto out;
	}

	/* --- 写回 CAPTURE 缓冲 --- */
	dst = map_get(j->ctx_id, OESVENCD_DIR_CAP, j->cap_index, 0, j->cap_size,
		      tid);
	if (!dst) {
		dlog("CAPTURE 缓冲映射失败");
		ret = -1;
		goto out;
	}
	if ((u32)n > j->cap_size) {
		dlog("码流 %d 超过 CAPTURE 缓冲 %u", n, j->cap_size);
		ret = -1;
		goto out;
	}
	memcpy(dst, c->buf, n);

	j->bytesused = (u32)n;
	j->flags = key ? OESVENCD_JOBF_KEYFRAME : 0;

	/* --- 码率控制 v2（2026-10-10，S_PARM 修好后实测再标定）---
	 *
	 * ★★ QP 有效区间（2026-10-10 实测响应曲线，1280x720）
	 *    addr_info[46] 量化开关打开后 cmd[6] 才生效：
	 *        16 → 597740   20 → 38802   28 → 12400   36 → 6323
	 *        44 →  3906    48 →  2924   52 → 2481（触底）
	 *    ⇒ <20 几乎不量化（浪费 20 倍），>52 已到底。
	 *      旧 clamp [16,44] 把压缩空间锁死，是"目标 15Mbps 跑 37Mbps"的主因。
	 *
	 * ★★ 为什么要有 debt_bits（积分项）
	 *   v117 修对帧率后跑到 18.6Mbps（目标 15），但单看"最近 8 帧均值"的旧
	 *   RC 会被 GOP 结构骗：IDR 每 60 帧来一次、单帧 600KB，是 P 帧的 30 倍。
	 *   窗口一覆盖 IDR 就判"偏高"推高 QP，窗口一过去又判"偏低"压回来 ⇒ 围绕
	 *   错误值来回摆，长期均值收敛不到目标。
	 *   加入累积偏差 debt_bits 后：只要历史上欠了，即使近期达标也继续下压，
	 *   长期平均**必然**收敛到目标。
	 *
	 *   判据：
	 *     比例项 pct  = 最近 RC_WINDOW 帧均值相对目标的百分比偏差
	 *     积分项 debt = 累积偏差折算成"差了几帧的量"
	 *   任一项越界即调 QP；积分项限幅 ±60 帧防饱和（windup）。
	 */
	if (c->target_bits > 0) {
		long long recent, pct, debt_frames;

		/* ★ v4.8.2：IDR 不进窗口均值（单帧可达 P 帧 30 倍，8 帧窗口
		 * 一覆盖 IDR 就把 pct 打爆，±3 时代直接把控制器推到限幅）。
		 * debt 照记 —— IDR 是真实码率开销，长期收敛必须计入。 */
		if (!key) {
			c->accum_bits += (long long)n * 8;
			c->rc_frames++;
		}
		c->debt_bits += (long long)n * 8 - c->target_bits;

		/* 积分限幅：避免长时间单向偏离后反向要追很久 */
		if (c->debt_bits >  c->target_bits * 60)
			c->debt_bits =  c->target_bits * 60;
		if (c->debt_bits < -c->target_bits * 60)
			c->debt_bits = -c->target_bits * 60;

		if (c->rc_frames >= OESVENCD_RC_WINDOW) {
			recent = c->accum_bits / (long long)c->rc_frames;
			pct = (recent - c->target_bits) * 100 / c->target_bits;
			debt_frames = c->debt_bits / c->target_bits;

			/* ★ v4.8.2：死区 ±8%→±10%；步长去掉 ±3 跳变。
			 *   常规 ±1；仅当积欠超过 30 帧量（深债）才允许 ±2 加速
			 *   收敛（旧 ±3/4 帧是极限环振荡的元凶，实测 QP 在
			 *   20↔51 两端打摆、19 个采样点卡在 51）。
			 *   长期均值仍由 debt 机制保证收敛到目标。 */
			if (pct > 10 || debt_frames > 12) {
				c->cur_qp += (debt_frames > 30) ? 2 : 1;
			} else if (pct < -10 && debt_frames < -12) {
				c->cur_qp -= (debt_frames < -30) ? 2 : 1;
			}
			if (c->cur_qp < g_qp_min)
				c->cur_qp = g_qp_min;
			if (c->cur_qp > g_qp_max)
				c->cur_qp = g_qp_max;
			if (c->hevc)
				oes_w4enc_set_qp(c->w4, c->cur_qp);
			else
				oes_amvenc_set_qp(c->enc, c->cur_qp);

			/* ★★ v4.9.0：**QP 触界明示告警**（第三方 v4.8.2 缺陷⑤
			 *   "QP 经常顶到 42，P 帧偶有突增"）★★
			 *   读日志的人无法判断这到底是①控制器失灵、还是②目标
			 *   码率物理上做不到。实测（本机 1080p testsrc2 @30fps，
			 *   把上限临时放到 52 测的）：
			 *     目标  2 Mbps → 实出 3.09 Mbps（QP 顶上限仍压不下去）
			 *     目标  6 Mbps → 实出 6.36 Mbps（QP 33~35，正常跟随）
			 *     目标 15 Mbps → 实出 13.65 Mbps（QP 29~31，正常跟随）
			 *   ⇒「顶到上限」本身是**正常**的：高细节/合成噪声内容在
			 *     QP 上限处仍有码率下限，任何编码器都一样。
			 *   缺的只是一句"我看懂了"的日志。现每次与上限/下限贴住
			 *   且判据仍成立时累计，满 300 帧打一条明示，给出当前实出
			 *   码率并直接指向 OES_VENC_QP_MAX 这个旋钮。 */
			if ((c->cur_qp >= g_qp_max && pct > 10) ||
			    (c->cur_qp <= g_qp_min && pct < -10)) {
				c->qp_sat_frames += OESVENCD_RC_WINDOW;
				if (c->qp_sat_frames >= 300) {
					c->qp_sat_frames = 0;
					dlog("⚠ ctx=%u 目标码率不可达：QP 已顶到%s"
					     "（=%d），最近窗口实出 %lld kbit/s、"
					     "目标 %lld kbit/s。该分辨率+内容的最小"
					     "可达码率就是这么多，控制器已尽力 ⇒ 调高"
					     "目标码率（或降分辨率/帧率），也可显式设"
					     " OES_VENC_QP_MAX 放宽上限。",
					     j->ctx_id,
					     (c->cur_qp >= g_qp_max) ? "上限" : "下限",
					     c->cur_qp,
					     recent * c->cur_fps / 1000,
					     c->target_bits * c->cur_fps / 1000);
				}
			} else {
				c->qp_sat_frames = 0;
			}
			c->accum_bits = 0;
			c->rc_frames = 0;
		}
	}

	if (g.verbose || (j->seq % 60) == 0) {
		long long target_kb = 0, actual_kb;

		if (c->target_bits > 0)
			target_kb = c->target_bits / 8 / 1024;
		actual_kb = (long long)n / 1024;
		dlog("ctx=%u seq=%u %ux%d %d 字节%s qp=%d fps=%u "
		     "目标%lldKB/帧 实出%lldKB/帧 累积偏差%+.1fMB",
		     j->ctx_id, j->seq, j->width, j->height, n,
		     key ? " [KEY]" : "", c->cur_qp, c->cur_fps,
		     target_kb, actual_kb,
		     (double)c->debt_bits / 8.0 / 1048576.0);
	}
out:
	pthread_mutex_unlock(&g_lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* ★ v4.2.0：并行工作线程                                             */
/* ------------------------------------------------------------------ */
struct job_arg {
	struct oesvenc_job	job;
	int			devfd;
	int			tid;
};

static void *worker_main(void *arg)
{
	struct job_arg *a = arg;
	int ret;

	ret = process_job(&a->job, a->devfd, a->tid);
	if (ret) {
		a->job.bytesused = 0;
		a->job.flags = OESVENCD_JOBF_ERROR;
	}

	/* DONE 用本线程自己的 fd：内核按 ctx_id 在槽环里找，与哪个 fd 无关 */
	if (ioctl(a->devfd, OESVENCD_IOC_DONE, &a->job) < 0) {
		if (errno != ENOENT)
			dlog("DONE 失败: %s", strerror(errno));
	}

	pthread_mutex_lock(&g_lock);
	g.njobs++;
	if (ret)
		g.nfail++;
	g_active_jobs--;
	pthread_cond_broadcast(&g_done_cv);
	pthread_mutex_unlock(&g_lock);

	free(a);
	return NULL;
}

/* ------------------------------------------------------------------ */
static int run(void)
{
	int r = 0;
	int next_tid = 1;

	while (g.running) {
		struct oesvenc_job job;
		struct job_arg *a;
		pthread_t th;
		int ret, devfd;
		long tw0 = 0, tw1 = 0;

		if (g_dp_on < 0)
			g_dp_on = getenv("OES_VENC_DPROF") ? 1 : 0;
		if (g_dp_on)
			tw0 = dn_us();
		memset(&job, 0, sizeof(job));
		ret = ioctl(g.cfd, OESVENCD_IOC_WAIT, &job);
		if (g_dp_on)
			tw1 = dn_us();
		if (ret < 0) {
			/*
			 * ★★★ v4.3.0 关键修复：所有错误分支都必须先看 g.running ★★★
			 *
			 * 【缺陷】服务停止后进程 100% CPU 空转、systemctl stop 永不返回
			 *   （systemd 显示 deactivating / SubState=final-sigterm，
			 *    ps 显示 STAT=R、%CPU≈86、wchan=0 —— 纯用户态死循环）。
			 *
			 * 【根因】收到 SIGTERM 时 on_signal() 只把 g.running 置 0，
			 *   但本循环的错误分支**无条件 continue**，回到 while 条件前
			 *   又立刻发起一次 ioctl(WAIT)。此时内核侧早已 stop_streaming
			 *   （dmesg: "driver bug: stop_streaming operation is leaving
			 *    buffer N in active state"），ioctl 立刻返回错误 ——
			 *   于是"发 ioctl → 立即错误 → continue"变成**零延迟紧循环**，
			 *   100% 占用一个核，把退出路径彻底饿死。
			 *
			 * 【修法】把 `!g.running` 检查提到每一个 continue 之前，
			 *   并统一收敛为一个 EXIT_IF_STOPPING 宏，确保任何错误路径
			 *   都不可能绕过退出判定。
			 */
			if (!g.running)
				break;
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				/*
				 * ★ v4.2.0：内核未开启编码（enable=0）、还没上下文，
				 *   或任务被别的 worker 抢先取走。
				 *   用可中断的睡眠等待 job_wq 唤醒 —— 不能纯 usleep 空转
				 *   （实测空转会把 CPU 烧满并拖慢任务投递）。
				 */
				struct timespec ts = { 0, 50 * 1000 * 1000 };

				nanosleep(&ts, NULL);
				continue;
			}
			if (errno == ECANCELED)
				continue;
			if (errno == ENODEV || errno == ENOENT) {
				/*
				 * 设备已不可用：很可能是自身正在退出（内核已
				 * stop_streaming）或模块被卸载。短睡后重试，
				 * 但绝不能在 g.running==0 时继续绕圈。
				 */
				struct timespec ts = { 0, 100 * 1000 * 1000 };

				if (g.running)
					dlog("设备不可用（%s），稍后重试",
					     strerror(errno));
				nanosleep(&ts, NULL);
				continue;
			}
			if (g.running)
				dlog("WAIT 失败: %s", strerror(errno));
			{
				struct timespec ts = { 0, 100 * 1000 * 1000 };

				nanosleep(&ts, NULL);
			}
			continue;
		}

		if (job.magic != OESVENCD_JOB_MAGIC) {
			if (!g.running)
				break;
			dlog("任务 magic 非法 %#x", job.magic);
			continue;
		}

		/*
		 * ★ v4.2.0：并发上限内开线程，超限则内联处理（自然背压）。
		 *   -s 可完全退化成旧的单线程锁步行为（对照/排障用）。
		 */
		pthread_mutex_lock(&g_lock);
		while (g_active_jobs >= OESVENCD_MAX_JOBS && g.running)
			pthread_cond_wait(&g_done_cv, &g_lock);
		pthread_mutex_unlock(&g_lock);
		if (!g.running)
			break;

		/*
		 * ★★★ v4.2.0 关键修正：worker 必须**共用主 fd**，绝不能各自
		 *   open/close /dev/oes-vencd。
		 *
		 *   内核侧 daemon_open 是"通道是否有人在听"的开关。worker 每次
		 *   open/close 会让它反复 0/1 抖动，于是：
		 *     - device_run 看到 daemon_open=0 时干脆不派发 ⇒ 环迅速填满
		 *     - WAIT 看到 daemon_open=0 时立刻返回 EAGAIN ⇒ 空轮
		 *   实测就是每秒几十次"守护进程已断开/已连接" + 环永远 8/8，
		 *   吞吐被压到 0.6~2 fps（真实编码仅 7~39ms/帧）。
		 *
		 *   共用主 fd 之后，内核只在进程真正启动/退出时看到一次状态变化。
		 *   ioctl 并发调用本身是安全的：内核侧全程用 job_lock +
		 *   oes_venc_slot_take_locked 做原子摘槽，不会有两个 worker
		 *   拿到同一个槽。
		 */
		devfd = g.cfd;

		a = calloc(1, sizeof(*a));
		if (!a) {
			/* devfd 就是主 fd，不能关；丢掉本帧等内核重派 */
			continue;
		}
		a->job = job;
		a->devfd = devfd;
		a->tid = next_tid++;

		if (!g_parallel) {
			/* 单线程对照：直接在当前线程做完 */
			long tp0 = g_dp_on ? dn_us() : 0;
			long tp1, tp2;

			process_job(&job, g.cfd, a->tid);
			tp1 = g_dp_on ? dn_us() : 0;
			if (ioctl(g.cfd, OESVENCD_IOC_DONE, &job) < 0 &&
			    errno != ENOENT)
				dlog("DONE 失败: %s", strerror(errno));
			tp2 = g_dp_on ? dn_us() : 0;
			if (g_dp_on) {
				g_dp_wait += tw1 - tw0;
				g_dp_proc += tp1 - tp0;
				g_dp_done += tp2 - tp1;
				if (++g_dp_n % 60 == 0) {
					dlog("DPROF[60] WAIT阻塞=%.2fms 处理=%.2fms "
					     "DONE=%.2fms 合计=%.2fms",
					     g_dp_wait / 60.0 / 1000.0,
					     g_dp_proc / 60.0 / 1000.0,
					     g_dp_done / 60.0 / 1000.0,
					     (g_dp_wait + g_dp_proc + g_dp_done)
					     / 60.0 / 1000.0);
					g_dp_wait = g_dp_proc = g_dp_done = 0;
				}
			}
			g.njobs++;
			free(a);
			continue;
		}

		pthread_mutex_lock(&g_lock);
		g_active_jobs++;
		if ((unsigned long)g_active_jobs > g_jobs_max)
			g_jobs_max = (unsigned long)g_active_jobs;
		pthread_mutex_unlock(&g_lock);

		if (pthread_create(&th, NULL, worker_main, a) != 0) {
			pthread_mutex_lock(&g_lock);
			g_active_jobs--;
			pthread_cond_broadcast(&g_done_cv);
			pthread_mutex_unlock(&g_lock);
			free(a);
			/* 退化：内联处理本帧，避免丢任务 */
			process_job(&job, g.cfd, 0);
			if (ioctl(g.cfd, OESVENCD_IOC_DONE, &job) < 0 &&
			    errno != ENOENT)
				dlog("DONE 失败: %s", strerror(errno));
			g.njobs++;
			continue;
		}
		pthread_detach(th);
	}

	/*
	 * 收尾：等所有在飞任务结束再退出。
	 *
	 * ★ v4.3.0：改为**有超时**的等待。原来用无超时的
	 *   pthread_cond_wait，一旦某个 worker 卡在厂商驱动的
	 *   oes_amvenc_encode/open/close 里永不返回（实测确有此类挂死），
	 *   g_active_jobs 永远不归零 ⇒ 主线程永久阻塞 ⇒ systemd 把服务
	 *   卡在 deactivating，最终要 SIGKILL 或整机重启。
	 *   现在最多等 3 秒；超时就打印告警并**直接返回**，让进程正常退出
	 *   （未收完的任务由内核侧 ctx 释放路径回收）。
	 */
	pthread_mutex_lock(&g_lock);
	if (g_active_jobs > 0) {
		struct timespec dl;

		clock_gettime(CLOCK_REALTIME, &dl);
		dl.tv_sec += 3;
		while (g_active_jobs > 0) {
			if (pthread_cond_timedwait(&g_done_cv, &g_lock, &dl)
			    == ETIMEDOUT) {
				pthread_mutex_unlock(&g_lock);
				dlog("★ 退出收尾超时：仍有 %d 个任务在飞，"
				     "强制退出（内核侧会回收 ctx）",
				     g_active_jobs);
				return r;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);

	return r;
}

int main(int argc, char **argv)
{
	const char *logpath = "/var/log/oes-vencd.log";
	int opt;

	/*
	 * ★ v4.8.0：编码器尺寸上限（默认 1920x1088）可用环境变量覆盖。
	 *   详见 OESVENCD_ENC_MAX_W 的注释（A311D 编码器不支持 1920 宽以上，
	 *   且失败必须熔断，否则 mediasrv 会无退避地反复重投）。
	 */
	{
		const char *e = getenv("OESVENCD_ENC_MAX_W");

		if (e && e[0]) {
			int v = atoi(e);

			if (v > 0)
				g_enc_max_w = v;
		}
		e = getenv("OESVENCD_ENC_MAX_H");
		if (e && e[0]) {
			int v = atoi(e);

			if (v > 0)
				g_enc_max_h = v;
		}
	}

	/*
	 * ★ v4.8.2：QP 区间环境变量覆盖（OES_VENC_QP_MIN / OES_VENC_QP_MAX）。
	 *   绝对边界 [20,51]（20 以下不量化、51 是 H.264 合法上限，见宏注释）；
	 *   要求 max >= min+4，防止退化成无意义的窄区间。
	 *   例：OES_VENC_QP_MAX=40（朋友实测建议值）进一步压色块。
	 */
	{
		const char *e = getenv("OES_VENC_QP_MIN");

		if (e && e[0]) {
			int v = atoi(e);

			if (v >= OESVENCD_QP_ABS_MIN && v <= OESVENCD_QP_ABS_MAX)
				g_qp_min = v;
		}
		e = getenv("OES_VENC_QP_MAX");
		if (e && e[0]) {
			int v = atoi(e);

			if (v >= OESVENCD_QP_ABS_MIN && v <= OESVENCD_QP_ABS_MAX)
				g_qp_max = v;
		}
		if (g_qp_max < g_qp_min + 4)
			g_qp_max = g_qp_min + 4 <= OESVENCD_QP_ABS_MAX ?
				   g_qp_min + 4 : OESVENCD_QP_ABS_MAX;
	}

	while ((opt = getopt(argc, argv, "vspl:")) != -1) {
		switch (opt) {
		case 'v':
			g.verbose = 1;
			break;
		case 's':
			/* 兼容保留：单线程锁步（v4.7.0 起已是默认） */
			g_parallel = 0;
			break;
		case 'p':
			/* ★ v4.7.0：强制开并行 worker 池（仅调试用；
			 *   已知会打乱同一 ctx 的帧序 ⇒ 参考帧错乱，
			 *   生产环境切勿开启） */
			g_parallel = 1;
			break;
		case 'l':
			logpath = optarg;
			break;
		default:
			fprintf(stderr, "用法: %s [-v] [-s] [-p] [-l logfile]\n",
				argv[0]);
			return 2;
		}
	}

	g.log = stderr;
	if (strcmp(logpath, "-") != 0) {
		FILE *f = fopen(logpath, "a");

		if (f)
			g.log = f;
	}

	/*
	 * 用 sigaction（不用 signal()）：不要 SA_RESTART。
	 * WAIT ioctl 是会被信号打断的睡眠，若自动重启就退不出来了。
	 */
	{
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_signal;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);

		/*
		 * ★ v4.8.0：异常退出路径 —— 致命信号也留一条日志并显式关控制 fd。
		 *   SA_RESETHAND：处理器里若再崩，走默认动作，绝不循环。
		 *   详见 on_fatal() 的注释。
		 */
		sa.sa_handler = on_fatal;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = SA_RESETHAND;
		sigaction(SIGSEGV, &sa, NULL);
		sigaction(SIGBUS, &sa, NULL);
		sigaction(SIGABRT, &sa, NULL);
		sigaction(SIGFPE, &sa, NULL);
		sigaction(SIGILL, &sa, NULL);
		signal(SIGPIPE, SIG_IGN);
	}

	g.cfd = open(OESVENCD_DEV_NODE, O_RDWR);
	if (g.cfd < 0) {
		fprintf(stderr, "%s 打开失败: %s\n", OESVENCD_DEV_NODE,
			strerror(errno));
		return 1;
	}

	dlog("oes-vencd 启动 (pid=%d, 并行=%s, 编码线程上限=%d, 会话槽=%d, "
	     "编码尺寸上限=%dx%d, QP 上限=%d)",
	     getpid(), g_parallel ? "开" : "关(单线程锁步)",
	     g_parallel ? OESVENCD_MAX_JOBS : 1, OESVENCD_MAX_CTX,
	     g_enc_max_w, g_enc_max_h, g_qp_max);
	g.running = 1;
	run();
	dlog("收到退出信号, 共处理 %lu 个任务, 失败 %lu, 并发峰值 %lu",
	     g.njobs, g.nfail, g_jobs_max);

	/*
	 * ★★★ v4.8.0：异常退出路径加固 —「有任务在飞时绝不关会话」★★★
	 *
	 * 【缺陷】run() 的退出收尾最多等 3 秒，超时就**直接返回**
	 *   （对象是卡在厂商驱动里永不返回的 worker，见 run() 的注释）。
	 *   而 main() 原来紧接着就 oes_amvenc_close() + ctx_free_bufs()，
	 *   如果那个卡住的 worker 仍在使用同一个 struct oes_amvenc（正在
	 *   oes_amvenc_encode 内部）：
	 *     - oes_amvenc_close() 关 fd / 释放内部结构 ⇒ **use-after-free**；
	 *     - ctx_free_bufs() free 掉输入/暂存缓冲 ⇒ worker 读到野指针。
	 *   结果从"卡死一个任务"升级成"整个 daemon 段错误"，而且崩溃点
	 *   在退出路径上，日志已经不在（很难定位）。
	 *
	 * 【修法】退出前检查 g_active_jobs：
	 *     - == 0：一切正常，逐个关会话并释放缓冲（保持原行为）；
	 *     - > 0 ：**跳过所有会话关闭与缓冲释放**，只 close(g.cfd)。
	 *       内核在控制 fd 关闭时会回收该 daemon 名下全部 ctx
	 *       （正是 run() 注释里写明的兜底路径），比在用户态抢关安全得多。
	 */
	{
		int in_flight;

		pthread_mutex_lock(&g_lock);
		in_flight = g_active_jobs;
		pthread_mutex_unlock(&g_lock);

		if (in_flight > 0) {
			dlog("★ 仍有 %d 个任务在飞 ⇒ 跳过用户态关会话/释放缓冲，"
			     "仅关闭控制 fd 交由内核回收 ctx（避免与卡住的 worker 竞争）",
			     in_flight);
		} else {
			int i;

			for (i = 0; i < OESVENCD_MAX_CTX; i++) {
				if (g.ctx[i].enc) {
					dlog("关闭 ctx=%u 编码会话 —— 若随后 dmesg "
					     "出现 filp_flush Oops，即为厂商 release "
					     "缺陷，与本进程无关", g.ctx[i].ctx_id);
					oes_amvenc_close(g.ctx[i].enc);
					g.ctx[i].enc = NULL;
				}
				ctx_free_bufs(&g.ctx[i]);
			}
		}
	}
	maps_clear();
	close(g.cfd);
	dlog("oes-vencd 退出");
	return 0;
}
