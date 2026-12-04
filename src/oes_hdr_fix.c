/*
 * oes_hdr_fix.so —— LD_PRELOAD 修复 mediasrv 在 V4L2(Vendor=5) 平台上的 HDR 色调映射崩溃
 *
 * === 实测根因（A311D / fnOS，mediasrv 2104720B Sep 3）===
 *
 * mediasrv 用 Vendor 区分 GPU 厂商（config::parse_vendor_id @0x82d60）：
 *   0x8086->1(Intel/QSV) 0x1002->2(AMD/VAAPI) 0x10de->3(NVIDIA) 0x1d87->4(Rockchip) 0xffff->5(V4L2)
 * 本机 mediasrv.conf 里 vendorId=65535(0xffff) ⇒ Vendor=5。
 *
 * HDR 源(bt2020/arib-std-b67)进来时：
 *   1) init_video_filter_prepare @0xd47a0 把 tonemap 标志(StreamMap+0x44) 置 1；
 *   2) choose_video_coders @0xd5ea0 本应在"不支持硬件 tonemap"时清零：
 *        d5ea0: ldr  w0,[x19,#220]    ; Vendor
 *        d5ea4: sub  w0,w0,#4
 *        d5ea8: cmp  w0,#1
 *        d5eac: b.hi d5f14            ; Vendor∉{4,5} → 置 0
 *        d5eb0: ret                   ; Vendor∈{4,5} → 直接返回，不清零 ← BUG
 *      作者假设 Rockchip(4)/V4L2(5) 都支持硬件色调映射；而本机 V4L2 M2M
 *      没有任何 OpenCL/Vulkan/VAAPI 能力。
 *   3) init_video_filter @0xd9108 见 tonemap!=0 → 无条件拼 OpenCL 链：
 *        format=p010le,hwupload,tonemap_opencl=tonemap=hable:format=F:matrix=M:primaries=P:transfer=T,
 *        scale_opencl=w=W:h=H:format=F2,hwdownload,format=F2
 *   4) 本机无 OpenCL(/dev/dri 不存在) ⇒ avfilter_graph_config 返回 ENOSYS(-38)
 *      ⇒ "init video filter error" ⇒ 缩略图 errno=4096 system internal error。
 *   实测对照：同样输入跑 mediasrv 原链 size=0；跑 CPU 链 RC=0 出 246240 字节；
 *             加 -c:v libwebp 出 21474 字节 webp。
 *
 * === 修复策略（符合"硬件支持的必须走硬解硬编，不支持才走软的"）===
 * 解码/编码仍全走 V4L2 M2M 硬解硬编；只把 **硬件确实不支持** 的
 * OpenCL 色调映射/缩放，在滤镜串进入 libavfilter 之前替换为等价的 CPU 链：
 *   zscale(t=linear,npl=100) -> tonemap(hable) -> zscale(bt709) -> scale(W:H) -> format(F2)
 * 这是纯文本改写，不依赖进程内结构体偏移，最稳、可回滚、不碰系统二进制。
 *
 * === 拦截点 ===
 *   avfilter_graph_parse_ptr  (mediasrv PLT 0x54c70，5 个调用点: 0xd91dc 等)
 *   avfilter_graph_parse2     (备用)
 *   avfilter_graph_parse      (备用)
 *   avfilter_graph_config     (兜底：仅记录，便于诊断)
 *
 * === 开关 ===
 *   OES_HDR_FIX=0        整体禁用（默认启用）
 *   OES_HDR_FIX_DEBUG=1  打印改写前后串
 *
 * 构建：gcc -shared -fPIC -O2 -o oes_hdr_fix.so oes_hdr_fix.c -ldl
 *
 * 版本：1.1.5（2026-10-11，★ label/多链安全守卫 + seg_is 容忍 label 前缀 +
 *        setparams 不搬走带 label 的项；修第三方实测的 PGS 字幕破链缺陷）
 *       1.1.4（2026-10-10，★ 颜色学改在 avcodec_open2 **之前**预设；1.1.3 事后回填；
 *        + 去 4K 域 p010 转换 + zscale 预缩放）
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>    /* ★ time()：缺了会隐式声明成返回 int，64 位下截断 ⇒ 过期判断失真 */
#include <dlfcn.h>

/* ★ v2.0（2026-10-12）：自研 NEON HDR10→SDR 内核（PQ 域）
 *   滤镜图不再做色调映射，只做缩放并把 10bit 保持到末端；
 *   真正的转换由 av_buffersink_get_frame 钩子调用 oes_tm 完成。
 *   实测 1080p 单线程 ~92fps（对比 tonemapx 44~48fps）。 */
#include "oes_tm.h"

/* ★ v2.2（4.6.0）：新增 RGB 域 3D LUT 内核 oes_lut3d。
 *   4.5.0 的解析式内核（1D 亮度曲线 + 色度矩阵）结构上无法复刻 ffmpeg 在线性光
 *   RGB 域做的 tonemap：对真实片源实测只有 14.8 dB（中高亮整片压黑，源见下）。
 *   oes_lut3d 改为在 RGB 域查 33^3 烘焙表（表由本机 ffmpeg 参考链烘出），
 *   同源同帧对齐参考链 PSNR 31.7~32.0 dB，饱和度 178.0 vs 参考 178.3。
 *   代价是慢（1080p 单线程 ~117ms），故仍保留 oes_tm 作为快速近似路径。
 *   选择：OES_HDR_ENGINE=lut3d（默认）| tm | tonemapx | zscale。 */
#include "oes_lut3d.h"
/* ★ v2.6（2026-10-14）：GPU（GLES 3.1 compute）后端。与 CPU 版 oes_lut3d_*
 *   参数语义一致；不支持的格式/初始化失败会自动回退 CPU 路径。
 *   OES_HDR_GPU=0 可整条关闭；OES_HDR_GPU_LUT_RES=N 覆盖 LUT 纹理边长。 */
#include "oes_lut3d_gpu.h"

/* ★ v2.3（4.8.0）：3D LUT 引擎的**输出尺寸语义**修正。
 *
 * 【缺陷】engine==2 分支沿用了"先按 OES_HDR_MAX_H 压缩目标尺寸"的老逻辑
 *   （hb_tm_register(g_cur_graph, tw, th) + 图里 zscale=tw:th），
 *   却**漏了** engine==1 那句"tonemap 之后再把画面 scale 回目标尺寸"。
 *   而 sink 钩子的命中条件是"帧尺寸 == 登记尺寸"，它拿到的就是被压过的尺寸
 *   ⇒ 既不报错、也永远回不到目标分辨率。
 *   后果：**4K HDR 源 + 4K 目标 ⇒ 实际输出 1080p**（分辨率被静默改小）。
 *
 * 【为什么 cap_h 在本引擎里本来就不需要】gbrpf32le 是 16B/px（4K 单帧 132MB），
 *   这才是 OES_HDR_MAX_H 存在的理由 —— 而那条 float32 链只存在于
 *   zscale(engine 0) 与 tonemapx(engine 1)。本引擎的 tonemap 是在 buffersink
 *   钩子里对 **nv12 8bit** 做的，压根没有 float32 中间态。
 *
 * 【修法】engine==2 一律用**目标尺寸** w/h 做 zscale 与登记；
 *   OES_HDR_MAX_H 从此只对 engine 0/1 生效；要压 CPU 负载改用
 *   OES_HDR_LUT_THREADS（默认 2）。
 *
 * 【设备实测 A/B（同一命令、同一源、hdr4k_20s.mp4、目标 3840x2160）】
 *   旧（pre480）：图登记 1920x1080、NEW 串为 zscale=1920:1080、输出单帧 3110400（1080p）★缺陷复现
 *   新（4.8.0） ：图登记 3840x2160、NEW 串为 zscale=3840:2160、输出单帧 12441600（4K）  ✔
 *   1080p 目标对照：新旧均 3110400（无回归）。 */
#define HB_MAX 8192

/* 版本标识：留在 .rodata 里，供打包脚本自检（strings 可见）。
 * 格式固定为 "oes_hdr_fix <ver> (<pkg 版本>: <要点>)"，改动请同步更新。 */
static const char oes_hdr_fix_ver[] __attribute__((used)) =
	"oes_hdr_fix 2.9 (v5.3: ★ 修真 v5.2.0 快路径从未生效——Main10 判据改用图串"
	" format=p010le 静态标记（解析期可用）+ 去掉致命静态缓存）"
	" ★ 2.8 v5.2.0: Main10 硬解输入时图里 scale 前插 format=yuv420p 并强制 zscale，"
	"避开 swscale 的 NV21 4K 慢路径"
	" ★ 2.7 v5.1.0: HDR 色调映射切 GPU（GLES compute + 纹理三线性 LUT），"
	"会话内自动钉 devfreq，9.6ms/帧 vs CPU 77ms/帧；失败自动回退 CPU)";

/* av_opt_set_int：整篇统一用 AVOptions 操作 AVCodecContext，不依赖结构偏移 */
typedef int (*av_opt_set_int_fn)(void *obj, const char *name, long long val,
                                 int search_flags);
typedef int (*avcodec_open2_fn)(void *avctx, const void *codec, void **opts);
typedef int (*avcodec_is_encoder_fn)(const void *codec);

static int hb_enabled(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_FIX");
        e = (v && v[0] == '0') ? 0 : 1;
    }
    return e;
}
static int hb_debug(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_FIX_DEBUG");
        e = (v && v[0] != '0') ? 1 : 0;
    }
    return e;
}
/* ★ v2.1：诊断开关（dump 进图帧、打印 filter 创建参数等）。
 *   默认关；只在排查时用 OES_HDR_DIAG=1 打开。生产路径零开销。 */
static int hb_diag(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_DIAG");
        e = (v && v[0] != '0') ? 1 : 0;
    }
    return e;
}

/* ★ v5.3：零拷贝开关（OES_HDR_ZC=1）。
 *   开启后 GPU 一站式的结果**不回读**，而是导出 dma-buf 交给编码器
 *   （oes_enc_fix 在 VIDIOC_QBUF 处取用），省掉 9.92→3.62 ms/帧 的回读。
 *   ⚠ 前提：编码器侧也启用了零拷贝（OES_ENC_ZC，默认开）且两者尺寸一致；
 *      任一条件不满足都会自动回落到"GPU 回读"的原路径。 */
static int hb_zc(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_ZC");
        e = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return e;
}

/* ★★★ v5.3 一站式（OES_HDR_GPUSCALE=1）
 *
 * 【要解决的问题】mediasrv 的图串末端有一整条 **CPU 滤镜链**：
 *      format=yuv420p（4K NV21→planar 归一化） + zscale=W:H（4K→目标尺寸缩放）
 *   实测 251 帧 4K：归一化 ~2.8s + 缩放 ~4.3s（合计 ≈28ms/帧，是本链最大的
 *   单项 CPU 开销）；而我们自己的 GPU 融合内核（缩放+3D LUT 色调映射）跑同一
 *   工作只需 ~10ms/帧 **且不占 CPU**。
 *
 * 【做法】改图时**不插**上面那两条，只留 format=nv12 兜住 buffersink 的
 *   格式约束；帧到 buffersink 时由 hb_tm_convert 用 GPU 一趟完成
 *   「4K nv12 → 目标尺寸 nv12 + 色调映射」，再走既有的换帧逻辑交给下游。
 *   ⇒ CPU 侧只剩一次 nv21→nv12 的 UV 交换，缩放与 tonemap 全部搬到 GPU。
 *
 * 【安全】GPU 不可用（或内核不是 3D LUT）时，rewrite 阶段就不走这条路，
 *   图串与旧行为完全一致；运行期若单帧 GPU 失败，**保持原帧不动**
 *   （宁可少缩一次，不可换坏），并打日志。 */
static int hb_gpuscale(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_GPUSCALE");
        e = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return e;
}

/* ★ v1.1（2026-10-10）：引擎升级 zscale+tonemap → tonemapx
 *
 * 实测（1080p p010le, 40帧, 4 线程, A311D 设备自带 ffmpeg 8.1.1-mediasrv）：
 *   旧链 zscale(t=linear)+format=gbrpf32le+tonemap(hable)+zscale :  8.11 fps
 *   新链 tonemapx(bt2390, 内置 format=nv12)                      : 44~48 fps   (≈5.6x)
 *   tonemapx 各算法差距很小（none 50 / hable 45 / bt2390 44 fps）
 * 画质（真实影片帧 + signalstats + 目视拼图对比）：
 *   tonemapx hable 明显偏暗(YAVG 47 vs 参考 63)；bt2390 与参考链几乎一致
 *   ⇒ 默认算法改用 bt2390（ITU-R BT.2390 标准 HDR→SDR 曲线）。
 *
 * 开关：
 *   OES_HDR_ENGINE=tonemapx|zscale   引擎选择（默认 tonemapx；
 *                                    库里没有 tonemapx 滤镜时自动回退 zscale）
 *   OES_HDR_TONEMAP=<algo>           tonemap 算法（默认 bt2390；
 *                                    可选 none/linear/gamma/clip/reinhard/hable/mobius/bt2390）
 */

static const char *hb_env_str(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return (v && v[0]) ? v : dflt;
}

/* tonemapx 滤镜是否存在于本进程的 libavfilter */
static int tmx_available(void) {
    static int e = -1;
    if (e < 0) {
        typedef const void *(*fbyname)(const char *);
        fbyname f = (fbyname)dlsym(RTLD_DEFAULT, "avfilter_get_by_name");
        e = (f && f("tonemapx")) ? 1 : 0;
        if (hb_debug())
            fprintf(stderr, "[oes_hdr_fix] tonemapx available=%d\n", e);
    }
    return e;
}

/* 引擎选择：
 *   0 = zscale + tonemap（最老，兜底）
 *   1 = tonemapx（ffmpeg 内置单滤镜）
 *   2 = 自研 NEON 解析式内核 oes_tm  （钩子内做，快 / 画质一般）
 *   3 = ★ 自研 3D LUT 内核 oes_lut3d（钩子内做，准 / 慢）—— 4.6.0 起为默认
 * 用 OES_HDR_ENGINE=lut3d|tm|neon|tonemapx|zscale 指定；
 *   OES_HDR_TM_NEON=0 可强制从 2/3 降到 1（应急开关）。
 * 注：2 与 3 的**滤镜图改写方式完全相同**（都是"图里不做色调映射，留到 sink 钩子"），
 *     只有钩子里调用的内核不同，故 hb_use_tmx() 只区分"钩子内 / 钩子外"。 */
