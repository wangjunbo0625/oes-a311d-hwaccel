/*
 * vdec_real_if.c - RealVideo (RV8/RV9) 的 V4L2 M2M 格式接口层
 *
 * 设计依据（2026-12-12 调研结论）：
 *   1. A311D/G12B 的 decoder_common 已为 VFORMAT_REAL 预留：时钟表(clkg12.c)、
 *      CORE_MASK_VDEC_1 归属、微码 format ID (VIDEO_DEC_REAL_V8/V9)。
 *   2. RealVideo 的解码器本体是 amvdec_real.ko（老 amports/VFM 风格，
 *      走 rmparser 自己解析 RM 容器），与 VC1 同类。
 *   3. 因此在 vdec 框架里 real 必须与 VC1 一样被当作 VDEC_TYPE_SINGLE，
 *      由驱动自己管理 streambuf 与输入，V4L2 层只负责喂 ES 数据。
 *
 * 本文件只做"薄桥接"：把 V4L2 的码流写进 vbuf，宽高/格式信息写进 dec_prop
 * 供 amvdec_real.ko 的 vreal_init() 使用。真正的解码在 amvdec_real.ko。
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include "../vdec_drv_if.h"
#include "../aml_vcodec_util.h"
#include "../aml_vcodec_dec.h"
#include "../aml_vcodec_adapt.h"
#include "../vdec_drv_base.h"
#include "../utils/common.h"	/* DM_INVALID / DM_YUV_ONLY */

#define HEADER_BUFFER_SIZE		(32 * 1024)
#define REAL_DEF_WIDTH			1920
#define REAL_DEF_HEIGHT			1080
#define REAL_DEF_RATE			30

struct vdec_real_dec_info {
	uint32_t dpb_sz;
	uint32_t resolution_changed;
	uint32_t reserved;
	uint64_t bs_dma;
	uint64_t y_fb_dma;
	uint64_t c_fb_dma;
	uint64_t vdec_fb_va;
};

struct vdec_real_vsi {
	char *header_buf;
	int head_offset;
	struct vdec_real_dec_info dec;
	struct vdec_pic_info pic;
	struct vdec_pic_info cur_pic;
	struct v4l2_rect crop;
	bool is_combine;
};

struct vdec_real_inst {
	unsigned int num_nalu;
	struct aml_vcodec_ctx *ctx;
	struct aml_vdec_adapt vdec;
	struct vdec_real_vsi *vsi;
	struct aml_dec_params parms;
	struct completion comp;
	/*
	 * vreal_init() 的 REAL_8 分支要求 sys_info->param 非 NULL，
	 * 并从其中拷贝 (2 << RPR_size[extra+1]) 字节的 RPR 表。
	 * 这里给一个实例内缓冲，extra=0 时只拷 4 字节，语义等价于"无 RPR"。
	 */
	u8 rpr_tbl[16];
};

static void get_pic_info(struct vdec_real_inst *inst,
			 struct vdec_pic_info *pic)
{
	*pic = inst->vsi->pic;

	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_EXINFO,
		"real pic(%d, %d), buf(%d, %d)\n",
		pic->visible_width, pic->visible_height,
		pic->coded_width, pic->coded_height);
}

static void get_crop_info(struct vdec_real_inst *inst, struct v4l2_rect *cr)
{
	cr->left = inst->vsi->crop.left;
	cr->top = inst->vsi->crop.top;
	cr->width = inst->vsi->crop.width;
	cr->height = inst->vsi->crop.height;
}

static void get_dpb_size(struct vdec_real_inst *inst, unsigned int *dpb_sz)
{
	*dpb_sz = inst->vsi->dec.dpb_sz;
	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_EXINFO, "real dpb sz=%d\n", *dpb_sz);
}

static u32 vdec_config_default_parms(u8 *parm)
{
	u8 *pbuf = parm;

	pbuf += sprintf(pbuf, "parm_v4l_codec_enable:1;");
	pbuf += sprintf(pbuf, "parm_v4l_canvas_mem_mode:0;");
	pbuf += sprintf(pbuf, "parm_v4l_buffer_margin:0;");

	return pbuf - parm;
}

