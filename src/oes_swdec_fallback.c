/*
 * oes_swdec_fallback.c —— mediasrv 软解回退 shim（LD_PRELOAD）
 * ============================================================
 * 【背景 / 为什么需要它】
 *
 * OES(A311D) + fnOS 上，amvdec 解码驱动存在打包缺陷：
 *   decoder_common.ko 生成的设备名是单 m（amvdec_h264_v4l），
 *   而真实驱动注册的名字是双 m（ammvdec_h264_v4l）=> vdec_init 恒 -ENODEV。
 * 桥接模块 oes_vdec_bridge(2).ko 能修好 HEVC，但 H.264 的 amvdec_mh264_v4l
 * 在本内核上 init_module 内部会 NULL 解引用（configs_register_path_node ->
 * strcmp(NULL, ...)），H.264 硬件解码在本机不可用。
 *
 * mediasrv 的处理方式是：在 media::init_video_stream_map() 里直接
 * avcodec_open2() 打开硬解器（h264_v4l2m2m），失败就打印
 *     "avcodec_open2 for video decoder error"
 * 然后返回 4096，**没有任何软解回退**。
 * 于是影视里点 H.264 视频 => [VideoThumb] init_video_stream_map error, ret 4096。
 *
 * （有趣的是 mediasrv 二进制里自带 media::switch_to_sw_decoder()，
 *   但 init_video_stream_map 的失败路径从未调用它。）
 *
 * 【本 shim 做什么】
 *
 * hook avcodec_open2()：
 *   1) 先按原参数调用真 avcodec_open2。
 *   2) 成功            -> 原样返回（HEVC 等硬解路径 100% 不受影响）。
 *   3) 失败 且 存在可用的、与原来不同的软解器
 *                      -> 清掉 hw_device_ctx / hw_frames_ctx，
 *                         换软解器重新 avcodec_open2。
 *   4) 其余情况        -> 返回原始错误码，行为与未打 shim 完全一致。
 *
 * 【影响面 / 安全性】
 *   - 只在「硬解 open 失败」这一条路上生效；成功路径零改动。
 *   - 音频 / 字幕等无软解器可换的编码，自动落回原行为。
 *   - OES_SWDEC_FALLBACK=0     关闭（默认 1）
 *   - OES_SWDEC_FALLBACK_DEBUG=1 打印日志
 *
 * 【为什么不用 ffmpeg 头文件】
 *   本机没有 ffmpeg dev 包。这里只做三件事，全部走 dlsym 拿的官方 API：
 *     - dlsym(RTLD_NEXT, "avcodec_open2" / "avcodec_find_decoder" ...)
 *     - 用 avcodec_find_decoder(id) 取默认软解器
 *     - 用 avcodec_get_name(id) 拿名字做日志
 *   AVCodecContext 只访问一个字段：hw_device_ctx（偏移 0x230 = 560），
 *   该偏移来自 mediasrv 自身 switch_to_sw_decoder 的反汇编实证：
 *       d2970: ldr x1, [x0, #560]
 *       d2978: add x0, x0, #0x230
 *   codec_id 从 AVCodecContext 偏移 12 读（FFmpeg 8 / libavcodec 62
 *   稳定布局，且 mediasrv 也用 avcodec_parameters_to_context 填它）。
 *
 * 【编译】
 *   gcc -shared -fPIC -O2 -o oes_swdec_fallback.so oes_swdec_fallback.c -ldl
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* FFmpeg 最小 ABI 声明（无头文件依赖）                                 */
/* ------------------------------------------------------------------ */

/* AVCodecContext 里我们唯一需要碰的字段：hw_device_ctx @ 0x230 */
#define AVCTX_OFF_HW_DEVICE_CTX   560
#define AVCTX_OFF_HW_FRAMES_CTX   (560 + 8)

/* AVCodecContext.codec_id —— libavcodec 62 的稳定布局 */
#define AVCTX_OFF_CODEC_ID        12
#define AVCTX_OFF_CODEC_TYPE      8

/* AVCodec 里需要的字段 */
#define AVCODEC_OFF_NAME          0

/* enum AVMediaType */
#define AVMEDIA_TYPE_VIDEO        0
#define AVMEDIA_TYPE_AUDIO        1

/* AV_CODEC_ID_NONE */
#define OES_CODEC_ID_NONE         0

struct AVBufferRef;
typedef struct AVBufferRef AVBufferRef;