/* 钩子内用哪个内核：1 = oes_lut3d（3D LUT），0 = oes_tm（解析式）。
 * 仅当 hb_use_tmx()==2 时才有意义。 */
static int hb_kernel_is_lut(void);

static int hb_use_tmx(void) {
    static int e = -1;
    if (e < 0) {
        const char *v = hb_env_str("OES_HDR_ENGINE", "lut3d");

        if (strcmp(v, "zscale") == 0)
            e = 0;
        else if (strcmp(v, "tonemapx") == 0)
            e = 1;
        else
            e = 2;                      /* tm / neon / lut3d / lut / 其他 */
        if (e == 2) {
            const char *off = getenv("OES_HDR_TM_NEON");

            if (off && off[0] == '0')
                e = 1;
        }
        if (e == 1 && !tmx_available()) {
            fprintf(stderr, "[oes_hdr_fix] tonemapx not in libavfilter, fallback to zscale engine\n");
            e = 0;
        }
        if (hb_debug())
            fprintf(stderr, "[oes_hdr_fix] engine = %s\n",
                    e == 2 ? (hb_kernel_is_lut() ? "lut3d" : "tm")
                           : (e == 1 ? "tonemapx" : "zscale"));
    }
    return e;
}

/* 钩子内用哪个内核：1 = oes_lut3d（3D LUT），0 = oes_tm（解析式）。
 * 仅当 hb_use_tmx()==2 时才有意义。 */
static int hb_kernel_is_lut(void) {
    static int k = -1;
    if (k < 0) {
        const char *v = hb_env_str("OES_HDR_ENGINE", "lut3d");
        const char *kv = getenv("OES_HDR_KERNEL");

        k = (strcmp(v, "lut3d") == 0 || strcmp(v, "lut") == 0) ? 1 : 0;
        if (kv && kv[0]) {          /* 单独覆盖内核，不动图改写策略 */
            if (strcmp(kv, "lut3d") == 0 || strcmp(kv, "lut") == 0)
                k = 1;
            else if (strcmp(kv, "tm") == 0 || strcmp(kv, "neon") == 0)
                k = 0;
        }
    }
    return k;
}

/* ---------- 小工具 ---------- */

/* 在 seg 中找 "key=value" 的 value 起点。key 前必须是段首、':' 或 '='（filter 名后紧跟的第一个参数
 * 形如 "tonemap_opencl=tonemap=hable:..."，此处 'hable' 的 key='tonemap' 前置是 '='）。
 * 返回段内 value 起始指针，或 NULL。 */
static const char *seg_find_value(const char *seg, size_t seglen, const char *key) {
    size_t klen = strlen(key);
    if (seglen < klen) return NULL;
    for (size_t i = 0; i + klen <= seglen; i++) {
        if (memcmp(seg + i, key, klen) != 0) continue;
        if (i > 0 && seg[i - 1] != ':' && seg[i - 1] != '=') continue;
        if (i + klen < seglen && seg[i + klen] == '=') return seg + i + klen + 1;
    }
    return NULL;
}

/* 从 value 指针处取 C 字符串的片段（到 ':' 或 ',' 或 '\0'），拷进 out */
static int copy_val(const char *v, char *out, size_t outsz) {
    size_t n = 0;
    while (v[n] && v[n] != ':' && v[n] != ',' && n + 1 < outsz) {
        out[n] = v[n];
        n++;
    }
    out[n] = 0;
    return (int)n;
}

/* 找到 filters 串中匹配指定前缀的 filter 段 [start,end)（段以 ',' 分隔，但
 * 注意 filter 名本身可能带 '=' 和 ':'，所以只按顶层 ',' 切分即正确：
 * avfilter 串的 ',' 只用于分隔 filter，段内用 ':' 分隔参数。） */
static const char *next_seg(const char *p, const char **end) {
    while (*p == ',' ) p++;
    if (!*p) { *end = p; return NULL; }
    const char *q = p;
    while (*q && *q != ',') q++;
    *end = q;
    return p;
}
static int seg_is(const char *s, const char *e, const char *name) {
    size_t n = strlen(name);
    /* ★ v1.1.5：容忍段首的 label 前缀，如 "[0:4]setparams=..."
     *   把 s 推进到第一个 ']' 之后（若有），再做比对。 */
    if (s < e && *s == '[') {
        const char *r = s;
        while (r < e && *r != ']') r++;
        if (r < e) s = r + 1;
    }
    if ((size_t)(e - s) < n || memcmp(s, name, n) != 0) return 0;
    /* 段名后必须是 段尾(','/'\0')、'=' 或 ':' */
    if ((size_t)(e - s) == n) return 1;
    char c = s[n];
    return (c == '=' || c == ':');
}

typedef struct {
    char str[64];
} Sub;

/* ===================================================================
 * ★ v1.1.5（2026-10-11）：label / 多链感知
 *
 * 缺陷（第三方实测 4.0.0 报出）：
 *   原 next_seg() 只按顶层 ',' 切段，**完全不懂 filtergraph 的 label 语法**。
 *   mediasrv 在 PGS 图形字幕场景下传进来的是**带 label 的多输入图**，形如
 *     [0:4]setparams=...,format=p010le,hwupload,tonemap_opencl=...,
 *           scale_opencl=...,hwdownload,format=nv12[hd0];
 *     [0:5]format=yuva420p,scale_opencl=...,hwupload[pg0];
 *     [hd0][pg0]overlay_opencl=...,format=nv12[out0]
 *   于是：
 *     ① 段首变成 "[0:4]setparams"，seg_is(...,"setparams")==0 ⇒ 跳过逻辑失效
 *        ⇒ setparams 既被搬到链首（丢 [0:4] 标签）又原样留在链中 ⇒ 语法无效；
 *     ② ';' 未被识别 ⇒ 三条链被粘成一段，[hd0]/[pg0] 变成垃圾字符；
 *     ③ overlay_opencl 在段中间（不是段首）⇒ 永远匹配不到 ⇒
 *        scale_opencl→CPU scale 无条件替换 ⇒ 软件帧喂 OpenCL ⇒ worker 超时。
 *
 * 修法（两层）：
 *   第一层【安全守卫】graph_is_complex()：串里出现 '[' 或 ';' 时，
 *     说明是带 label 的复杂图 —— 我们无法安全地做整链改写。
 *     ⇒ **直接放弃改写（return NULL）**，让 mediasrv 走原链。
 *     代价：这类输入的 HDR 色彩可能不完美；收益：**绝不改坏播放**。
 *     这是"宁可少做，不能做错"的取舍 —— 播放挂掉的代价远大于色彩偏差。
 *   第二层【label 感知】hexa_rewrite()：对**单条链内**（无 ';'）但**带 label**
 *     的串做精准改写：保留链首/链尾 label，只替换链内的 opencl 段。
 *     若发现 overlay_opencl 在本链内 ⇒ 同样放弃（GPU 帧语义太复杂）。
 * =================================================================== */

/* 复杂图守卫：含 label（'['）或图分隔（';'）即为"我们改不动的图"。
 * 返回非 0 表示**必须放弃改写**。 */
static int graph_is_complex(const char *f)
{
    const char *p;

    if (!f)
        return 1;
    for (p = f; *p; p++) {
        if (*p == '[')
            return 1;       /* 有 label */
        if (*p == ';')
            return 1;       /* 多链 */
        if (*p == ']')
            return 1;       /* 残缺 label 也放弃 */
    }
    return 0;
}

/* 判断串里是否含指定滤镜名（作为独立段首出现，容忍前导 label/空白）。
 * 用于检测 overlay_opencl 等"GPU 帧语义"滤镜。 */
static int graph_has_filter(const char *f, const char *name)
{
    const char *p = f;
    size_t n = strlen(name);

    if (!f)
        return 0;
    while ((p = strstr(p, name)) != NULL) {
        /* 前一个字符必须是段边界：串首 / ',' / ';' / ']' / '[' / 空白 */
        if (p == f || p[-1] == ',' || p[-1] == ';' ||
            p[-1] == ']' || p[-1] == '[' || isspace((unsigned char)p[-1])) {
            char c = p[n];
            if (c == '\0' || c == '=' || c == ':' || c == ',' ||
                c == '[' || c == ';')
                return 1;
        }
        p += n;
    }
    return 0;
}

/* ★ v2.2（4.8.2）：缩放实现可选 —— ★ 默认已从 zscale 改为 swscale
 *
 * 背景（第三方实测）：4K HDR 源 → 720p 目标时，链里那一步"缩放"最慢，
 * 播放端表现为严重卡顿；需求方点名要求把 zscale 换成 swscale。
 *
 * 【设备实测（2026-10-13，A311D，剥离 lavfi 生成成本后的纯缩放 utime/帧）】
 *      4K→720p   : zscale 1.6ms  |  swscale 2.7ms
 *      1080p→720p: zscale 11.0ms |  swscale 2.9ms    ← zscale 慢 4 倍
 *   另测 40 帧 4K 整链：8bit 域缩放（fast8）比 10bit 链省 CPU 1.2s、
 *   rtime 1.78s→0.97s（1.83×）、峰值内存 242MB→71MB。
 *   ⇒ zimg 的 **10bit 路径**在本机明显吃亏；swscale 全面不劣于 zscale。
 *
 * 三个选项（只影响"缩到目标尺寸"这一步，色彩矩阵仍由各引擎负责）：
 *   swscale（★ 4.8.2 新默认；等价 OES_HDR_SCALE=fast）
 *            —— 仍是 10bit 域缩放，**像素管线零变化**，只换实现。
 *   zscale  —— 恢复旧行为（zimg/NEON）；OES_HDR_SCALE=zscale|quality。
 *   fast8   —— **先降到 8bit 再缩**：省去 10bit 往返，最快、最省内存；
 *              代价是 PQ 暗部精度 10bit→8bit（只在引擎 2 可用，
 *              因为引擎 2 的 tonemap 本来就在 8bit nv12 上做）。
 *              默认不开，需显式指定。
 *
 * 用 OES_HDR_SCALE=swscale|zscale|fast8 指定。 */
/* ★ v5.2.0（2026-10-15）：Main10 硬解输入的 swscale 慢路径修复 ★
 * 硬解（hevc_v4l2m2m）对 Main10 输出 8bit **NV21** 4K 帧。实测（251 帧 4K）：
 *   scale 直吃 nv21   ⇒ scale 段 16.6s（swscale 的 NV21 4K 输入路径极慢）
 *   先 format=yuv420p ⇒ 归一化 2.8s + scale(planar) 4.3s = 7.1s（省 ~9.5s）
 * 判据（v5.3 修正）：图串含 `format=p010le`（解析期即可用）或运行时通知为真。 */
/* ★★★ v5.3 关键修正（2026-10-15）：v5.2.0 的 NV21 快路径在现网**从未生效**。
 *   现场取证（/var/log/oes-mediasrv-hdr.log）：改写后的图串是
 *       `...scale=1920:1080,format=nv12,...`
 *   而不是设计的 `...format=yuv420p,zscale=1920:1080,format=nv12,...`。
 *   根因 = **时序 + 错误缓存**：
 *     ① 滤镜图在 `avfilter_graph_parse_ptr` 时就要定稿，此刻**解码器还没 open**，
 *        avfix 的 Main10 通知（oes_vdec_fix_set_main10）尚未发出 ⇒ 运行时查询恒 0；
 *     ② 旧实现把这个 0 **静态缓存**（`static int cached`），此后永不再查。
 *   ⇒ 判据改成"**图串静态标记优先**"：mediasrv 对 10bit/HDR 源必加
 *     `format=p010le`（现场 ORIG 串已证实），这是解析期就可用的确定性信号；
 *     运行时通知作为补充（CLI 等无 mediasrv 图串的场景）。
 *   ★ 本平台 Main10 硬解的唯一出口格式就是 8bit NV21（见 topics/avfix-main10.md），
 *     所以"10bit 源 ⇒ 按 nv21 前处理"成立。软解回退（OES_AVFIX_HDR10=1）时
 *     多插一次 10→8 归一化，仅轻微精度损失，不影响正确性。
 *   ※ 也**不再缓存**：缓存本身正是这次翻车的直接原因。 */
static int hw_main10_input(const char *filters)
{
    void *vf;
    int by_graph;
    const char *fo = getenv("OES_HDR_FORCE_M10");

    if (fo && fo[0])
        return atoi(fo) ? 1 : 0;           /* 排障/基准：强制开或关（v5.3 新增） */
    vf = dlsym(RTLD_DEFAULT, "oes_vdec_fix_main10_active");
    if (vf && ((int (*)(void))vf)() > 0)
        return 1;                          /* 运行时明确：Main10 硬解已接管 */
    by_graph = (filters && strstr(filters, "p010le")) ? 1 : 0;
    if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] Main10 硬解输入探测: graph_10bit=%d => %d\n",
                by_graph, by_graph);
    return by_graph;
}

static const char *hb_scale_mode(void)
{
    const char *e = getenv("OES_HDR_SCALE");

    /* ★ 刻意不做静态缓存：getenv 代价可忽略，而缓存会让
     *   "-Dstatic= 单测构建"（static 被抹掉 ⇒ 每次调用都重置）与
     *   "运行期改环境"两条路都失真。 */
    if (e && e[0]) {
        if (!strcmp(e, "zscale") || !strcmp(e, "quality"))
            return "zscale";
        if (!strcmp(e, "fast8"))
            return "fast8";
        if (!strcmp(e, "swscale") || !strcmp(e, "fast"))
            return "swscale";
    }
    return "swscale";        /* ★ 4.8.2 新默认 */
}

/* ★ v6.6 链序开关（默认 0 = 与 v5.2.1 现网完全一致）。
 *   =1 启用"融合链序"：去掉前置 format=yuv420p，让缩放器直接吃驱动出口格式，
 *      把格式归一化与缩放合并成一趟。
 *   ⚠⚠ 实测警示（本机 4K HDR→1080p 端到端）：本机驱动出口是 **8bit NV21(NM21 平面序)**，
 *      swscale/zscale 直接吃 NV21 会落到极慢的通用路径：
 *        现网链序（先 format 归一化）20.19 s
 *        融合链序（去 format，scale 直吃 NV21）31.10 s  ← 反而慢 54%
 *      （命令行用 yuv420p10le 输入测出的"11.26s vs 13.42s"结论**对本机生产链不适用**，
 *        因为那条路径的输入是 10bit planar，不是 NV21。）
 *   ⇒ 故默认关闭，仅作实验开关保留，别再默认打开。 */