static void vdec_parser_parms(struct vdec_real_inst *inst)
{
	struct aml_vcodec_ctx *ctx = inst->ctx;

	if (ctx->config.parm.dec.parms_status &
		V4L2_CONFIG_PARM_DECODE_CFGINFO) {
		u8 *pbuf = ctx->config.buf;

		pbuf += sprintf(pbuf, "parm_v4l_codec_enable:1;");
		pbuf += sprintf(pbuf, "parm_v4l_canvas_mem_mode:%d;",
			ctx->config.parm.dec.cfg.canvas_mem_mode);
		pbuf += sprintf(pbuf, "parm_v4l_buffer_margin:%d;",
			ctx->config.parm.dec.cfg.ref_buf_margin);
		pbuf += sprintf(pbuf, "parm_v4l_duration:%d;",
			ctx->config.parm.dec.cfg.duration);
		ctx->config.length = pbuf - ctx->config.buf;
	} else {
		ctx->config.length = vdec_config_default_parms(ctx->config.buf);
	}

	inst->vdec.config	= ctx->config;
	inst->parms.cfg		= ctx->config.parm.dec.cfg;
	inst->parms.parms_status |= V4L2_CONFIG_PARM_DECODE_CFGINFO;
}

/*
 * 从 RV 帧头粗略提取宽高。
 * RV30/RV40 的帧头紧跟在 picture header 之后，此处只做"尽力而为"的估计：
 * 拿不到就沿用默认值，不影响解码（真正宽高由 ucode 解析后回填）。
 */
static void real_try_parse_dimensions(struct vdec_real_inst *inst,
				      const u8 *buf, u32 size)
{
	u32 w = 0, h = 0;

	if (!buf || size < 32)
		return;

	/*
	 * RV30 picture header 的宽高字段位于帧头 0x0C/0x0E 偏移附近，
	 * RV40 类似。此处按 16 位小端读取并做合法性检查，纯属启发式。
	 */
	w = ((u32)buf[12] | ((u32)buf[13] << 8)) & 0x1fff;
	h = ((u32)buf[14] | ((u32)buf[15] << 8)) & 0x1fff;

	if (w >= 64 && w <= 8192 && h >= 64 && h <= 8192) {
		inst->vdec.dec_prop.width  = w;
		inst->vdec.dec_prop.height = h;
		v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_PROT,
			"real parsed dims %ux%u\n", w, h);
	}
}

static struct vdec_pic_info *real_pic_from_prop(struct vdec_real_inst *inst)
{
	struct vdec_pic_info *pic = &inst->vsi->pic;
	u32 w = inst->vdec.dec_prop.width  ? inst->vdec.dec_prop.width  : REAL_DEF_WIDTH;
	u32 h = inst->vdec.dec_prop.height ? inst->vdec.dec_prop.height : REAL_DEF_HEIGHT;

	pic->visible_width	= w;
	pic->visible_height	= h;
	pic->coded_width	= ALIGN(w, 64);
	pic->coded_height	= ALIGN(h, 64);
	pic->y_len_sz		= pic->coded_width * pic->coded_height;
	pic->c_len_sz		= pic->y_len_sz >> 1;

	inst->vsi->crop.left	= 0;
	inst->vsi->crop.top	= 0;
	inst->vsi->crop.width	= w;
	inst->vsi->crop.height	= h;

	return pic;
}

static int vdec_real_init(struct aml_vcodec_ctx *ctx, unsigned long *h_vdec)
{
	struct vdec_real_inst *inst = NULL;
	u32 fmt = VIDEO_DEC_FORMAT_REAL_8;
	int ret = -1;

	inst = aml_media_mem_alloc(sizeof(*inst), GFP_KERNEL);
	if (!inst)
		return -ENOMEM;

	/* RV40 fourcc 对应 RealVideo 9/10，用 real_v9 微码；RV30 用 real_v8 */
	if (ctx->output_pix_fmt == V4L2_PIX_FMT_RV40)
		fmt = VIDEO_DEC_FORMAT_REAL_9;

	inst->vdec.frm_name	= "REAL";
	inst->vdec.video_type	= VFORMAT_REAL;
	inst->vdec.format	= fmt;
	inst->vdec.filp		= ctx->dev->filp;
	inst->vdec.config	= ctx->config;
	inst->vdec.ctx		= ctx;
	inst->ctx		= ctx;

	/* 驱动 vreal_init() 读 sys_info 决定加载 real_v8 还是 real_v9 微码 */
	inst->vdec.dec_prop.format	= fmt;
	inst->vdec.dec_prop.width	= REAL_DEF_WIDTH;
	inst->vdec.dec_prop.height	= REAL_DEF_HEIGHT;
	inst->vdec.dec_prop.rate	= REAL_DEF_RATE;
	/* REAL_8 路径强制要求 param 非空（RPR 表） */
	memset(inst->rpr_tbl, 0, sizeof(inst->rpr_tbl));
	inst->vdec.dec_prop.extra	= 0;
	inst->vdec.dec_prop.param	= inst->rpr_tbl;

	/* real 无 CPU 侧解析器，必须由 ucode（驱动内 rmparser）解析流信息 */
	ctx->param_sets_from_ucode = true;

	vdec_parser_parms(inst);
	/* set play mode.*/
	if (ctx->is_drm_mode)
		inst->vdec.port.flag |= PORT_FLAG_DRM;
	if (ctx->output_dma_mode)
		inst->vdec.port.flag |= PORT_FLAG_DMABUF;

	/* to enable real hw.*/
	inst->vdec.port.type	= PORT_TYPE_VIDEO;

	inst->vsi = aml_media_mem_alloc(sizeof(struct vdec_real_vsi), GFP_KERNEL);
	if (!inst->vsi) {
		ret = -ENOMEM;
		goto err;
	}

	inst->vsi->header_buf = vzalloc(HEADER_BUFFER_SIZE);
	if (!inst->vsi->header_buf) {
		ret = -ENOMEM;
		goto err;
	}

	inst->vsi->dec.dpb_sz = 4;
	real_pic_from_prop(inst);

	init_completion(&inst->comp);
	ctx->ada_ctx	= &inst->vdec;
	*h_vdec		= (unsigned long)inst;

	ret = video_decoder_init(&inst->vdec);
	if (ret) {
		v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_ERROR,
			"vdec_real init err=%d\n", ret);
		goto err;
	}

	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_PROT,
		"real Instance >> %lx, dec_format=%u, fourcc=0x%x\n",
		(ulong) inst, fmt, ctx->output_pix_fmt);

	return 0;