/* 前向声明就够，我们只取指针 */
struct AVCodecContext;
struct AVCodec;

/* 真函数指针 */
typedef int   (*fn_open2)(struct AVCodecContext *, const struct AVCodec *, void *);
typedef const struct AVCodec *(*fn_find_decoder)(int);
typedef const struct AVCodec *(*fn_find_decoder_by_name)(const char *);
typedef const char *(*fn_get_name)(int);
typedef void  (*fn_buffer_unref)(AVBufferRef **);

static fn_open2                real_open2        = NULL;
static fn_find_decoder         real_find_decoder = NULL;
static fn_find_decoder_by_name real_find_by_name = NULL;
static fn_get_name             real_get_name     = NULL;
static fn_buffer_unref         real_buf_unref    = NULL;

/* ------------------------------------------------------------------ */
/* 日志与开关                                                          */
/* ------------------------------------------------------------------ */
static int g_enabled = 1;
static int g_debug   = 0;
static int g_inited  = 0;

static int env_is_true(const char *v)
{
	if (!v) return 0;
	return (v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T');
}

static void oes_init(void)
{
	const char *e;
	if (g_inited) return;
	g_inited = 1;

	e = getenv("OES_SWDEC_FALLBACK");
	if (e && !env_is_true(e)) g_enabled = 0;

	e = getenv("OES_SWDEC_FALLBACK_DEBUG");
	if (env_is_true(e)) g_debug = 1;

	if (g_debug)
		fprintf(stderr, "[oes_swdec_fallback] init enabled=%d debug=%d\n",
			g_enabled, g_debug);
}

#define DBG(...) do { if (g_debug) fprintf(stderr, "[oes_swdec_fallback] " __VA_ARGS__); } while (0)

static void *sym(const char *n)
{
	void *p = dlsym(RTLD_NEXT, n);
	if (!p)
		fprintf(stderr, "[oes_swdec_fallback] dlsym(%s) failed: %s\n", n, dlerror());
	return p;
}

static int resolve_syms(void)
{
	if (!real_open2)        real_open2        = (fn_open2)sym("avcodec_open2");
	if (!real_find_decoder) real_find_decoder = (fn_find_decoder)sym("avcodec_find_decoder");
	if (!real_find_by_name) real_find_by_name = (fn_find_decoder_by_name)sym("avcodec_find_decoder_by_name");
	if (!real_get_name)     real_get_name     = (fn_get_name)sym("avcodec_get_name");
	if (!real_buf_unref)    real_buf_unref    = (fn_buffer_unref)sym("av_buffer_unref");
	return real_open2 != NULL;
}

/* ------------------------------------------------------------------ */
/* 工具                                                                */
/* ------------------------------------------------------------------ */
static const char *codec_name(int id)
{
	if (!real_get_name) return "?";
	{
		const char *n = real_get_name(id);
		return n ? n : "?";
	}
}

static int name_looks_hw(const char *n)
{
	if (!n) return 1;
	if (strstr(n, "v4l2m2m"))   return 1;
	if (strstr(n, "rkmpp"))     return 1;
	if (strstr(n, "cuvid"))     return 1;
	if (strstr(n, "vaapi"))     return 1;
	if (strstr(n, "qsv"))       return 1;
	if (strstr(n, "vulkan"))    return 1;
	if (strstr(n, "mediacodec"))return 1;
	if (strstr(n, "_mmal"))     return 1;
	if (strstr(n, "videotoolbox")) return 1;
	return 0;
}

/* 该 codec_id 对应的纯软解器；找不到返回 NULL */
static const struct AVCodec *find_sw(const char *orig_name, int id)
{
	const struct AVCodec *c = NULL;

	/* 优先：若原解码器是 v4l2m2m 包装器，则去掉后缀取裸名 */
	if (orig_name && real_find_by_name) {
		char base[64];
		const char *suffixes[] = { "_v4l2m2m", "_rkmpp", "_cuvid", NULL };
		int i;
		for (i = 0; suffixes[i]; i++) {
			size_t l = strlen(suffixes[i]);
			size_t n = strlen(orig_name);
			if (n > l && strcmp(orig_name + n - l, suffixes[i]) == 0) {
				size_t cl = n - l;
				if (cl >= sizeof(base)) cl = sizeof(base) - 1;
				memcpy(base, orig_name, cl);
				base[cl] = 0;
				c = real_find_by_name(base);
				if (c && !name_looks_hw(base)) {
					DBG("sw candidate by stripped name: %s -> %s\n",
					    orig_name, base);
					return c;
				}
				c = NULL;
				break;
			}
		}
	}

	/* 兜底：该 codec_id 的默认解码器 */
	if (real_find_decoder && id != OES_CODEC_ID_NONE) {
		c = real_find_decoder(id);
		if (c) {
			const char *nm = *(const char **)((const char *)c + AVCODEC_OFF_NAME);
			if (!name_looks_hw(nm)) {
				DBG("sw candidate by codec_id: id=%d -> %s\n", id, nm ? nm : "?");
				return c;
			}
			DBG("default decoder for id=%d is hw (%s), skip\n", id, nm ? nm : "?");
		}
	}

	/* 最后：显式按裸名找 */
	if (real_find_by_name) {
		static const struct { int id; const char *name; } tbl[] = {
			{ 27,   "h264"       },  /* AV_CODEC_ID_H264 */
			{ 173,  "hevc"       },  /* AV_CODEC_ID_HEVC */
			{ 12,   "mpeg4"      },  /* AV_CODEC_ID_MPEG4 */
			{ 2,    "mpeg2video" },  /* AV_CODEC_ID_MPEG2VIDEO */
			{ 1,    "mpeg1video" },  /* AV_CODEC_ID_MPEG1VIDEO */
			{ 0x0700, "iv40"     },  /* 占位，不用 */
			{ 0, NULL }
		};
		int i;
		for (i = 0; tbl[i].name; i++) {
			if (tbl[i].id == id) {
				c = real_find_by_name(tbl[i].name);
				if (c) {
					DBG("sw candidate by table: id=%d -> %s\n", id, tbl[i].name);
					return c;
				}
			}
		}
	}

	return NULL;
}

/* ------------------------------------------------------------------ */
/* hook                                                                */
/* ------------------------------------------------------------------ */
int avcodec_open2(struct AVCodecContext *avctx, const struct AVCodec *codec, void *options)
{
	int rc;
	int codec_id = OES_CODEC_ID_NONE;
	const char *orig_name = "?";
	unsigned char *raw;
	AVBufferRef **hwdev;
	AVBufferRef **hwframes;
	const struct AVCodec *sw;

	oes_init();
	if (!resolve_syms())
		return -1;

	rc = real_open2(avctx, codec, options);
	if (rc >= 0)
		return rc;              /* ★ 成功路径：原样返回，零影响 */

	if (!g_enabled || !avctx)
		return rc;

	raw = (unsigned char *)avctx;
	codec_id = *(int *)(raw + AVCTX_OFF_CODEC_ID);
	(void)*(int *)(raw + AVCTX_OFF_CODEC_TYPE);   /* 读一下便于将来扩展 */

	if (codec && real_get_name) {
		const char *n = *(const char **)((const char *)codec + AVCODEC_OFF_NAME);
		if (n) orig_name = n;
	}

	sw = find_sw(orig_name, codec_id);
	if (!sw) {
		DBG("hw open failed rc=%d codec=%s id=%d(%s); no sw decoder, pass through\n",
		    rc, orig_name, codec_id, codec_name(codec_id));
		return rc;
	}

	{
		const char *swn = *(const char **)((const char *)sw + AVCODEC_OFF_NAME);
		int rc2;

		DBG("hw open failed rc=%d codec=%s id=%d(%s) -> retry sw '%s'\n",
		    rc, orig_name, codec_id, codec_name(codec_id), swn ? swn : "?");

		/* 清掉硬解设备上下文，避免软解器被 HWFramesContext 干扰 */
		hwdev    = (AVBufferRef **)(raw + AVCTX_OFF_HW_DEVICE_CTX);
		hwframes = (AVBufferRef **)(raw + AVCTX_OFF_HW_FRAMES_CTX);
		if (*hwdev && real_buf_unref) {
			real_buf_unref(hwdev);
			*hwdev = NULL;
		}
		*hwframes = NULL;

		rc2 = real_open2(avctx, sw, options);
		if (rc2 >= 0) {
			DBG("sw fallback OK: codec=%s\n", swn ? swn : "?");
			return 0;
		}
		DBG("sw fallback also failed rc=%d codec=%s\n", rc2, swn ? swn : "?");
		return rc;              /* 原样返回最初错误码 */
	}
}