static int hb_chain_fused(void)
{
    static int e = -1;

    if (e < 0) {
        const char *v = getenv("OES_HDR_CHAIN_FUSED");

        e = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return e;
}

/* ★ v6.6：Main10 硬解输入是否允许使用 OES_HDR_SCALE 指定的缩放器。
 *   默认 0 ⇒ 维持 v5.2.0 的强制 zscale（实录：zimg NEON 读 CMA 缓冲更高效，
 *             251 帧 4K 实测 swscale 27.2s vs zscale 25.4s）。
 *   =1 允许按 OES_HDR_SCALE 选，用于 A/B 复核。 */
static int hb_m10_swscale(void)
{
    static int e = -1;

    if (e < 0) {
        const char *v = getenv("OES_HDR_M10_SWSCALE");

        e = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return e;
}

/* 把整个 filters 串按顶层 ',' 切段，处理三种目标形态。返回新分配的串或 NULL（无需改写）。 */
/*
 * ★ v1.1.3：SDR 产物的**容器标签**修正（2026-10-10）
 *   链路末端 setparams=bt709 只改 AVFrame 属性，而容器/码流里的 VUI 取自
 *   AVCodecContext。mediasrv 会按**源流**的颜色学往 AVCodecContext 里写一轮，
 *   于是 SDR 像素 + HLG 标签 ⇒ 播放器套 HDR 曲线 ⇒ 画面发灰/过亮。
 *
 * ⛔ 顺序陷阱（实测）：mediasrv 是**单进程直接调 libav\*** 的，设备上压根没有
 *   ffmpeg 子进程；且它打开编码器后立刻把 avctx 拷进 AVStream->codecpar，
 *   open2 一返回容器标签就冻结。所以真正的修点**必须在 avcodec_open2 之前**
 *   预设视频编码器颜色学（见 avcodec_open2 钩子里的详细注释）。
 *   这里的环缓冲回填只是给"之后才打开编码器"的时序留的兜底，并且
 *   只对视频编码器生效（绝不能污染解码器 ctx —— 那会让 mediasrv 误判输入
 *   不是 HDR 从而跳过色调映射）。
 * =================================================================== */
static int g_sdr_pending;

/* ★ v2.1：NEON 路径的"HDR 图登记表"。
 *
 * 旧实现（v2.0）只在全局放一个 g_tm_active 标志 + 一个 sink 指针，
 * 有两个致命问题：
 *   ① sink 指针根本抓不到 —— 实测 mediasrv **不是**用
 *      avfilter_graph_create_filter 建 buffersink 的
 *      （日志里只有 `create_filter: buffer name=in`），
 *      于是 g_tm_sink_ctx 恒为 NULL ⇒ 钩子永不生效 ⇒ NEON 路径退化成恒等变换
 *      （A/B 实测：产物灰度 131 == 源 131）。
 *   ② 全局标志无法区分"本任务的图"和缩略图/预览图。
 *
 * 现在改成登记表：改写出一张 HDR 图就登记一条（graph / 目标尺寸 / 时间戳），
 * buffersink 第一次来取帧时**懒绑定**到那条登记上，并要求帧尺寸与图里缩到
 * 的目标尺寸一致（误绑即解绑）。图被 avfilter_graph_free 释放时自动摘除。
 * 支持多路并发。 */
#define HB_TMREG_MAX 8
#define HB_TMREG_TTL 1800          /* 秒 */
struct hb_tmreg_s {
    void   *graph, *sink;
    int     w, h;
    int     gs;                        /* ★ v5.3：1 = 本图由 GPU 一站式缩放（帧到 sink 时是源尺寸） */
    time_t  t;
};
static struct hb_tmreg_s g_tmreg[HB_TMREG_MAX];
static void *g_last_sink_ctx;      /* 建图 API 抓到的最后一个 buffersink（可能为 NULL） */
static int g_lut_bigwarn;          /* ★ v4.8.0：大尺寸 tonemap 提示只打一次 */
static __thread void *g_cur_graph; /* 本次 parse 调用的图（线程局部，供登记用） */

static void hb_tm_register(void *graph, int w, int h, int gs)
{
    time_t now = time(NULL);
    int i, slot = -1;

    for (i = 0; i < HB_TMREG_MAX; i++) {
        if (!g_tmreg[i].graph || now - g_tmreg[i].t > HB_TMREG_TTL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {                       /* 全满 ⇒ 淘汰最旧 */
        slot = 0;
        for (i = 1; i < HB_TMREG_MAX; i++)
            if (g_tmreg[i].t < g_tmreg[slot].t)
                slot = i;
    }
    g_tmreg[slot].graph = graph;
    g_tmreg[slot].sink  = g_last_sink_ctx; /* 建图时抓到就直接绑，否则留 NULL 懒绑 */
    g_tmreg[slot].w = w;
    g_tmreg[slot].h = h;
    g_tmreg[slot].gs = gs;
    g_tmreg[slot].t = now;
    if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] HDR 图登记 slot=%d graph=%p sink=%p %dx%d%s\n",
                slot, graph, g_last_sink_ctx, w, h, gs ? "（GPU 一站式缩放）" : "");
}

/* ★ v5.3：GPU 一站式模式下「本帧命中的登记槽」（slot 下标）。
 *   hb_tm_should() 判定命中时写入，hb_tm_convert() 紧跟其后读取
 *   （同一线程、同一帧，中间无其它调用），据此取目标输出尺寸。 */
static int g_gs_slot = -1;

static int hb_gs_target(int *tw, int *th)
{
    if (g_gs_slot < 0 || g_gs_slot >= HB_TMREG_MAX)
        return 0;
    if (!g_tmreg[g_gs_slot].gs)
        return 0;
    if (g_tmreg[g_gs_slot].w <= 0 || g_tmreg[g_gs_slot].h <= 0)
        return 0;
    *tw = g_tmreg[g_gs_slot].w;
    *th = g_tmreg[g_gs_slot].h;
    return 1;
}

static int hb_tm_active_any(void)
{
    time_t now = time(NULL);
    int i;

    for (i = 0; i < HB_TMREG_MAX; i++)
        if (g_tmreg[i].graph && now - g_tmreg[i].t <= HB_TMREG_TTL)
            return 1;
    return 0;
}

/* 内容峰值亮度（nit）。0/负 = 用内核默认。可在环境里调。 */
static int hb_peak_nits(void)
{
    static int e = -1;
    if (e < 0) {
        const char *v = getenv("OES_HDR_PEAK");
        e = (v && v[0]) ? atoi(v) : 0;
        if (e < 100 || e > 10000)
            e = 0;
    }
    return e;
}

#define HB_CTX_RING	8
#define HB_CTX_MAXAGE	300	/* 秒；超过则视为已释放，避免野指针 */
static struct { void *ctx; time_t t; int is_venc; } g_ctxring[HB_CTX_RING];
static int g_ctxn;

static int hb_ctx_mark_sdr(void *avctx, const char *why)
{
    av_opt_set_int_fn set = (av_opt_set_int_fn)dlsym(RTLD_DEFAULT, "av_opt_set_int");
    static const struct { const char *n; long long v; } t[] = {
        { "color_primaries", 1 },   /* AVCOL_PRI_BT709  */
        { "color_trc",       1 },   /* AVCOL_TRC_BT709  */
        { "colorspace",      1 },   /* AVCOL_SPC_BT709  */
        { "color_range",     1 },   /* AVCOL_RANGE_MPEG */
    };
    int i, ok = 0, first_err = 0;

    if (!avctx || !set)
        return 0;
    for (i = 0; i < 4; i++) {
        int rc = set(avctx, t[i].n, t[i].v, 0);

        if (rc >= 0)
            ok++;
        else if (hb_debug())
            fprintf(stderr, "[oes_hdr_fix] WARN %s: set %s -> rc=%d\n",
                    why, t[i].n, rc), first_err = rc;
    }
    (void)first_err;
    return ok;          /* ★ 返回实际写入项数（0..4）；调用处用 ">0" 判成败 */
}

static int hb_apply_sdr(void *avctx)
{
    return hb_ctx_mark_sdr(avctx, "回填");
}

void hb_retag_recent(void)
{
    time_t now = time(NULL);
    int i, done = 0;

    for (i = 0; i < HB_CTX_RING; i++) {
        void *c = g_ctxring[i].ctx;

        /* ★ 只对视频编码器回填：解码器 ctx 若被改成 bt709，
         *   mediasrv 可能据此认为源是 SDR 从而跳过色调映射 —— 那是灾难级误判。 */
        if (!c || !g_ctxring[i].is_venc)
            continue;
        if (now - g_ctxring[i].t > HB_CTX_MAXAGE)
            continue;
        if (hb_apply_sdr(c))
            done++;
    }
    if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] 回填了 %d 个视频编码器上下文的颜色学\n", done);
}

void hb_ctx_add(void *avctx, int is_venc)
{
    g_ctxring[g_ctxn % HB_CTX_RING].ctx = avctx;
    g_ctxring[g_ctxn % HB_CTX_RING].t = time(NULL);
    g_ctxring[g_ctxn % HB_CTX_RING].is_venc = is_venc;
    g_ctxn++;
}

static char *hdr_rewrite(const char *filters, int use_tmx) {
    if (!filters || !strstr(filters, "opencl")) return NULL;

    /* ★★★ v1.1.5 安全守卫（2026-10-11，第三方 PGS 场景实测缺陷）★★★
     *
     * 含 label（'['）或图分隔（';'）⇒ 是"带标签的多输入图"，
     * 原按 ',' 切段的逻辑会把 [0:4] 标签切坏、把多链粘成一段
     * （详见文件上方 graph_is_complex 的注释）。
     *
     * ⇒ 直接放弃改写，让 mediasrv 走**原始 OpenCL 链**。
     *   在这类平台上原链会因缺 OpenCL 而失败，但那**本来就是**没打
     *   我们这个补丁时的行为，属于"回到基线"，而不是"我们把它搞坏"。
     *   宁可 HDR 色调映射不生效，也绝不能让播放/转码直接报错挂掉。
     *
     * ★ v2.2（4.8.2）变更：本函数**只处理单链**，遇到复杂图**无条件**返回
     *   NULL；带 label 的多链图改由 hdr_rewrite_complex() 逐链处理
     *   （见其文档）。原来的 OES_HDR_LABEL_GUARD=0 已不再让本函数硬闯
     *   复杂图 —— 那条路径实际上会把 label 与链首 setparams 一起丢掉，
     *   是坏的（之所以没暴露，正因为守卫一直在生效）。
     *
     * 关闭守卫：OES_HDR_LABEL_GUARD=0（仅供调试，生产勿关） */
    if (graph_is_complex(filters)) {
        if (hb_debug())
            fprintf(stderr,
                    "[oes_hdr_fix] 单链改写器跳过：检测到 label/多链（复杂图）。orig=%s\n",
                    filters);
        return NULL;
    }

    /* ★ 另一类"GPU 帧语义"滤镜：overlay_opencl / hwmap 等。
     *   即便没有 label，只要链里出现 overlay_opencl，把 scale_opencl 换成
     *   CPU scale 就会产出软件帧喂给 OpenCL ⇒ 协商失败 ⇒ worker 超时。
     *   ⇒ 同样放弃整体改写（除非显式允许）。 */
    if (graph_has_filter(filters, "overlay_opencl") ||
        graph_has_filter(filters, "overlay_vulkan")) {
        const char *e = getenv("OES_HDR_ALLOW_OVERLAY");

        if (!(e && e[0] == '1')) {
            if (hb_debug())
                fprintf(stderr,
                        "[oes_hdr_fix] 跳过改写：含 overlay_opencl（GPU 帧语义），"
                        "改用 CPU scale 会破链。orig=%s\n", filters);
            return NULL;
        }
    }

    /* ── 形态 1：HDR 全链
     *   [setparams=...,]format=p010le,hwupload,tonemap_opencl=<args>,scale_opencl=w=W:h=H:format=F2,hwdownload,format=F2
     *   → zscale=t=linear:npl=100,format=gbrpf32le,zscale=p=P:r=full,tonemap=tonemap=hable:desat=0,
     *     zscale=t=T:m=M:p=P:r=tv,format=F2,scale=W:H
     * ── 形态 2：仅 GPU 缩放
     *   [...,]format=F,hwupload,scale_opencl=w=W:h=H:format=F2,hwdownload,format=F2
     *   → scale=W:H:format=F2
     */
    const char *p = filters;
    const char *se;
    char out[HB_MAX];
    size_t olen = 0;
    int changed = 0;
    int tonemap_done = 0;

    /* 参数暂存 */
    char tm_t[64]  = "hable";
    char tm_m[32]  = "bt709";
    char tm_p[32]  = "bt709";
    char tm_tf[32] = "bt709";
    char sc_w[16] = "0", sc_h[16] = "0", sc_f[32] = "nv12";
    char hw_dl_f[32] = "";
    int have_tonemap = 0, have_scale_opencl = 0;

    /* 第一遍：收集 tonemap_opencl / scale_opencl 参数 */
    {
        const char *q = filters; const char *qe;
        while ((q = next_seg(q, &qe)) != NULL) {
            if (seg_is(q, qe, "tonemap_opencl")) {
                have_tonemap = 1;
                const char *v;
                if ((v = seg_find_value(q, qe - q, "transfer")))  copy_val(v, tm_tf, sizeof tm_tf);
                if ((v = seg_find_value(q, qe - q, "matrix")))    copy_val(v, tm_m,  sizeof tm_m);
                if ((v = seg_find_value(q, qe - q, "primaries"))) copy_val(v, tm_p,  sizeof tm_p);
                if ((v = seg_find_value(q, qe - q, "tonemap")))   copy_val(v, tm_t,  sizeof tm_t);
            } else if (seg_is(q, qe, "scale_opencl")) {
                have_scale_opencl = 1;
                const char *v;
                if ((v = seg_find_value(q, qe - q, "w")))      copy_val(v, sc_w, sizeof sc_w);
                if ((v = seg_find_value(q, qe - q, "h")))      copy_val(v, sc_h, sizeof sc_h);
                if ((v = seg_find_value(q, qe - q, "format"))) copy_val(v, sc_f, sizeof sc_f);
            } else if (seg_is(q, qe, "hwdownload")) {
                const char *v = seg_find_value(q, qe - q, "format");
                if (v) copy_val(v, hw_dl_f, sizeof hw_dl_f);
            }
            q = qe;
        }
    }
    if (!have_tonemap && !have_scale_opencl) return NULL;

    /* 输出格式：优先 hwdownload 的 format，其次 scale_opencl 的 format */
    char out_f[32];
    if (hw_dl_f[0]) snprintf(out_f, sizeof out_f, "%s", hw_dl_f);
    else            snprintf(out_f, sizeof out_f, "%s", sc_f);

    /* ★ v2.0：解析链首 setparams 的源 transfer，判断是不是 PQ（smpte2084）。
     *   自研内核目前只实现 PQ 曲线；HLG(arib-std-b67) 等一律降级回 tonemapx，
     *   以免用错曲线导致画面偏色。 */
    int tm_src_pq = 0;
    {
        const char *sp0 = strstr(filters, "setparams=");

        if (sp0) {
            const char *ct = seg_find_value(sp0, strcspn(sp0, ","), "color_trc");

            if (ct) {
                char v[32];

                copy_val(ct, v, sizeof v);
                if (strcmp(v, "smpte2084") == 0 || strcmp(v, "pq") == 0)
                    tm_src_pq = 1;
            }
        }
    }
    int engine = use_tmx;
    if (engine == 2 && !tm_src_pq) {
        if (hb_debug())
            fprintf(stderr, "[oes_hdr_fix] 源非 PQ ⇒ NEON 内核不适用，降级 tonemapx\n");
        engine = tmx_available() ? 1 : 0;
    }
    if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] engine=%d src_pq=%d\n", engine, tm_src_pq);

    /* ★★★ 必须保留/补回 setparams！
     * 实测（2026-10-08 18:0x）：mediasrv 的帧来自 **硬解**(hevc_v4l2m2m)，
     * 硬件解码路径**不传递 HDR 色彩元数据** ⇒ zscale 拿到的 primaries/trc 是"未知"
     * ⇒ `code 3074: no path between colorspaces` ⇒ -542398533(-ENOENT 类)。
     * 原始 mediasrv 串开头的 setparams 正是为 zscale 提供输入色彩空间之用，
     * 改写时若丢掉它，链就会在 zscale 处挂掉。
     * 复现实验：无 setparams ⇒ 失败；加 setparams ⇒ 成功出帧。 */
    const char *sp = strstr(filters, "setparams=");
    /* ★ v1.1.5：仅当 setparams 前面**没有 label**（'['）时才搬到链首。
     *   若它紧跟在 '[' 之后（如 "[0:4]setparams=..."），搬走会丢标签 ⇒
     *   保留原地、不搬。 */
    if (sp && !(sp > filters && sp[-1] == ']')) {
        const char *spe = sp;
        while (*spe && *spe != ',') spe++;
        olen += snprintf(out + olen, HB_MAX - olen, "%.*s,", (int)(spe - sp), sp);
    }

    /* 第二遍：逐段重建 */
    const char *q = filters;
    const char *qe;
    /* hwupload_seen 已废弃（v1.1.5 不再据此判断），保留变量名占位避免大改 */
    int skipped_after_hwupload = 0;
    int scale_done = 0;   /* hwupload 处已把缩小做掉了 */
    while ((q = next_seg(q, &qe)) != NULL) {
        if (seg_is(q, qe, "setparams")) { q = qe; continue; }          /* 已在链首单独输出 */
        if (seg_is(q, qe, "format") && !strncmp(q, "format=p010le", 13) && have_tonemap) {
            /* ★ v1.1.1（2026-10-10 实测）：4K 域的 yuv420p10le→p010le 打包转换
             *   高达 ~100ms/帧（无 NEON 的打包路径），是整链 5.7fps 的头号元凶。
             *   tonemapx 引擎下直接在解码器原生的 yuv420p10le 上缩放，
             *   175ms→73ms/帧（2.4×）；zscale(zimg,NEON) 做缩放再省 ~20%。
             *   zscale 兜底引擎保留 p010le（旧行为不动）。 */
            if (engine == 0)
                olen += snprintf(out + olen, HB_MAX - olen, "format=p010le,");
            changed = 1; q = qe; continue;
        }
        if (seg_is(q, qe, "hwupload")) {
            /* 丢弃 hwupload，改插 CPU 还原链。
             * ★★ 性能关键（2026-10-08 18:07 血泪）：`gbrpf32le` 是每像素 16 字节，
             *   4K 一帧就是 132 MB；若在 4K 上做 tonemap，A311D 会被压到
             *   load 8+ 并把整机拖死（实测导致设备重启一次）。
             *   ⇒ **必须先 scale 到目标尺寸，再做 tonemap**。像素量从 8.3M 降到
             *     34 万（1080p 的 1/8，缩略图 640x360 的 1/66），负载降 1~2 个数量级。
             *   色差代价：缩小发生在 gamma 空间（非最优），但缩略图用途完全可接受。 */
            if (have_tonemap && !tonemap_done) {
                const char *pfmt = out_f[0] ? out_f : "nv12";
                /* ★★★ 性能护栏：必须在 tonemap 之前降采样。
                 *   gbrpf32le 16B/px（4K 帧 132MB）；tonemapx 虽是 SIMD，输入像素量
                 *   仍直接决定吞吐（1080p 45fps / 720p 67fps）。
                 *   cap_h 默认 1080（OES_HDR_MAX_H 覆盖；0 = 不限制）。
                 * ★ v1.1 目标尺寸处理（tonemapx 引擎）：
                 *   mediasrv 的目标 W:H 就是最终输出尺寸，正常 ≤ cap_h ⇒
                 *   **直接缩到目标尺寸**再 tonemap（旧代码在目标 ≤ cap_h 时不缩，
                 *   4K 源 + 720p 目标时 tonemap 会跑在 4K 上，是 5m46s 0 帧的元凶之一）。
                 *   目标 > cap_h 时先缩到 cap 上限做 tonemap，tonemap 后再补一次
                 *   nv12 域的 scale 到目标（nv12 缩放是 SIMD 快路径）。 */
                int cap_h = 1080;
                { const char *e = getenv("OES_HDR_MAX_H");
                  if (e && e[0]) cap_h = atoi(e); }
                int w = atoi(sc_w), h = atoi(sc_h);
                int tw = w, th = h;
                if (cap_h > 0 && h > cap_h) {
                    tw = (int)((double)w * cap_h / h + 0.5);
                    th = cap_h;
                    tw &= ~1; th &= ~1;   /* 偶数，编码器要求 */
                }
                int need_scale = (w > 0 && h > 0);

                if (engine == 2) {
                    /* ---- 引擎 C（★v2.1；v4.8.0 修正尺寸语义）：自研 3D LUT 内核 ----
                     * 图里只做缩放，不做色调映射；真正的 PQ->BT.709 + 2020->709
                     * 由 buffersink 钩子调用 oes_lut3d 在**目标尺寸**上完成。
                     *
                     * ★ 为什么图末输出 nv12 而不是 yuv420p10le（v2.1 修正）：
                     *   ① 硬解驱动只交付 8bit（见 oes_vdec_fix.c 的结论），
                     *      图里升到 10bit 再降回 8bit 是纯浪费、还会引入 ±1 抖动；
                     *   ② mediasrv 给 buffersink 加了 nv12 约束（实测
                     *      `sink帧 fmt=23(nv12)`），末端那条 10bit 链根本留不住；
                     *   ③ 帧里的数值仍是 PQ/BT.2020 编码（setparams 只改标签），
                     *      ⇒ 8bit 输入对我们的内核完全够用。
                     *
                     * ★★★ v4.8.0 修正：本引擎**不再用 OES_HDR_MAX_H 压缩输出尺寸** ★★★
                     *   旧代码把目标压到 cap_h（默认 1080）再 tonemap，却**漏了**
                     *   engine==1 那句"tonemap 后补 scale 回目标"，后果是：
                     *       4K HDR 源 + 目标 4K   ⇒   实际输出变成 1080p
                     *   （sink 钩子的命中条件是"帧尺寸 == 登记尺寸"，它拿到的就是被
                     *     压过的尺寸 ⇒ 既不报错、也永远回不到目标分辨率）= 输出分辨率错误。
                     *   而 cap_h 存在的理由 —— `gbrpf32le` 16B/px（4K 单帧 132MB）——
                     *   **只适用于** zscale(engine 0) 与 tonemapx(engine 1)：
                     *   本引擎的 tonemap 在 buffersink 钩子里对 **nv12 8bit** 做，
                     *   完全没有那条 float32 链。
                     *   口径：**目标多大就在多大上 tonemap，正确性优先**。
                     *   ⇒ OES_HDR_MAX_H 从此只对 engine 0/1 生效；
                     *     要压 CPU 负载请用 OES_HDR_LUT_THREADS（默认 2）。 */
                    const char *sm = hb_scale_mode();
                    /* ★ v5.2.0 的历史决策（v6.6 经端到端复核，仍然成立）：
                     *   Main10 硬解输入 = 8bit NV21。本机实测
                     *     swscale 直接吃该格式 27.2s vs zscale 25.4s（251 帧 4K）
                     *   ⇒ 归一化为 planar（yuv420p）后由 zscale 缩放最优。
                     *   要 A/B 复核缩放器用 OES_HDR_M10_SWSCALE=1（放开强制）。 */
                    int m10hw = hw_main10_input(filters);
                    if (m10hw && !hb_m10_swscale())
                        sm = "zscale";

                    /* ★★★ v5.3：GPU 一站式（缩放 + 色调映射一趟完成）
                     *   图里**不插** format=yuv420p 与 scale/zscale，只留 format=nv12
                     *   兜住 buffersink 的格式约束；真正的缩放与 tonemap 由
                     *   hb_tm_convert 用 GPU 融合内核完成（输出尺寸见登记）。
                     *   实测（251 帧 4K→1080p）：CPU 的 format+zscale ≈28ms/帧
                     *   → 只剩一次 nv21→nv12 交换；GPU 侧 ≈10ms/帧，与原来的
                     *   tonemap 耗时基本相同 ⇒ 缩放等于免费。 */
                    int gs_on = 0;
                    if (need_scale && hb_gpuscale() && oes_lut3d_gpu_probe() == 0) {
                        olen += snprintf(out + olen, HB_MAX - olen, "format=nv12,");
                        gs_on = 1;
                    } else if (!strcmp(sm, "fast8")) {
                        /* ★ 先 10→8bit 再缩：swscale 的 8bit 路径最便宜。
                         *   代价：PQ 暗部有效精度 10bit → 8bit（暗场可能轻微分层）。 */
                        if (m10hw)
                            olen += snprintf(out + olen, HB_MAX - olen, "format=yuv420p,");
                        else
                            olen += snprintf(out + olen, HB_MAX - olen, "format=nv12,");
                        if (need_scale)
                            olen += snprintf(out + olen, HB_MAX - olen,
                                             "scale=%d:%d,", w, h);
                    } else if (!hb_chain_fused()) {
                        /* ---- 现网链序（v4.8.x 起的最优顺序，v6.6 端到端复核仍最优）----
                         *   先在**全帧**上把驱动出口的 NV21(NM21) 归一化为 planar
                         *   yuv420p，再由 zscale 缩放，末尾 format=nv12 兜住 sink 约束。
                         *   看起来"多做了全帧转换"，但本机 swscale/zscale 读 NV21
                         *   会走极慢通用路径，先归一化反而最快（20.19s 实测）。 */
                        if (m10hw)
                            olen += snprintf(out + olen, HB_MAX - olen, "format=yuv420p,");
                        if (need_scale) {
                            if (!strcmp(sm, "swscale"))
                                olen += snprintf(out + olen, HB_MAX - olen,
                                                 "scale=%d:%d,", w, h);
                            else
                                olen += snprintf(out + olen, HB_MAX - olen,
                                                 "zscale=%d:%d,", w, h);
                        }
                        olen += snprintf(out + olen, HB_MAX - olen, "format=nv12,");
                    } else {
                        /* ---- 实验：融合链序（OES_HDR_CHAIN_FUSED=1）----
                         *   去掉前置 format=yuv420p，让缩放器直接吃 NV21 并一趟输出
                         *   nv12。**本机实测为负优化**（端到端 20.19s → 31.10s），
                         *   仅在需要复核其它输入格式/其它 SoC 时打开。 */
                        if (need_scale) {
                            if (!strcmp(sm, "zscale"))
                                olen += snprintf(out + olen, HB_MAX - olen,
                                                 "zscale=%d:%d,", w, h);
                            else
                                olen += snprintf(out + olen, HB_MAX - olen,
                                                 "scale=%d:%d,", w, h);
                        }
                        olen += snprintf(out + olen, HB_MAX - olen, "format=nv12,");
                    }
                    hb_tm_register(g_cur_graph, w, h, gs_on);
                    if (cap_h > 0 && h > cap_h && !g_lut_bigwarn) {
                        g_lut_bigwarn = 1;
                        fprintf(stderr,
                                "[oes_hdr_fix] 提示：HDR tonemap 将在 %dx%d 上进行"
                                "（超过 OES_HDR_MAX_H=%d；3D LUT 引擎不做降采样保护，"
                                "CPU 负载与目标尺寸成正比，可用 OES_HDR_LUT_THREADS 调整）\n",
                                w, h, cap_h);
                    }
                    tonemap_done = 1;   /* 末端仍补 setparams=bt709 标签 */
                    scale_done = 1;
                } else if (engine == 1) {
                    /* ---- 引擎 A：tonemapx（单滤镜完成 transfer+matrix+primaries+range+format）----
                     * ★ 预缩放实现见 hb_scale_mode()。4.8.2 默认 swscale
                     *   （实测 zscale 的 10bit 路径在 1080p→720p 下慢 4 倍）。
                     *   引擎 1 的 tonemapx 需要 10bit 输入，故 fast8 在此
                     *   降级为 swscale（不做 8bit 域缩放）。 */
                    if (need_scale) {
                        if (!strcmp(hb_scale_mode(), "zscale"))
                            olen += snprintf(out + olen, HB_MAX - olen,
                                             "zscale=%d:%d,", tw, th);
                        else
                            olen += snprintf(out + olen, HB_MAX - olen,
                                             "scale=%d:%d,", tw, th);
                    }
                    olen += snprintf(out + olen, HB_MAX - olen,
                        "tonemapx=tonemap=%s:t=%s:m=%s:p=%s:r=tv:format=%s,",
                        hb_env_str("OES_HDR_TONEMAP", "bt2390"),
                        tm_tf, tm_m, tm_p, pfmt);
                    /* 目标 > cap 上限时，tonemap 后补齐到目标（nv12 域，便宜） */
                    if (need_scale && (tw != w || th != h))
                        olen += snprintf(out + olen, HB_MAX - olen,
                                         "scale=%d:%d:flags=bilinear,", w, h);
                    tonemap_done = 1;
                    scale_done = 1;
                } else {
                    /* ---- 引擎 B：zscale+tonemap（v1.0 旧链，兜底保留）---- */
                    if (need_scale && cap_h > 0 && h > cap_h)
                        olen += snprintf(out + olen, HB_MAX - olen,
                                         "scale=%d:%d:flags=bilinear,format=%s,", tw, th, pfmt);
                    olen += snprintf(out + olen, HB_MAX - olen,
                        "zscale=t=linear:npl=100,format=gbrpf32le,"
                        "zscale=p=%s,"
                        "tonemap=tonemap=%s:desat=0,"
                        "zscale=p=%s:t=%s:m=%s:r=tv,",
                        tm_p, tm_t, tm_p, tm_tf, tm_m);
                    tonemap_done = 1;
                    scale_done = 1;
                }
            }
            changed = 1; q = qe; continue;
        }
        if (seg_is(q, qe, "tonemap_opencl")) { q = qe; continue; }      /* 已由 CPU 链替代 */
        if (seg_is(q, qe, "scale_opencl")) {
            /* GPU 缩放 → CPU 缩放。
             * ★ 本机 libavfilter 的 scale 滤镜**不认识 format= 选项**（ffmpeg 5.x 老接口），
             *   必须追加独立的 format 滤镜。
             * ★ 若前面（hwupload 处）已经把缩小做掉了，这里就不能重复缩放，
             *   只补一个 format 保证硬编器拿到 nv12/p010le。 */
            const char *fmt = out_f[0] ? out_f : "nv12";
            if (scale_done) {
                /* tonemapx 的 :format= 已内置输出像素格式；NEON 路径由钩子换格式 */
                if (engine == 0)
                    olen += snprintf(out + olen, HB_MAX - olen, "format=%s,", fmt);
            } else {
                olen += snprintf(out + olen, HB_MAX - olen,
                                 "scale=%s:%s,format=%s,", sc_w, sc_h, fmt);
            }
            changed = 1; q = qe; continue;
        }
        if (seg_is(q, qe, "hwdownload")) { q = qe; skipped_after_hwupload = 1; continue; }
        if (skipped_after_hwupload && seg_is(q, qe, "format")) {
            /* 跟 in hwdownload 后面的 format=F2 —— 若链路没有 scale 段，需要补出来 */
            if (!have_scale_opencl && out_f[0]) {
                olen += snprintf(out + olen, HB_MAX - olen, "format=%s,", out_f);
                changed = 1;
            }
            q = qe; continue;
        }
        /* 其它段原样保留；但 hwdownload 后的 format 在 tonemapx 内已输出过，跳过去重 */
        if (skipped_after_hwupload && scale_done && seg_is(q, qe, "format")) { q = qe; continue; }
        olen += snprintf(out + olen, HB_MAX - olen, "%.*s,", (int)(qe - q), q);
        q = qe;
    }
    (void)p; (void)se;
    if (!changed) return NULL;
    if (olen && out[olen - 1] == ',') out[--olen] = 0;

    /* ★★ v1.1.2（2026-10-10）：SDR 产物的颜色标签修正。
     *   实测 addTranscodingTask 产物被标成 bt2020nc/bt2020/arib-std-b67（HLG），
     *   而像素早已是 tonemap 过的 bt709 SDR ⇒ 播放器按 HLG 曲线解读 SDR 数值，
     *   画面必然偏灰/偏亮失真。
     *   根因：输出流的颜色元数据取自链路末端帧属性，tonemapx **不写** frame->color_*，
     *   于是链首那组 setparams(bt2020/hlg) 一路透传进了封装器。
     *   修法：链路末端显式补一组 bt709/tv 的 setparams。
     *   ★ A/B 实证（tonemapx 后分别挂 setparams=bt709 / bt2020）：容器标签严格跟随，
     *     bt709 ⇔ bt709，bt2020 ⇔ bt2020nc/bt2020/arib-std-b67。
     *   关闭开关：OES_HDR_TAGSDR=0
     */
    {
        const char *e = getenv("OES_HDR_TAGSDR");
        if (tonemap_done && !(e && e[0] == '0') && olen < HB_MAX - 1) {
            size_t rem = HB_MAX - olen - 1;
            int n = snprintf(out + olen, rem,
                             ",setparams=color_primaries=bt709:color_trc=bt709"
                             ":colorspace=bt709:range=tv");
            if (n > 0 && (size_t)n < rem) {
                olen += (size_t)n;
                g_sdr_pending = 1;
                hb_retag_recent();   /* ★ 立刻回填本次任务已打开的上下文 */
                if (hb_debug())
                    fprintf(stderr, "[oes_hdr_fix] SDR 标签已置位\n");
            }
        }
    }
    out[olen] = 0;

    if (hb_debug()) {
        fprintf(stderr, "[oes_hdr_fix] ORIG: %s\n", filters);
        fprintf(stderr, "[oes_hdr_fix] NEW : %s\n", out);
    }
    return strdup(out);
}