err:
	if (inst && inst->vsi && inst->vsi->header_buf)
		vfree(inst->vsi->header_buf);
	if (inst && inst->vsi)
		aml_media_mem_free(inst->vsi);
	if (inst)
		aml_media_mem_free(inst);
	*h_vdec = 0;

	return ret;
}

static int vdec_real_probe(unsigned long h_vdec,
	struct aml_vcodec_mem *bs)
{
	struct vdec_real_inst *inst = (struct vdec_real_inst *)h_vdec;
	u8 *buf = (u8 *)bs->vaddr;
	u32 size = bs->size;

	if (inst->ctx->output_dma_mode) {
		if (bs->model == VB2_MEMORY_MMAP) {
			struct aml_video_stream *s = (struct aml_video_stream *)buf;

			if ((s->magic != AML_VIDEO_MAGIC) &&
				(s->type != V4L_STREAM_TYPE_MATEDATA))
				return -1;
			real_try_parse_dimensions(inst, s->data, s->len);
		}
	} else {
		real_try_parse_dimensions(inst, buf, size);
	}

	real_pic_from_prop(inst);
	inst->vsi->cur_pic = inst->vsi->pic;

	return 0;
}

static void vdec_real_deinit(unsigned long h_vdec)
{
	struct vdec_real_inst *inst = (struct vdec_real_inst *)h_vdec;

	if (!inst)
		return;

	video_decoder_release(&inst->vdec);

	if (inst->vsi && inst->vsi->header_buf)
		vfree(inst->vsi->header_buf);

	if (inst->vsi)
		aml_media_mem_free(inst->vsi);

	aml_media_mem_free(inst);
}

static int vdec_real_decode(unsigned long h_vdec,
			    struct aml_vcodec_mem *bs, bool *res_chg)
{
	struct vdec_real_inst *inst = (struct vdec_real_inst *)h_vdec;
	struct aml_vdec_adapt *vdec = &inst->vdec;
	u8 *buf = (u8 *)bs->vaddr;
	u32 size = bs->size;
	int ret = -1;

	if (vdec_input_full(vdec))
		return -EAGAIN;

	if (inst->ctx->output_dma_mode) {
		if (bs->model == VB2_MEMORY_MMAP) {
			struct aml_video_stream *s = (struct aml_video_stream *)buf;

			if (s->magic != AML_VIDEO_MAGIC)
				return -1;

			ret = vdec_vframe_write(vdec, s->data, s->len,
						bs->timestamp, 0,
						vdec_vframe_input_free);
		} else if (bs->model == VB2_MEMORY_DMABUF ||
			bs->model == VB2_MEMORY_USERPTR) {
			ret = vdec_vframe_write_with_dma(vdec, bs->addr, size,
						bs->timestamp,
						BUFF_IDX(bs, bs->index),
						vdec_vframe_input_free, inst->ctx);
		}
	} else {
		ret = vdec_vframe_write(vdec, buf, size, bs->timestamp, 0,
					vdec_vframe_input_free);
	}

	return ret;
}

static int vdec_real_get_param(unsigned long h_vdec,
			       enum vdec_get_param_type type, void *out)
{
	int ret = 0;
	struct vdec_real_inst *inst = (struct vdec_real_inst *)h_vdec;

