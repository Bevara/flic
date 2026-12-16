/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / decoder filter for Autodesk Animator files
 *  (.fli, .flc, .flx).
 *
 *  The filter takes the whole file and works like a demuxer: its output pid is
 *  created once the header has been read, so that the size of the picture is
 *  known when the graph is resolved. It then gives one picture per process
 *  call, as 24-bit RGB, with a column or a row added when a dimension is odd,
 *  as the 4:2:0 conversion that comes before a video encoder needs even ones.
 *  The decoder is in flic.c.
 */

#include <emscripten/emscripten.h>
#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include "flic.h"

typedef struct
{
	GF_FilterPid *ipid, *opid;
	GF_FilterPacket *file; /* kept while flic.c reads from it */
	Flic *flic;
	u32 out_width, out_height;
	u64 cts;
	u32 nb_bad;
	Bool done;
} GF_FlicCtx;

static void flicdec_reset(GF_FlicCtx *ctx)
{
	flic_close(ctx->flic);
	ctx->flic = NULL;
	if (ctx->file)
		gf_filter_pck_unref(ctx->file);
	ctx->file = NULL;
}

static GF_Err flicdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_FlicCtx *ctx = gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
			gf_filter_pid_remove(ctx->opid);
		ctx->opid = ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	ctx->ipid = pid;
	/* the whole file in one packet */
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	return GF_OK;
}

static Bool flicdec_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	if (evt->base.type == GF_FEVT_PLAY)
		gf_filter_post_process_task(filter);
	return GF_FALSE;
}

static GF_Err flicdec_open(GF_Filter *filter, GF_FlicCtx *ctx)
{
	const FlicInfo *info;
	const u8 *data;
	u32 size;
	int err;

	data = gf_filter_pck_get_data(ctx->file, &size);
	ctx->flic = flic_open(data, data ? size : 0, &err);
	if (!ctx->flic)
	{
		if (err == FLIC_ERR_MEMORY)
			return GF_OUT_OF_MEM;
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[FlicDec] %s\n", err == FLIC_ERR_VARIANT ? "Not an FLI or FLC file, or a variant that is not supported" : "Damaged FLI or FLC file"));
		return err == FLIC_ERR_VARIANT ? GF_NOT_SUPPORTED : GF_NON_COMPLIANT_BITSTREAM;
	}
	info = flic_info(ctx->flic);
	ctx->out_width = info->width + (info->width & 1);
	ctx->out_height = info->height + (info->height & 1);

	ctx->opid = gf_filter_pid_new(filter);
	if (!ctx->opid)
		return GF_OUT_OF_MEM;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_RGB));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(ctx->out_width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(ctx->out_height));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(ctx->out_width * 3));
	if (info->sar_num != info->sar_den)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_SAR, &PROP_FRAC_INT(info->sar_num, info->sar_den));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(info->timescale));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_FPS, &PROP_FRAC_INT(info->timescale, info->frame_duration));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NB_FRAMES, &PROP_UINT(info->frames));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DURATION, &PROP_FRAC64_INT((s64)info->duration, info->timescale));
	return GF_OK;
}

static GF_Err flicdec_process(GF_Filter *filter)
{
	GF_FlicCtx *ctx = gf_filter_get_udta(filter);
	const FlicInfo *info;
	GF_FilterPacket *pck;
	u8 *out;
	u32 y, duration, line;
	int err;

	if (ctx->done)
		return GF_EOS;

	if (!ctx->flic)
	{
		GF_Err e;
		if (!ctx->ipid)
			return GF_OK;
		pck = gf_filter_pid_get_packet(ctx->ipid);
		if (!pck)
		{
			if (!gf_filter_pid_is_eos(ctx->ipid))
				return GF_OK;
			ctx->done = GF_TRUE;
			return GF_EOS;
		}
		ctx->file = pck;
		gf_filter_pck_ref(&ctx->file);
		gf_filter_pid_drop_packet(ctx->ipid);
		e = flicdec_open(filter, ctx);
		if (e)
		{
			flicdec_reset(ctx);
			ctx->done = GF_TRUE;
			return e;
		}
	}

	if (gf_filter_pid_would_block(ctx->opid))
		return GF_OK;

	if (!flic_next(ctx->flic, &duration, &err))
	{
		if (ctx->nb_bad)
			GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[FlicDec] %u damaged pictures, decoded in part\n", ctx->nb_bad));
		gf_filter_pid_set_eos(ctx->opid);
		flicdec_reset(ctx);
		ctx->done = GF_TRUE;
		return GF_EOS;
	}
	if (err)
		ctx->nb_bad++; /* what could be read is in the picture: show it rather than stop */

	info = flic_info(ctx->flic);
	line = ctx->out_width * 3;
	pck = gf_filter_pck_new_alloc(ctx->opid, line * ctx->out_height, &out);
	if (!pck)
		return GF_OUT_OF_MEM;
	flic_rgb(ctx->flic, out, line);
	if (ctx->out_width > info->width)
		for (y = 0; y < info->height; y++)
			memcpy(out + y * line + line - 3, out + y * line + line - 6, 3);
	if (ctx->out_height > info->height)
		memcpy(out + info->height * line, out + (info->height - 1) * line, line);

	gf_filter_pck_set_cts(pck, ctx->cts);
	gf_filter_pck_set_duration(pck, duration);
	gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1); /* a whole picture, whatever the frame held */
	gf_filter_pck_send(pck);
	ctx->cts += duration;

	gf_filter_post_process_task(filter);
	return GF_OK;
}

static void flicdec_finalize(GF_Filter *filter)
{
	flicdec_reset(gf_filter_get_udta(filter));
}

static const GF_FilterCapability FlicDecCaps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
	CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "fli|flc|flx"),
	/* the last one is registered for another format with the extension .flx:
	 * web servers send it for these files too, and it then counts more than
	 * the extension */
	CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "video/fli|video/x-fli|video/flc|video/x-flc|video/x-flic|text/vnd.fmi.flexstor"),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister FlicDecRegister = {
	.name = "flicdec",
	GF_FS_SET_DESCRIPTION("Autodesk Animator FLI and FLC decoder")
	GF_FS_SET_HELP("This filter decodes Autodesk Animator files (FLI, FLC and FLX) to RGB, in 256 colours or with 15, 16 or 24 bits per pixel.")
	.private_size = sizeof(GF_FlicCtx),
	SETCAPS(FlicDecCaps),
	.configure_pid = flicdec_configure_pid,
	.process = flicdec_process,
	.process_event = flicdec_process_event,
	.finalize = flicdec_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE flicdec_register(GF_FilterSession *session)
{
	return &FlicDecRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_flicdec(void) {
	gf_filter_auto_register("flicdec", flicdec_register);
}