/* ===================================================================
 * ★ v2.2（4.8.2）：复杂图（带 label / 多链）链级改写
 *
 * 【为什么必须做】
 *   v1.1.5 的取舍是"复杂图一律放弃改写"。但 mediasrv 在
 *   **HDR + PGS 图形字幕**场景下必然传带 label 的多链图，而放弃改写后，
 *   原链里的 tonemap_opencl / overlay_opencl 在本机根本不工作
 *   （实测报 `Unsupported input format: yuv444p10msble`，
 *    随后 avfilter_graph_config error / errno -38，客户端提示"硬件转码不可用"）。
 *   ⇒ 用户拿到的是"完全不能转码"，比"色调映射不完美"糟得多。
 *
 * 【怎么做】按 ';' 拆成若干条链，逐链改写后重新拼装：
 *   ① 视频链（链体含 tonemap_opencl）：
 *      **剥掉前导 [0:4] 与尾随 [hd0] 标签**，把纯链体交给已验证的单链
 *      改写器 hdr_rewrite()，再把两组标签原样贴回 —— 缩放/色调映射/末端
 *      setparams 规则全部复用，不在复杂图里另写一套。
 *   ② 其它链（PGS 字幕链、叠加链）：只做"去 OpenCL 化"：
 *        scale_opencl   → scale    （丢掉 CPU scale 不认的 format 选项）
 *        overlay_opencl → overlay  （丢掉 CPU overlay 不认的 w/h 选项）
 *        scale_vulkan / overlay_vulkan 同理
 *        hwupload / hwdownload     → 整段删除
 *   ③ **严格校验**：拼好的串里若仍残留 *_opencl / hwupload / hwdownload，
 *      说明碰到了没覆盖的形态 ⇒ **整体放弃**（返回 NULL），
 *      让 mediasrv 原样使用它自己的链（= 与没打本补丁时完全一致）。
 *      "宁可不做，不能做错"这条底线在这里同样成立。
 *
 * 开关：OES_HDR_PGS=0 关闭本路径（默认启用）；
 *       OES_HDR_LABEL_GUARD=0 亦关闭（沿用旧开关语义）。
 * =================================================================== */