	if (!inst) {
		v4l_dbg(NULL, V4L_DEBUG_CODEC_ERROR,
			"the real inst of dec is invalid.\n");
		return -1;
	}

	switch (type) {
	case GET_PARAM_PIC_INFO:
		get_pic_info(inst, out);
		break;
	case GET_PARAM_DPB_SIZE:
		get_dpb_size(inst, out);
		break;
	case GET_PARAM_CROP_INFO:
		get_crop_info(inst, out);
		break;
	case GET_PARAM_DW_MODE:
	{
		unsigned int *mode = out;
		*mode = DM_YUV_ONLY;
		break;
	}
	case GET_PARAM_TW_MODE:
	{
		unsigned int *mode = out;
		*mode = DM_INVALID;
		break;
	}
	default:
		v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_ERROR,
			"invalid get parameter type=%d\n", type);
		ret = -EINVAL;
	}

	return ret;
}

static void set_param_ps_info(struct vdec_real_inst *inst,
	struct aml_vdec_ps_infos *ps)
{
	struct vdec_pic_info *pic = &inst->vsi->pic;
	struct vdec_real_dec_info *dec = &inst->vsi->dec;
	struct v4l2_rect *rect = &inst->vsi->crop;

	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_PROT, "%s in\n", __func__);

	pic->visible_width	= ps->visible_width;
	pic->visible_height	= ps->visible_height;

	rect->left		= 0;
	rect->top		= 0;
	rect->width		= pic->visible_width;
	rect->height		= pic->visible_height;

	pic->coded_width	= ps->coded_width;
	pic->coded_height	= ps->coded_height;
	pic->y_len_sz		= pic->coded_width * pic->coded_height;
	pic->c_len_sz		= pic->y_len_sz >> 1;

	pic->dpb_frames		= ps->dpb_frames;
	pic->dpb_margin		= ps->dpb_margin;
	pic->vpp_margin		= ps->dpb_margin;
	dec->dpb_sz		= ps->dpb_size;
	pic->field		= ps->field;

	/* 同步回 sys_info，供 amvdec_real.ko 的后续分辨率判断使用 */
	inst->vdec.dec_prop.width	= ps->visible_width;
	inst->vdec.dec_prop.height	= ps->visible_height;

	inst->parms.ps	= *ps;
	inst->parms.parms_status |= V4L2_CONFIG_PARM_DECODE_PSINFO;

	complete(&inst->comp);

	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_PRINFO,
		"real from ucode: visible(%d x %d), coded(%d x %d)\n",
		ps->visible_width, ps->visible_height,
		ps->coded_width, ps->coded_height);
}

static void set_param_write_sync(struct vdec_real_inst *inst)
{
	complete(&inst->comp);
}

static void set_pic_info(struct vdec_real_inst *inst,
	struct vdec_pic_info *pic)
{
	inst->vsi->pic = *pic;
}

static void set_param_post_event(struct vdec_real_inst *inst, u32 *event,
				 struct set_param_info *param)
{
	aml_vdec_dispatch_event(inst->ctx, *event);
	v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_PROT,
		"real post event: %d\n", *event);
}

static int vdec_real_set_param(unsigned long h_vdec,
	enum vdec_set_param_type type, void *in, struct set_param_info *param)
{
	int ret = 0;
	struct vdec_real_inst *inst = (struct vdec_real_inst *)h_vdec;

	if (!inst) {
		v4l_dbg(NULL, V4L_DEBUG_CODEC_ERROR,
			"the real inst of dec is invalid.\n");
		return -1;
	}

	switch (type) {
	case SET_PARAM_WRITE_FRAME_SYNC:
		set_param_write_sync(inst);
		break;
	case SET_PARAM_PS_INFO:
		set_param_ps_info(inst, in);
		break;
	case SET_PARAM_PIC_INFO:
		set_pic_info(inst, in);
		break;
	case SET_PARAM_POST_EVENT:
		set_param_post_event(inst, in, param);
		break;
	default:
		v4l_dbg(inst->ctx, V4L_DEBUG_CODEC_ERROR,
			"invalid set parameter type=%d\n", type);
		ret = -EINVAL;
	}

	return ret;
}

static struct vdec_common_if vdec_real_if = {
	.init		= vdec_real_init,
	.probe		= vdec_real_probe,
	.decode		= vdec_real_decode,
	.get_param	= vdec_real_get_param,
	.set_param	= vdec_real_set_param,
	.deinit		= vdec_real_deinit,
};

struct vdec_common_if *get_real_dec_comm_if(void);

struct vdec_common_if *get_real_dec_comm_if(void)
{
	return &vdec_real_if;
}