#define HB_MAXCHAIN 8

/* 一条链的前导 label 字节数：形如 [0:4][0:5]… */
static size_t chain_lead_len(const char *s, size_t n)
{
    size_t i = 0;

    while (i < n && s[i] == '[') {
        while (i < n && s[i] != ']')
            i++;
        if (i < n)
            i++;            /* 跳过 ']' */
        else
            break;          /* 残缺 label：就此打住 */
    }
    return i;
}

/* 链体内（已跳过前导 label）第一个 '[' 的位置 = 尾随 label 起点；无则 n */
static size_t chain_tail_pos(const char *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (b[i] == '[')
            return i;
    return n;
}

/* 把段 s[0..n) 的滤镜名 oldn 换成 newn，并按 drop 列表丢掉选项。
 * 段形如：[in_labels]name=key=val:key=val[out_labels]
 * 返回 1 = 命中并已写入 dst（NUL 结尾）；0 = 该段不是 oldn / 写不下。 */
static int seg_rename(const char *s, size_t n, const char *oldn, const char *newn,
                      const char *const *drop, char *dst, size_t cap)
{
    size_t lead = chain_lead_len(s, n);
    size_t i = lead, o, nl = 0;
    char name[64];

    while (i < n && s[i] != '=' && s[i] != '[') {
        if (nl + 1 < sizeof(name))
            name[nl++] = s[i];
        i++;
    }
    name[nl] = 0;
    if (strcmp(name, oldn) != 0)
        return 0;

    if (lead + strlen(newn) + 2 >= cap)
        return 0;
    memcpy(dst, s, lead);
    o = lead;
    o += (size_t)snprintf(dst + o, cap - o, "%s", newn);

    if (i < n && s[i] == '=') {
        int first = 1;

        i++;                                    /* 跳过 '=' */
        while (i < n && s[i] != '[') {
            size_t ks = i, ke;
            char key[64];
            size_t kl = 0;
            int skip = 0, d;

            while (i < n && s[i] != ':' && s[i] != '[')
                i++;
            ke = i;
            for (size_t k = ks; k < ke; k++) {
                if (s[k] == '=')
                    break;
                if (kl + 1 < sizeof(key))
                    key[kl++] = s[k];
            }
            key[kl] = 0;
            if (drop)
                for (d = 0; drop[d]; d++)
                    if (!strcmp(key, drop[d]))
                        skip = 1;
            if (!skip && ke > ks) {
                if (o + (ke - ks) + 2 >= cap)
                    return 0;
                o += (size_t)snprintf(dst + o, cap - o, "%s%.*s",
                                      first ? "=" : ":", (int)(ke - ks), s + ks);
                first = 0;
            }
            if (i < n && s[i] == ':')
                i++;
        }
    }
    if (i < n) {                                /* 尾随 label */
        if (o + (n - i) + 1 >= cap)
            return 0;
        memcpy(dst + o, s + i, n - i);
        o += n - i;
    }
    dst[o] = 0;
    return 1;
}

/* 判断一段是不是名为 nm 的滤镜（容忍前导 label 与参数）。
 * ★ 2026-10-13：段尾可能是 '['（**尾随 label**，如 "hwupload[pg0]"），
 *   漏了这一种会让 PGS 字幕链里的 hwupload 删不掉 ⇒ 严格校验失败 ⇒ 整体放弃。 */
static int seg_is_named(const char *s, size_t n, const char *nm)
{
    size_t lead = chain_lead_len(s, n);
    size_t l = strlen(nm);
    char c;

    if (n - lead < l || memcmp(s + lead, nm, l) != 0)
        return 0;
    if (n - lead == l)
        return 1;
    c = s[lead + l];
    return (c == '=' || c == ':' || c == '[');
}

/* 处理一条链；成功返回 1，失败（调用方应整体放弃）返回 0。
 * *changed 置 1 表示确实改写过内容。 */
static int complex_chain(const char *s, size_t n, int use_tmx,
                         char *dst, size_t cap, int *changed)
{
    size_t lead = chain_lead_len(s, n);
    const char *body = s + lead;
    size_t blen = chain_tail_pos(body, n - lead);
    size_t i, o = 0;
    int has_tm = 0, has_ocl = 0, first = 1;

    for (i = 0; i + 14 <= blen; i++)
        if (!memcmp(body + i, "tonemap_opencl", 14)) {
            has_tm = 1;
            break;
        }
    for (i = 0; i + 7 <= blen; i++)
        if (!memcmp(body + i, "_opencl", 7)) {
            has_ocl = 1;
            break;
        }

    /* ① 视频链：剥标签 → 单链改写器 → 贴回标签 */
    if (has_tm) {
        char tmp[HB_MAX];
        char *rw;

        if (blen + 1 >= sizeof(tmp))
            return 0;
        memcpy(tmp, body, blen);
        tmp[blen] = 0;
        rw = hdr_rewrite(tmp, use_tmx);
        if (!rw)
            return 0;
        if (lead + strlen(rw) + (n - lead - blen) + 2 >= cap) {
            free(rw);
            return 0;
        }
        memcpy(dst, s, lead);
        o = lead;
        o += (size_t)snprintf(dst + o, cap - o, "%s", rw);
        memcpy(dst + o, s + lead + blen, n - lead - blen);
        o += n - lead - blen;
        dst[o] = 0;
        free(rw);
        *changed = 1;
        if (hb_debug())
            fprintf(stderr, "[oes_hdr_fix] 复杂图·视频链已改写\n");
        return 1;
    }

    /* ② 纯 CPU 链（无 opencl / 无 hwupload / 无 hwdownload）：原样保留
     *
     * ★★★ v2.5（2026-10-14）修：**这是 PGS 字幕转码失败的真正根因** ★★★
     *   旧代码用 `for (i = 0; i + 9 <= blen; i++)` 在链体里**裸扫**关键字。
     *   当 "hwupload" 正好贴在链体尾部时扫不到 —— 现场链：
     *       [0:3]format=yuva420p,hwupload[sub]
     *   前导 label 5 字节，chain_tail_pos 得 blen=23（'[' 在链体下标 23），
     *   而 "hwupload" 起始下标是 15，循环上界 i+9<=23 ⇒ i<=14 ⇒ **扫不到**。
     *   ⇒ 被判成"纯 CPU 链"原样返回 ⇒ hwupload 残留
     *   ⇒ hdr_rewrite_complex 的严格校验拒绝 ⇒ 整图放弃改写
     *   ⇒ mediasrv 用回原 OpenCL 链 ⇒ tonemap_opencl 报
     *      "Unsupported input format: yuv444p10msble" / avfilter_graph_config -38。
     *   （第三方 4.8.2 实测日志原话：「复杂图改写放弃（changed=1 残留=1 链数=3）」=本缺陷）
     *   现改为**按段**判断（段边界内比较滤镜名），与链体长度无关。
     */
    if (!has_ocl) {
        int hw = 0;

        for (i = 0; i < blen; ) {
            const char *ps = body + i;
            const char *pe = ps;

            while (pe < body + blen && *pe != ',')
                pe++;
            if (seg_is_named(ps, (size_t)(pe - ps), "hwupload") ||
                seg_is_named(ps, (size_t)(pe - ps), "hwdownload"))
                hw = 1;
            i = (size_t)(pe - body);
            if (i < blen && body[i] == ',')
                i++;
        }
        if (!hw) {
            if (n + 1 > cap)
                return 0;
            memcpy(dst, s, n);
            dst[n] = 0;
            return 1;
        }
    }

    /* ③ 逐段"去 OpenCL 化"
     *
     * ★★★ v2.5（2026-10-14）修：**只遍历链体 [lead, lead+blen)，链尾 label 原样保留** ★★★
     *   旧代码 for (i = lead; i < n; ) 把**链尾 label** 也当成普通段一起走，
     *   而链尾 label（如 [sub]）是**没有 ',' 分隔**、紧贴在最后一个滤镜名后面的，
     *   于是 "hwupload[sub]" 被当作一个段整段删除 ⇒ 链尾 label [sub] 一起消失
     *   ⇒ 下游引用 [sub] 的叠加链解析失败 ⇒ 滤镜图不可用。
     *   （这条即使 ② 修好了也仍会踩到，必须一并修）
     */
    if (lead + 1 > cap)
        return 0;
    memcpy(dst, s, lead);
    o = lead;
    for (i = lead; i < lead + blen; ) {
        size_t se = i;
        char buf[HB_MAX];
        int action = 0;                 /* 0=原样 1=改名 2=删除 */

        while (se < lead + blen && s[se] != ',')
            se++;
        {
            size_t sn = se - i;
            static const char *drop_sc[] = { "format", NULL };
            static const char *drop_ov[] = { "w", "h", NULL };

            if (seg_rename(s + i, sn, "scale_opencl", "scale", drop_sc,
                           buf, sizeof(buf)) ||
                seg_rename(s + i, sn, "scale_vulkan", "scale", drop_sc,
                           buf, sizeof(buf)) ||
                seg_rename(s + i, sn, "overlay_opencl", "overlay", drop_ov,
                           buf, sizeof(buf)) ||
                seg_rename(s + i, sn, "overlay_vulkan", "overlay", drop_ov,
                           buf, sizeof(buf))) {
                action = 1;
                *changed = 1;
            } else if (seg_is_named(s + i, sn, "hwupload") ||
                       seg_is_named(s + i, sn, "hwdownload")) {
                action = 2;
                *changed = 1;
            } else {
                if (sn + 1 > sizeof(buf))
                    return 0;
                memcpy(buf, s + i, sn);
                buf[sn] = 0;
                action = 0;
            }
        }

        if (action != 2) {
            size_t l = strlen(buf);

            if (o + l + 2 >= cap)
                return 0;
            if (!first)
                dst[o++] = ',';
            memcpy(dst + o, buf, l);
            o += l;
            first = 0;
        }
        i = se;
        if (i < lead + blen && s[i] == ',')
            i++;
    }
    /* ★ v2.5：链尾 label（[sub] / [out0] …）原样搬回，绝不丢 */
    if (lead + blen < n) {
        if (o + (n - (lead + blen)) + 1 >= cap)
            return 0;
        memcpy(dst + o, s + lead + blen, n - (lead + blen));
        o += n - (lead + blen);
    }
    dst[o] = 0;
    return 1;
}

/* 复杂图入口：成功返回新串，否则 NULL（= 让 mediasrv 原样使用原链） */
static char *hdr_rewrite_complex(const char *filters, int use_tmx)
{
    char *out, *tmp, *p;
    size_t olen = 0;
    int changed = 0, nchain = 0;

    if (!filters)
        return NULL;
    /* ★ v2.5（2026-10-14）：不再要求整串里出现 "opencl"。
     *   PGS 场景里字幕链只有 hwupload（无 opencl），视频链才是 opencl；
     *   旧条件本意是"没有 OpenCL 就不用管"，但它会让"字幕链 hwupload 残留"
     *   这类图在进入逐链处理前就被挡掉。是否真的改动了由 `changed` 决定。 */
    { const char *e = getenv("OES_HDR_PGS");
      if (e && e[0] == '0') return NULL; }
    { const char *e = getenv("OES_HDR_LABEL_GUARD");
      if (e && e[0] == '0') return NULL; }
    if (!graph_is_complex(filters))
        return NULL;                     /* 单链交给 hdr_rewrite */

    out = (char *)malloc(HB_MAX);
    tmp = (char *)malloc(HB_MAX);
    if (!out || !tmp) { free(out); free(tmp); return NULL; }

    p = (char *)filters;
    while (*p) {
        char *e = strchr(p, ';');
        size_t n2 = e ? (size_t)(e - p) : strlen(p);

        while (n2 && (p[n2 - 1] == ' ' || p[n2 - 1] == '\t'))
            n2--;
        while (n2 && (*p == ' ' || *p == '\t')) { p++; n2--; }
        if (n2) {
            size_t l;

            if (nchain >= HB_MAXCHAIN ||
                !complex_chain(p, n2, use_tmx, tmp, HB_MAX, &changed)) {
                free(out); free(tmp);
                return NULL;
            }
            l = strlen(tmp);
            if (olen + l + 2 >= HB_MAX) { free(out); free(tmp); return NULL; }
            if (olen) out[olen++] = ';';
            memcpy(out + olen, tmp, l);
            olen += l;
            nchain++;
        }
        if (!e)
            break;
        p = e + 1;
    }
    out[olen] = 0;

    if (!changed || strstr(out, "_opencl") ||
        strstr(out, "hwupload") || strstr(out, "hwdownload")) {
        if (hb_debug())
            fprintf(stderr,
                    "[oes_hdr_fix] 复杂图改写放弃（changed=%d 残留=%d 链数=%d）\n",
                    changed,
                    !!(strstr(out, "_opencl") || strstr(out, "hwupload") ||
                       strstr(out, "hwdownload")), nchain);
        free(out); free(tmp);
        return NULL;
    }
    if (hb_debug()) {
        fprintf(stderr, "[oes_hdr_fix] 复杂图 ORIG: %s\n", filters);
        fprintf(stderr, "[oes_hdr_fix] 复杂图 NEW : %s\n", out);
    }
    free(tmp);
    return out;
}

/* 统一入口：先单链，再复杂图 */
static char *hb_rewrite_dispatch(const char *filters, int use_tmx)
{
    char *r = hdr_rewrite(filters, use_tmx);

    if (r)
        return r;
    return hdr_rewrite_complex(filters, use_tmx);
}

/* ---------- hooks ---------- */

typedef int (*parse_ptr_fn)(void *graph, const char *filters,
                            void *inputs, void *outputs, void *log_ctx);
typedef int (*parse2_fn)(const char *filters, void *graph, void *inputs, void *outputs);
typedef int (*parse_fn)(void *graph, const char *filters,
                        void *inputs, void *outputs, void *log_ctx);
typedef int (*config_fn)(void *graph, void *log_ctx);

static parse_ptr_fn real_parse_ptr;
static parse2_fn     real_parse2;
static parse_fn      real_parse;
static config_fn     real_config;
/* ffmpeg 7+ 新段式解析 API（ffmpeg CLI 已迁移；补钩子以覆盖新调用方） */
typedef int (*seg_parse_fn)(void *graph, const char *filters, int flags, void **seg);
static seg_parse_fn real_seg_parse;

int avfilter_graph_parse_ptr(void *graph, const char *filters,
                             void *inputs, void *outputs, void *log_ctx) {
    if (!real_parse_ptr)
        real_parse_ptr = (parse_ptr_fn)dlsym(RTLD_NEXT, "avfilter_graph_parse_ptr");
    char *nf = NULL;
    g_cur_graph = graph;                 /* 供 hb_tm_register 登记本任务的图 */
    if (hb_enabled()) nf = hb_rewrite_dispatch(filters, hb_use_tmx());
    int r = real_parse_ptr(graph, nf ? nf : filters, inputs, outputs, log_ctx);
    free(nf);
    return r;
}

int avfilter_graph_parse2(const char *filters, void *graph, void *inputs, void *outputs) {
    if (!real_parse2) real_parse2 = (parse2_fn)dlsym(RTLD_NEXT, "avfilter_graph_parse2");
    char *nf = NULL;
    g_cur_graph = graph;
    if (hb_enabled()) nf = hb_rewrite_dispatch(filters, hb_use_tmx());
    int r = real_parse2(nf ? nf : filters, graph, inputs, outputs);
    free(nf);
    return r;
}

int avfilter_graph_parse(void *graph, const char *filters,
                         void *inputs, void *outputs, void *log_ctx) {
    if (!real_parse) real_parse = (parse_fn)dlsym(RTLD_NEXT, "avfilter_graph_parse");
    char *nf = NULL;
    g_cur_graph = graph;
    if (hb_enabled()) nf = hb_rewrite_dispatch(filters, hb_use_tmx());
    int r = real_parse(graph, nf ? nf : filters, inputs, outputs, log_ctx);
    free(nf);
    return r;
}

int avfilter_graph_config(void *graph, void *log_ctx) {
    if (!real_config) real_config = (config_fn)dlsym(RTLD_NEXT, "avfilter_graph_config");
    int r = real_config(graph, log_ctx);
    if (r < 0 && hb_debug())
        fprintf(stderr, "[oes_hdr_fix] avfilter_graph_config rc=%d\n", r);
    return r;
}

int avfilter_graph_segment_parse(void *graph, const char *filters, int flags, void **seg) {
    if (!real_seg_parse)
        real_seg_parse = (seg_parse_fn)dlsym(RTLD_NEXT, "avfilter_graph_segment_parse");
    char *nf = NULL;
    g_cur_graph = graph;
    if (hb_enabled()) nf = hb_rewrite_dispatch(filters, hb_use_tmx());
    return real_seg_parse(graph, nf ? nf : filters, flags, seg);
}

/* ===================================================================
 * v1.1.3：修正输出流颜色学
 *
 * 为什么需要：链路末端 setparams=bt709 只作用在 AVFrame 上，而容器/码流里的
 * VUI 取自 AVCodecContext。mediasrv 建完滤镜图后会按**源流**的颜色学回填
 * AVCodecContext（这是它为 HDR 直通做的保留），于是
 *   SDR 像素 + HLG 标签  ⇒  播放器套 HDR 曲线 ⇒ 画面发灰/过亮。
 *
 * 实现方式刻意用 AVOptions（av_opt_set_int）而不是直接写结构体成员，
 * 避免依赖 AVCodecContext 的字段偏移，跨 ffmpeg 版本都稳。
 * 取值：bt709=1（primaries/trc/space 同值），tv(MPEG limit range)=1。
 * =================================================================== */
static avcodec_open2_fn real_avcodec_open2;
static avcodec_is_encoder_fn real_codec_is_encoder;

/*
 * 最小 AVCodec 头：只用前 3 个成员（几十个 ffmpeg 大版本、各家补丁都没变过）。
 * 结构体兜底是为了拿 number = AVMEDIA_TYPE_VIDEO(0)，先看 name 是否像真 codec 名。
 */
struct min_codec { const char *name; const char *long_name; int type; };

/*
 * name 合法性自检：若 AVCodec 布局被改过，name 位置会读出一串不可打印字节。
 * 这时宁可跳过硬去预设（失败模式 = 不改），也不要乱写别人的内存。
 * 注意：我们只读第一字段，绝不写。
 */
static int codec_name_sane(const void *codec)
{
    const char *n;
    size_t l;

    if (!codec)
        return 0;
    n = ((const struct min_codec *)codec)->name;
    if (!n)
        return 0;
    l = strnlen(n, 32);
    if (l < 2 || l >= 32)
        return 0;
    for (size_t i = 0; i < l; i++)
        if (!isprint((unsigned char)n[i]))
            return 0;
    return 1;
}

int avcodec_open2(void *avctx, const void *codec, void **opts) {
    if (!real_avcodec_open2)
        real_avcodec_open2 = (avcodec_open2_fn)dlsym(RTLD_NEXT, "avcodec_open2");
    if (!real_codec_is_encoder)
        real_codec_is_encoder =
            (avcodec_is_encoder_fn)dlsym(RTLD_NEXT, "av_codec_is_encoder");

    /*
     * ★★ open2 之前预设视频编码器颜色学 = SDR(bt709/tv)
     *
     * 为什么必须"之前"而不是"之后"（2026-10-10 实测，v1.1.3 失败的根因）：
     *   mediasrv 是**单进程直接调 libav**\* 的（设备上根本没有 ffmpeg 子进程），
     *   它打开编码器后立刻把 avctx 拷进 AVStream->codecpar，
     *   再由 mov 复用器写进 colr box。也就是说 **open2 一返回，容器标签就冻了**。
     *   而我们的滤镜改写发生在更晚的首帧阶段 ⇒ 事后回填 100% 无效
     *   （v1.1.3 日志可见"回填了 6 个上下文"，产物却仍是 arib-std-b67）。
     *
     * 为什么可以无条件预设：本 shim 存在的唯一目的是把 HDR 流水线降为 SDR 输出，
     *   而 bt709/tv 正是 tonemapx 那一段的输出属性；SDR 源经此默认亦是 bt709。
     *   HDR 直通不经过编码器（走 streamcopy），不受影响。
     *   OES_HDR_FORCE709=0 可关掉本步保险丝。
     */
    int preset = 0;
    static int n_open;
    const char *nm = "-";
    int r;

    if (hb_enabled() && codec && codec_name_sane(codec) &&
        (!real_codec_is_encoder || real_codec_is_encoder(codec)) &&
        ((const struct min_codec *)codec)->type == 0) {   /* AVMEDIA_TYPE_VIDEO */
        const char *f = getenv("OES_HDR_FORCE709");

        nm = ((const struct min_codec *)codec)->name;
        if (!f || f[0] != '0') {
            if (hb_ctx_mark_sdr(avctx, "open2预设") > 0)
                preset = 1;
            if (hb_debug())
                fprintf(stderr, "[oes_hdr_fix] 视频编码器 %s 已预设 bt709/tv\n", nm);
        }
    }

    r = real_avcodec_open2(avctx, codec, opts);
    n_open++;

    /*
     * 之后再来一次：有些驱动会在 init 里回填自己的默认色度值（保守起见再压一次）。
     */
    if (preset)
        hb_ctx_mark_sdr(avctx, "open2后复压");

    hb_ctx_add(avctx, preset > 0);   /* 记住指针：改写时可能需要回填 */
    if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] avcodec_open2 #%d avctx=%p codec=%s rc=%d "
                        "preset=%d pending=%d\n",
                n_open, avctx, nm, r, preset, g_sdr_pending);

    if (r >= 0 && g_sdr_pending) {
        g_sdr_pending = 0;
        if (hb_apply_sdr(avctx) && hb_debug())
            fprintf(stderr, "[oes_hdr_fix] 编码器颜色学已改写为 bt709/tv\n");
    }
    return r;
}

/* ===================================================================
 * ★ v2.0（2026-10-12）：自研 NEON 内核接入点
 *
 * 图被改写成：... ,zscale=tw:th,format=yuv420p10le,setparams=bt709
 * ⇒ buffersink 产出的是"还没做色调映射"的 10bit SDR 帧。
 *
 * 我们在 av_buffersink_get_frame 返回前，用 oes_tm 把这帧转成 8bit NV12，
 * 然后 av_frame_unref + av_frame_move_ref 就地替换原帧 ——
 * mediasrv 拿到的还是同一个 AVFrame 指针，只是内容已换成它要的 SDR nv12。
 *
 * 只用 libavutil 的公开导出符号（av_frame_*、av_get_pix_fmt*），
 * 不依赖任何内部 ABI；帧结构只读前 7 个字段（libavutil 全大版本稳定）。
 * =================================================================== */

struct tm_frame_min {
    unsigned char  *data[8];
    int             linesize[8];
    unsigned char **extended_data;
    int             width;
    int             height;
    int             nb_samples;
    int             format;
};

typedef void *(*tm_alloc_fn)(void);
typedef void  (*tm_free_fn)(void **);
typedef int   (*tm_getbuf_fn)(void *, int);
typedef void  (*tm_unref_fn)(void *);
typedef void  (*tm_moveref_fn)(void *, void *);
typedef int   (*tm_copyprops_fn)(void *, const void *);
typedef const char *(*tm_pixname_fn)(int);
typedef int   (*tm_pixfmt_fn)(const char *);

static tm_alloc_fn     tm_alloc;
static tm_free_fn      tm_free;
static tm_getbuf_fn    tm_getbuf;
static tm_unref_fn     tm_unref;
static tm_moveref_fn   tm_moveref;
static tm_copyprops_fn tm_copyprops;
static tm_pixname_fn   tm_pixname;
static tm_pixfmt_fn    tm_pixfmt;
static int             tm_sym_state;      /* 0=未查 1=OK -1=缺 */
static unsigned long   tm_frames_done;
static unsigned long   tm_gpu_frames;      /* ★ v2.6：其中走 GPU 的帧数 */
static unsigned long   tm_zc_frames;       /* ★ v5.3：其中走 dma-buf 零拷贝（免回读）的帧数 */
static unsigned long   tm_gs_frames;       /* ★ v5.3：其中走 GPU 一站式（缩放+tonemap）的帧数 */
static unsigned long   tm_gs_fail;         /* ★ v5.3：一站式 GPU 失败帧数（原帧保持不动） */

static int tm_syms(void)
{
    if (tm_sym_state)
        return tm_sym_state > 0;
    tm_alloc     = (tm_alloc_fn)dlsym(RTLD_DEFAULT, "av_frame_alloc");
    tm_free      = (tm_free_fn)dlsym(RTLD_DEFAULT, "av_frame_free");
    tm_getbuf    = (tm_getbuf_fn)dlsym(RTLD_DEFAULT, "av_frame_get_buffer");
    tm_unref     = (tm_unref_fn)dlsym(RTLD_DEFAULT, "av_frame_unref");
    tm_moveref   = (tm_moveref_fn)dlsym(RTLD_DEFAULT, "av_frame_move_ref");
    tm_copyprops = (tm_copyprops_fn)dlsym(RTLD_DEFAULT, "av_frame_copy_props");
    tm_pixname   = (tm_pixname_fn)dlsym(RTLD_DEFAULT, "av_get_pix_fmt_name");
    tm_pixfmt    = (tm_pixfmt_fn)dlsym(RTLD_DEFAULT, "av_get_pix_fmt");

    tm_sym_state = (tm_alloc && tm_free && tm_getbuf && tm_unref &&
                    tm_moveref && tm_pixname) ? 1 : -1;
    if (tm_sym_state < 0)
        fprintf(stderr, "[oes_hdr_fix] NEON 内核所需 libavutil 符号缺失，已禁用\n");
    else if (hb_debug())
        fprintf(stderr, "[oes_hdr_fix] NEON 内核符号就绪\n");
    return tm_sym_state > 0;
}

/* 把一帧 HDR（已缩放、未 tonemap）就地换成 8bit NV12 SDR。
 *
 * ★ v2.1（2026-10-12 关键修正）：实测链路里 sink 帧其实**是 8bit**（mediasrv 给
 *   buffersink 加了 nv12 约束，图末会自动插一次 10→8 降位）。帧里的数值仍是
 *   PQ/BT.2020 编码（setparams 只改标签、不做转换），所以 8bit 输入完全够用
 *   —— 位深早在 **硬解输出** 时就已经丢过一轮（硬解出 8bit NV21），
 *   这里做 PQ→SDR 正是唯一能救回观感的地方。
 *   旧实现只认 10bit，于是整条 NEON 路径退化成恒等变换（A/B 实测灰度 131 = 源）。
 *
 * 任何一步失败都保持原帧不动（宁可不换，不可换坏）。 */
static void hb_tm_convert(void *fr)
{
    struct tm_frame_min *f = (struct tm_frame_min *)fr;
    struct tm_frame_min *o;
    const char *nm;
    int in_fmt, nvf, w, h, uv_inter;
    int gs, tw = 0, th = 0;
    void *nf;
    static int dbg_n;

    if (!f)
        return;
    /* ★ 诊断（前 8 帧）：打印 sink 实际给出的帧格式 */
    if (hb_diag() && dbg_n < 8 && tm_syms()) {
        const char *n0 = tm_pixname(f->format);

        fprintf(stderr,
                "[oes_hdr_fix] sink帧 #%d fmt=%d(%s) %dx%d linesize=%d/%d/%d\n",
                dbg_n, f->format, n0 ? n0 : "?", f->width, f->height,
                f->linesize[0], f->linesize[1], f->linesize[2]);
        dbg_n++;
    }
    if (!tm_syms())
        return;
    nm = tm_pixname(f->format);
    if (!nm)
        return;
    uv_inter = 0;
    if (strcmp(nm, "yuv420p10le") == 0) {
        in_fmt = OES_TM_IN_YUV420P10LE;
    } else if (strcmp(nm, "p010le") == 0) {
        in_fmt = OES_TM_IN_P010LE;
        uv_inter = 1;
    } else if (strcmp(nm, "nv12") == 0) {
        in_fmt = OES_TM_IN_NV12_8;
        uv_inter = 1;
    } else if (strcmp(nm, "nv21") == 0) {
        in_fmt = OES_TM_IN_NV21_8;
        uv_inter = 1;
    } else if (strcmp(nm, "yuv420p") == 0) {
        in_fmt = OES_TM_IN_YUV420P_8;
    } else {
        return;                        /* 非 YCbCr420 ⇒ 不是我们要处理的帧 */
    }

    w = f->width;
    h = f->height;
    if (w <= 0 || h <= 0 || (w & 1) || (h & 1))
        return;
    if (!f->data[0] || !f->data[1])
        return;
    if (!uv_inter && !f->data[2])
        return;

    nvf = tm_pixfmt ? tm_pixfmt("nv12") : 23;
    if (nvf < 0)
        return;

    /* ★ v5.3：GPU 一站式 —— 本帧命中「已登记且标记 gs」的图时，
     *   输出去向是**目标尺寸**（图里没缩放），由 GPU 融合内核一次完成
     *   「源尺寸 → 目标尺寸 + 色调映射」。 */
    gs = hb_gs_target(&tw, &th);

    nf = tm_alloc();
    if (!nf)
        return;
    o = (struct tm_frame_min *)nf;
    o->format = nvf;
    o->width  = gs ? tw : w;
    o->height = gs ? th : h;
    if (tm_getbuf(nf, 32) < 0) {
        tm_free(&nf);
        return;
    }

    /* ★★★ v5.3 一站式：缩放 + 色调映射一趟 GPU 完成。
     *   命中条件之外一律不碰（返回前原帧保持不变）。 */
    if (gs) {
        if (oes_lut3d_gpu_frame_scale(in_fmt, OES_TM_OUT_NV12,
                                      f->data[0], f->linesize[0],
                                      f->data[1], f->linesize[1],
                                      f->data[2], f->linesize[2],
                                      w, h,
                                      o->data[0], o->linesize[0],
                                      o->data[1], o->linesize[1],
                                      tw, th) == 0) {
            tm_gpu_frames++;
            tm_gs_frames++;
            if (hb_debug() && (tm_gs_frames == 1 || tm_gs_frames % 100 == 0))
                fprintf(stderr,
                        "[oes_hdr_fix] ★ GPU 一站式 %lu 帧（%dx%d → %dx%d，"
                        "缩放+色调映射同一趟）\n", tm_gs_frames, w, h, tw, th);
            goto converted;
        }
        /* GPU 本帧失败：**保持原帧不动**（图里没缩放，输出会是源尺寸），
         * 宁可这一路分辨率不对，也不能换一半。 */
        tm_free(&nf);
        if (hb_debug() && tm_gs_fail++ < 3)
            fprintf(stderr, "[oes_hdr_fix] ⚠ GPU 一站式本帧失败，原帧保持不动\n");
        return;
    }

    /* ---- 内核分派（4.6.0）---- */
    if (hb_kernel_is_lut()) {
        /* 3D LUT 内核。线程数默认 2（实测 1080p：1 线程 117ms / 2 线程 77ms /
         * 4 线程 49ms；但并发转码时多线程会互相抢核，故默认保守取 2）。
         * OES_HDR_LUT_THREADS=1..8 可覆盖。 */
        static int lut_nth = -1;

        if (lut_nth < 0) {
            const char *tv = getenv("OES_HDR_LUT_THREADS");

            lut_nth = (tv && tv[0]) ? atoi(tv) : 2;
            if (lut_nth < 1) lut_nth = 1;
            if (lut_nth > 8) lut_nth = 8;
        }
        /* ★★ v2.6（2026-10-14）：**优先走 GPU**（GLES 3.1 compute + RGBA16F 纹理 LUT）。
         *   实测 1080p 单帧 6.3 ms（CPU 2 线程 77 ms，≈12 倍）；平均误差 0.17 LSB。
         *   返回非 0 ⇒ 本帧未被 GPU 处理（格式不支持 / GPU 不可用），
         *   继续走下面的 CPU 路径（GPU 只可能返回 1 而未写完，CPU 会整帧覆盖，
         *   因此不存在"半帧 GPU 半帧 CPU"的脏数据）。 */
        /* ★★ v5.3 零拷贝：GPU 把结果直接写进 dma-buf 交给编码器（**不回读**）。
         *   实测 4K→1080p 一站式：回读 9.92 ms/帧 → 免回读 3.62 ms/帧，
         *   且与回读路径**逐字节一致**（zctest 实测 0 差）。
         *   条件：8bit 半平面输入 + GPU 池就绪 + 池尺寸与当前帧一致；
         *   失败 ⇒ 自动回落到下面的"GPU 回读"路径，不影响正确性。
         *   ★ 命中后**不换帧**：像素留在 dma-buf 里，AVFrame 原样交给
         *     ffmpeg（它拷进的是黑洞，编码器取用的是 dma-buf）。 */
        if (hb_zc() && uv_inter && oes_lut3d_gpu_dmabuf_ready() &&
            (in_fmt == OES_TM_IN_NV12_8 || in_fmt == OES_TM_IN_NV21_8)) {
            int pw = 0, ph = 0, pst = 0;

            oes_lut3d_gpu_zc_geom(&pw, &ph, &pst);
            if (pw == w && ph == h) {
                int fdy = -1, fduv = -1, sy = 0, suv = 0;

                if (oes_lut3d_gpu_frame_scale_dmabuf(in_fmt,
                                                     f->data[0], f->linesize[0],
                                                     f->data[1], f->linesize[1],
                                                     w, h, w, h,
                                                     &fdy, &sy, &fduv, &suv) == 0) {
                    tm_gpu_frames++;
                    tm_zc_frames++;
                    if (hb_debug() && tm_zc_frames == 1)
                        fprintf(stderr,
                                "[oes_hdr_fix] ★ 零拷贝已启用：GPU→dma-buf→编码器"
                                "（%dx%d stride=%d，免回读）\n", w, h, sy);
                    if (hb_debug() && tm_zc_frames % 100 == 0)
                        fprintf(stderr, "[oes_hdr_fix] 零拷贝已处理 %lu 帧\n",
                                tm_zc_frames);
                    return;
                }
                if (hb_debug() && tm_zc_frames == 0)
                    fprintf(stderr, "[oes_hdr_fix] 零拷贝本帧失败，回落回读路径\n");
            }
        }

        if (oes_lut3d_gpu_frame(in_fmt, OES_TM_OUT_NV12,
                                f->data[0], f->linesize[0],
                                f->data[1], f->linesize[1],
                                f->data[2], f->linesize[2],
                                w, h,
                                o->data[0], o->linesize[0],
                                o->data[1], o->linesize[1]) == 0) {
            tm_gpu_frames++;
            goto converted;
        }

        oes_lut3d_init();
        oes_lut3d_set_threads(lut_nth);
        if (lut_nth > 1)
            oes_lut3d_frame_mt(in_fmt, OES_TM_OUT_NV12,
                               f->data[0], f->linesize[0],
                               f->data[1], f->linesize[1],
                               f->data[2], f->linesize[2],
                               w, h,
                               o->data[0], o->linesize[0],
                               o->data[1], o->linesize[1]);
        else
            oes_lut3d_frame(in_fmt, OES_TM_OUT_NV12,
                            f->data[0], f->linesize[0],
                            f->data[1], f->linesize[1],
                            f->data[2], f->linesize[2],
                            w, h,
                            o->data[0], o->linesize[0],
                            o->data[1], o->linesize[1]);
    } else {
        oes_tm_init();
        {
            int pk = hb_peak_nits();

            if (pk > 0)
                oes_tm_set_peak(pk);
        }
        oes_tm_frame(in_fmt, OES_TM_OUT_NV12,
                     f->data[0], f->linesize[0],
                     f->data[1], f->linesize[1],
                     f->data[2], f->linesize[2],
                     w, h,
                     o->data[0], o->linesize[0],
                     o->data[1], o->linesize[1]);
    }

converted:
    if (tm_copyprops)
        tm_copyprops(nf, fr);

    tm_unref(fr);                 /* 释放原缓冲 */
    tm_moveref(fr, nf);           /* 新 8bit nv12 缓冲交给原 AVFrame */
    tm_free(&nf);

    tm_frames_done++;
    if (hb_debug() && (tm_frames_done == 1 || tm_frames_done % 100 == 0)) {
        unsigned long gf = 0;
        unsigned long long gus = 0;

        oes_lut3d_gpu_stats(&gf, NULL, &gus);
        fprintf(stderr, "[oes_hdr_fix] HDR 已转换 %lu 帧 (%s %dx%d -> nv12 %s)\n",
                tm_frames_done, nm, w, h,
                hb_kernel_is_lut() ? oes_lut3d_version() : oes_tm_version());
        if (hb_kernel_is_lut() && gf)
            fprintf(stderr, "[oes_hdr_fix] ★ GPU 已处理 %lu 帧，累计 %.1f ms，平均 %.2f ms/帧（%s）\n",
                    gf, (double)gus / 1000.0, (double)gus / 1000.0 / (double)gf,
                    oes_lut3d_gpu_version());
    }
}

typedef int (*sink_get_fn)(void *, void *);
typedef int (*sink_get_flags_fn)(void *, void *, int);

/* ★ v2.1：判断"这帧是不是我们改写过的那张 HDR 图产出的"。
 *   命中条件：ctx 命中某个已登记 HDR 图的 sink（懒绑定）且帧尺寸与图里
 *   缩到的目标尺寸一致。任一步不符 ⇒ 原样返回，绝不动像素。 */
static int hb_tm_should(void *ctx, const void *frame)
{
    const struct tm_frame_min *f = (const struct tm_frame_min *)frame;
    time_t now = time(NULL);
    int i;

    if (!hb_enabled() || !ctx)
        return 0;
    for (i = 0; i < HB_TMREG_MAX; i++) {
        struct hb_tmreg_s *r = &g_tmreg[i];

        if (!r->graph || now - r->t > HB_TMREG_TTL)
            continue;
        if (!r->sink) {                    /* 懒绑定：本图第一个来取帧的 sink */
            r->sink = ctx;
            r->t = now;
            if (hb_debug())
                fprintf(stderr, "[oes_hdr_fix] sink 懒绑定 slot=%d ctx=%p (目标 %dx%d)\n",
                        i, ctx, r->w, r->h);
        }
        if (r->sink != ctx)
            continue;
        if (f && r->w > 0 && r->h > 0 &&
            (f->width != r->w || f->height != r->h)) {
            /* ★ v5.3 GPU 一站式：图里没做缩放 ⇒ 帧到 sink 时还是**源尺寸**。
             *   只要不比目标小就命中（真正的缩放由 GPU 在内核里完成）。 */
            if (r->gs && f->width >= r->w && f->height >= r->h) {
                r->t = now;
                g_gs_slot = i;
                return 1;
            }
            if (hb_debug())
                fprintf(stderr, "[oes_hdr_fix] sink 尺寸不符 %dx%d != %dx%d（slot %d）⇒ 解绑\n",
                        f->width, f->height, r->w, r->h, i);
            r->sink = NULL;
            continue;
        }
        r->t = now;
        g_gs_slot = i;
        return 1;
    }
    return 0;
}

/* ★ v5.3 阶段计时插桩（OES_HDR_STAGE_PROF=1 开启，默认零开销）：
 *   现场发现"改图串对 mediasrv 墙钟零影响"，需要确定瓶颈究竟在
 *   ① 等滤镜图出帧（real get_frame 返回耗时）② 我们的色调映射 ③ 帧间隔（下游/上游节流）。 */
static double sp_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static int sp_on(void)
{
    static int e = -1;

    if (e < 0) {
        const char *v = getenv("OES_HDR_STAGE_PROF");

        e = (v && v[0] != '0') ? 1 : 0;
    }
    return e;
}
static unsigned long long g_sp_wait, g_sp_conv;
static double             g_sp_last;
static unsigned long      g_sp_n;
/* ★ v6.6 关键取证：旧埋点把"成功取帧"和"空转调用（EAGAIN/EOF）"混在一起计数，
 *   导致 500 次调用 vs 251 帧输出被误读成"取帧 2 倍"。此处彻底分开：
 *   - 成功/空转 分别计数与分别计时
 *   - 返回值分布（EAGAIN / EOF / 其他）
 *   - 真实"成功帧间隔"（相邻两次成功取帧的时间差）＝ 链路实际帧率倒数 */
static unsigned long long g_sp_wait_ok, g_sp_wait_ng;
static unsigned long      g_sp_ok, g_sp_ng, g_sp_eagain, g_sp_eof, g_sp_other;
static double             g_sp_last_ok, g_sp_dt_ok;
static unsigned long      g_sp_ok_pairs;

int av_buffersink_get_frame(void *ctx, void *frame) {
    static sink_get_fn real;
    int r;

    if (!real)
        real = (sink_get_fn)dlsym(RTLD_NEXT, "av_buffersink_get_frame");
    if (!real)
        return -1;
    if (sp_on()) {
        double a = sp_now();
        double b, c;
        int should;

        r = real(ctx, frame);
        b = sp_now();
        should = (r >= 0 && hb_tm_should(ctx, frame));
        if (should)
            hb_tm_convert(frame);
        c = sp_now();

        g_sp_wait += (unsigned long long)((b - a) * 1e6);
        g_sp_conv += (unsigned long long)((c - b) * 1e6);
        g_sp_n++;
        if (r >= 0) {
            g_sp_ok++;
            g_sp_wait_ok += (unsigned long long)((b - a) * 1e6);
            if (g_sp_last_ok > 0) {
                g_sp_dt_ok += (a - g_sp_last_ok);
                g_sp_ok_pairs++;
            }
            g_sp_last_ok = a;
        } else {
            g_sp_ng++;
            g_sp_wait_ng += (unsigned long long)((b - a) * 1e6);
            if (r == -11)                 /* -EAGAIN：管线里暂时没帧 */
                g_sp_eagain++;
            else if (r == -541478725)     /* AVERROR_EOF */
                g_sp_eof++;
            else
                g_sp_other++;
        }
        if (g_sp_n % 50 == 0)
            fprintf(stderr,
                "[oes_hdr_fix] 阶段#%lu 调用间隔 %.2fms | 成功%lu(等图%.2fms) "
                "空转%lu(等图%.2fms)[EAGAIN%lu EOF%lu 其他%lu] | 转换%.2fms | "
                "真实帧间隔 %.2fms\n",
                g_sp_n,
                (g_sp_last > 0 ? (a - g_sp_last) * 1000.0 : 0.0),
                g_sp_ok, (g_sp_ok ? (double)g_sp_wait_ok / (double)g_sp_ok / 1000.0 : 0.0),
                g_sp_ng, (g_sp_ng ? (double)g_sp_wait_ng / (double)g_sp_ng / 1000.0 : 0.0),
                g_sp_eagain, g_sp_eof, g_sp_other,
                (double)g_sp_conv / (double)g_sp_n / 1000.0,
                (g_sp_ok_pairs ? (g_sp_dt_ok / (double)g_sp_ok_pairs) * 1000.0 : 0.0));
        g_sp_last = a;
        return r;
    }
    r = real(ctx, frame);
    if (r >= 0 && hb_tm_should(ctx, frame))
        hb_tm_convert(frame);
    return r;
}

int av_buffersink_get_frame_flags(void *ctx, void *frame, int flags) {
    static sink_get_flags_fn real;
    int r;

    if (!real)
        real = (sink_get_flags_fn)dlsym(RTLD_NEXT, "av_buffersink_get_frame_flags");
    if (!real)
        return -1;
    r = real(ctx, frame, flags);
    if (r >= 0 && hb_tm_should(ctx, frame))
        hb_tm_convert(frame);
    return r;
}

/* ---- 探针：看清 buffersink 究竟用什么 API 创建 ---- */
typedef void *(*alloc_filter_fn)(void *graph, const void *filter, const char *name);

void *avfilter_graph_alloc_filter(void *graph, const void *filter, const char *name) {
    static alloc_filter_fn real;
    void *ctx;
    const char *fname = NULL;

    if (!real)
        real = (alloc_filter_fn)dlsym(RTLD_NEXT, "avfilter_graph_alloc_filter");
    if (!real)
        return NULL;
    if (filter)
        fname = *(const char **)filter;   /* AVFilter 首字段是 name */
    ctx = real(graph, filter, name);
    if (hb_diag())
        fprintf(stderr, "[oes_hdr_fix] alloc_filter: %s name=%s graph=%p -> ctx=%p\n",
                fname ? fname : "?", name ? name : "-", graph, ctx);
    if (ctx && fname && strcmp(fname, "buffersink") == 0)
        g_last_sink_ctx = ctx;            /* 与 create_filter 路径二选一 */
    return ctx;
}

/* ---- 记录 buffersink 上下文（供 hdr_rewrite 锁定本任务的那个）---- */
typedef int (*create_filter_fn)(void **, const void *, const char *, const char *,
                                void *, void *);

int avfilter_graph_create_filter(void **filt_ctx, const void *filt,
                                 const char *name, const char *args,
                                 void *opaque, void *graph_ctx) {
    static create_filter_fn real;
    int r;
    const char *fname = NULL;

    if (!real)
        real = (create_filter_fn)dlsym(RTLD_NEXT, "avfilter_graph_create_filter");
    if (!real)
        return -1;
    if (filt)
        fname = *(const char **)filt;   /* AVFilter 首字段是 name（公开 ABI） */
    if (hb_diag())
        fprintf(stderr, "[oes_hdr_fix] create_filter: %s name=%s args=%s opaque=%p\n",
                fname ? fname : "?", name ? name : "-",
                args ? args : "(null)", opaque);
    r = real(filt_ctx, filt, name, args, opaque, graph_ctx);
    if (r >= 0 && fname && strcmp(fname, "buffersink") == 0 && filt_ctx && *filt_ctx)
        g_last_sink_ctx = *filt_ctx;
    return r;
}

/* AVBufferSrcParameters 的前 4 个字段（公开 ABI） */
struct tm_srcpar_min {
    int format;
    int tb_num, tb_den;
    int width;
    int height;
};

typedef int (*srcpar_set_fn)(void *, void *);

int av_buffersrc_parameters_set(void *ctx, void *par) {
    static srcpar_set_fn real;

    if (!real)
        real = (srcpar_set_fn)dlsym(RTLD_NEXT, "av_buffersrc_parameters_set");
    if (!real)
        return -1;
    if (hb_diag() && par) {
        struct tm_srcpar_min *p = (struct tm_srcpar_min *)par;
        const char *nm = NULL;

        if (tm_syms() && tm_pixname)
            nm = tm_pixname(p->format);
        fprintf(stderr, "[oes_hdr_fix] buffersrc 参数: fmt=%d(%s) %dx%d\n",
                p->format, nm ? nm : "?", p->width, p->height);
    }
    return real(ctx, par);
}

/* ---- 诊断：dump 送进滤镜图的原始帧，看真实位深 ---- */
typedef int (*src_add_flags_fn)(void *, void *, int);
typedef int (*src_add_fn)(void *, void *);

static void hb_dump_frame(void *frame, const char *tag)
{
    struct tm_frame_min *f = (struct tm_frame_min *)frame;
    const char *nm = NULL;
    static int n;

    if (!f || !f->data[0] || f->linesize[0] <= 0) {
        fprintf(stderr, "[oes_hdr_fix] %s: 帧无数据\n", tag);
        return;
    }
    if (n++ > 1)
        return;
    if (tm_syms() && tm_pixname)
        nm = tm_pixname(f->format);
    fprintf(stderr,
            "[oes_hdr_fix] %s fmt=%d(%s) %dx%d ls=%d/%d/%d data0=%p data1=%p\n",
            tag, f->format, nm ? nm : "?", f->width, f->height,
            f->linesize[0], f->linesize[1], f->linesize[2],
            (void *)f->data[0], (void *)f->data[1]);
    {
        const unsigned char *p = f->data[0];
        int i, mn = 255, mx = 0;
        long sum = 0, sum16 = 0;
        int mn16 = 65535, mx16 = 0;

        for (i = 0; i < 8192; i++) {
            int v = p[i];

            if (v < mn) mn = v;
            if (v > mx) mx = v;
            sum += v;
        }
        for (i = 0; i + 1 < 8192; i += 2) {
            int v = p[i] | (p[i + 1] << 8);

            if (v < mn16) mn16 = v;
            if (v > mx16) mx16 = v;
            sum16 += v;
        }
        fprintf(stderr, "[oes_hdr_fix] %s Y字节域: min=%d max=%d avg=%ld | "
                        "按16bit读: min=%d max=%d avg=%ld\n",
                tag, mn, mx, sum / 8192, mn16, mx16, sum16 / 4096);
    }
    {
        FILE *fp = fopen("/tmp/oes_srcframe.bin", "wb");

        if (fp) {
            fwrite(f->data[0], 1, 8192, fp);
            if (f->data[1])
                fwrite(f->data[1], 1, 4096, fp);
            fclose(fp);
            fprintf(stderr, "[oes_hdr_fix] %s 已 dump 到 /tmp/oes_srcframe.bin\n", tag);
        }
    }
}

int av_buffersrc_add_frame_flags(void *ctx, void *frame, int flags) {
    static src_add_flags_fn real;

    if (!real)
        real = (src_add_flags_fn)dlsym(RTLD_NEXT, "av_buffersrc_add_frame_flags");
    if (!real)
        return -1;
    if (hb_diag() && hb_tm_active_any() && frame)
        hb_dump_frame(frame, "进图帧");
    return real(ctx, frame, flags);
}

int av_buffersrc_add_frame(void *ctx, void *frame) {
    static src_add_fn real;

    if (!real)
        real = (src_add_fn)dlsym(RTLD_NEXT, "av_buffersrc_add_frame");
    if (!real)
        return -1;
    if (hb_diag() && hb_tm_active_any() && frame)
        hb_dump_frame(frame, "进图帧");
    return real(ctx, frame);
}

/* ---- 图释放 ⇒ 摘除登记（避免指针复用导致误判）---- */
typedef void (*graph_free_fn)(void **);

void avfilter_graph_free(void **graphctx) {
    static graph_free_fn real;
    void *g = graphctx ? *graphctx : NULL;
    int i;

    if (!real)
        real = (graph_free_fn)dlsym(RTLD_NEXT, "avfilter_graph_free");
    if (!real)
        return;
    real(graphctx);
    if (g) {
        int hit = 0;
        for (i = 0; i < HB_TMREG_MAX; i++)
            if (g_tmreg[i].graph == g) {
                if (hb_debug())
                    fprintf(stderr, "[oes_hdr_fix] 图释放 graph=%p ⇒ 摘除登记 slot %d\n",
                            g, i);
                g_tmreg[i].graph = NULL;
                g_tmreg[i].sink  = NULL;
                hit = 1;
            }
        /* ★ v2.7：色调映射图已全部释放 ⇒ 色调映射会话结束，
         *   把 GPU devfreq 恢复到钉频前的值（避免闲时白耗电）。 */
        if (hit)
            oes_lut3d_gpu_idle();
    }
}
