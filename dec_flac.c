/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / FLAC audio decoder filter
 *  based on libFLAC (https://xiph.org/flac/)
 *
 *  A packet is either a whole file, from the reframer, or the frames of a
 *  container (MP4, Matroska), whose headers are in the decoder configuration:
 *  these are put back in front of each packet, so that both are read alike.
 *
 */

#include <gpac/filters.h>
#include <string.h>
#include <stdio.h>

#include "FLAC/stream_decoder.h"

typedef struct
{
	const u8 *data;
	u32 size, pos;
} FlacMemHandle;

typedef struct
{
	GF_FilterPid *ipid, *opid;

	Bool is_playing;
	u32 src_timescale;
	u32 codec_id;

	u32 sample_rate, num_channels, bits_per_sample;
	u64 total_samples;

	/* samples of 2, 3 or 4 bytes: 16 bits, or what the file has when it is more */
	u8 *out_buf;
	u32 out_alloc, out_pos;
	u32 sample_size;
	Bool has_error;

	FlacMemHandle mem;

	/* the headers of a container, as at the start of a file, NULL for a file */
	u8 *head;
	u32 head_size;
	/* what the output was last declared with */
	u32 out_rate, out_channels, out_size;
} GF_FLACDecCtx;

/* the most a packet may decode to, in bytes */
#define FLACDEC_MAX_OUT 0x7FFFFFFF

static u32 flacdec_sample_size(u32 bits)
{
	return (bits > 24) ? 4 : (bits > 16) ? 3 : 2;
}

static u32 flacdec_format(u32 sample_size)
{
	return (sample_size == 4) ? GF_AUDIO_FMT_S32 : (sample_size == 3) ? GF_AUDIO_FMT_S24 : GF_AUDIO_FMT_S16;
}

static FLAC__StreamDecoderWriteStatus flacdec_write_cb(const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame, const FLAC__int32 *const buffer[], void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	u32 i, ch, nb_ch = frame->header.channels;
	u32 blocksize = frame->header.blocksize;
	/* each sample is put at the top of 32 bits, whose first bytes are kept */
	u32 bits = frame->header.bits_per_sample;
	u32 up = (bits && (bits < 32)) ? 32 - bits : 0;
	u32 width = ctx->sample_size;
	u64 need = (u64)blocksize * nb_ch * width;
	u8 *out;
	(void)decoder;

	/* the output has the channels of the headers */
	if (nb_ch != ctx->num_channels)
	{
		ctx->has_error = GF_TRUE;
		return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
	}
	if (ctx->out_pos + need > ctx->out_alloc)
	{
		u64 want = (u64)ctx->out_alloc * 2 + need;
		u8 *more = (want < FLACDEC_MAX_OUT) ? (u8 *)gf_realloc(ctx->out_buf, (u32)want) : NULL;
		if (!more)
		{
			ctx->has_error = GF_TRUE;
			return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
		}
		ctx->out_buf = more;
		ctx->out_alloc = (u32)want;
	}

	out = ctx->out_buf + ctx->out_pos;
	for (i = 0; i < blocksize; i++)
	{
		for (ch = 0; ch < nb_ch; ch++)
		{
			u32 v = (u32)buffer[ch][i] << up;
			if (width == 4)
				*out++ = (u8)v;
			if (width >= 3)
				*out++ = (u8)(v >> 8);
			*out++ = (u8)(v >> 16);
			*out++ = (u8)(v >> 24);
		}
	}
	ctx->out_pos += (u32)need;
	return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void flacdec_metadata_cb(const FLAC__StreamDecoder *decoder, const FLAC__StreamMetadata *metadata, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	(void)decoder;
	if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO)
	{
		ctx->sample_rate = metadata->data.stream_info.sample_rate;
		ctx->num_channels = metadata->data.stream_info.channels;
		ctx->bits_per_sample = metadata->data.stream_info.bits_per_sample;
		ctx->total_samples = metadata->data.stream_info.total_samples;
	}
}

static void flacdec_error_cb(const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	(void)decoder;
	(void)status;
	ctx->has_error = GF_TRUE;
}

/* memory-backed IO callbacks, mirroring filters/libtiff/tiff_mem_io.h's approach.
 * client_data is the GF_FLACDecCtx (shared with write/metadata/error callbacks),
 * not a bare FlacMemHandle - the handle lives at ctx->mem. */
static FLAC__StreamDecoderReadStatus flacdec_mem_read_cb(const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	FlacMemHandle *h = &ctx->mem;
	u32 avail = h->size - h->pos;
	u32 to_copy = (u32)*bytes;
	(void)decoder;
	if (avail == 0)
	{
		*bytes = 0;
		return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
	}
	if (to_copy > avail)
		to_copy = avail;
	memcpy(buffer, h->data + h->pos, to_copy);
	h->pos += to_copy;
	*bytes = to_copy;
	return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderSeekStatus flacdec_mem_seek_cb(const FLAC__StreamDecoder *decoder, FLAC__uint64 absolute_byte_offset, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	FlacMemHandle *h = &ctx->mem;
	(void)decoder;
	if (absolute_byte_offset > h->size)
		return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
	h->pos = (u32)absolute_byte_offset;
	return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus flacdec_mem_tell_cb(const FLAC__StreamDecoder *decoder, FLAC__uint64 *absolute_byte_offset, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	FlacMemHandle *h = &ctx->mem;
	(void)decoder;
	*absolute_byte_offset = h->pos;
	return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus flacdec_mem_length_cb(const FLAC__StreamDecoder *decoder, FLAC__uint64 *stream_length, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	FlacMemHandle *h = &ctx->mem;
	(void)decoder;
	*stream_length = h->size;
	return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool flacdec_mem_eof_cb(const FLAC__StreamDecoder *decoder, void *client_data)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)client_data;
	FlacMemHandle *h = &ctx->mem;
	(void)decoder;
	return (h->pos >= h->size) ? true : false;
}

/* The headers a container gives: "fLaC" and the metadata blocks, or the blocks
 * without these four letters, or the content of the first block alone. Only the
 * first block, STREAMINFO, is kept. */
static GF_Err flacdec_set_head(GF_FLACDecCtx *ctx, const u8 *dsi, u32 size)
{
	static const u8 start[8] = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};

	if ((size >= 4) && !memcmp(dsi, start, 4))
	{
		dsi += 4;
		size -= 4;
	}
	if (size >= 38)
	{
		if ((dsi[0] & 0x7F) || dsi[1] || dsi[2] || (dsi[3] != 34))
			return GF_NON_COMPLIANT_BITSTREAM;
		dsi += 4;
	}
	else if (size != 34)
		return GF_NON_COMPLIANT_BITSTREAM;

	gf_free(ctx->head);
	ctx->head_size = 0;
	ctx->head = (u8 *)gf_malloc(42);
	if (!ctx->head)
		return GF_OUT_OF_MEM;
	memcpy(ctx->head, start, 8);
	memcpy(ctx->head + 8, dsi, 34);
	ctx->head_size = 42;
	return GF_OK;
}

/* the channels of FLAC, in the order of a WAV file */
static u64 flacdec_layout(u32 nb_ch)
{
	const u64 front = GF_AUDIO_CH_FRONT_LEFT | GF_AUDIO_CH_FRONT_RIGHT;
	const u64 side = GF_AUDIO_CH_SIDE_SURROUND_LEFT | GF_AUDIO_CH_SIDE_SURROUND_RIGHT;
	const u64 rear = GF_AUDIO_CH_REAR_SURROUND_LEFT | GF_AUDIO_CH_REAR_SURROUND_RIGHT;
	const u64 mid = GF_AUDIO_CH_FRONT_CENTER;
	const u64 low = GF_AUDIO_CH_LFE;

	switch (nb_ch)
	{
	case 1: return mid;
	case 2: return front;
	case 3: return front | mid;
	case 4: return front | rear;
	case 5: return front | mid | rear;
	case 6: return front | mid | low | rear;
	case 7: return front | mid | low | GF_AUDIO_CH_REAR_CENTER | side;
	default: return front | mid | low | rear | side;
	}
}

static GF_Err flacdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *prop;
	u32 size = 2, rate = 0, channels = 0;
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_CODECID);
	if (!prop)
		return GF_NOT_SUPPORTED;
	ctx->ipid = pid;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_DECODER_CONFIG);
	if (prop && prop->value.data.ptr && prop->value.data.size)
	{
		GF_Err e = flacdec_set_head(ctx, prop->value.data.ptr, prop->value.data.size);
		if (e)
			return e;
		/* what comes out has to be told before the graph is built: an encoder that
		 * takes 16 bits only then gets a converter in front of it */
		size = flacdec_sample_size((((ctx->head[20] & 1) << 4) | (ctx->head[21] >> 4)) + 1);
		rate = (ctx->head[18] << 12) | (ctx->head[19] << 4) | (ctx->head[20] >> 4);
		channels = ((ctx->head[20] >> 1) & 7) + 1;
	}

	if (!ctx->opid)
	{
		ctx->opid = gf_filter_pid_new(filter);
	}

	// copy properties at init or reconfig
	gf_filter_pid_copy_properties(ctx->opid, ctx->ipid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(flacdec_format(size)));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	if (rate)
	{
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(rate));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(channels));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CHANNEL_LAYOUT, &PROP_LONGUINT(flacdec_layout(channels)));
	}
	ctx->out_rate = ctx->out_channels = ctx->out_size = 0;

	return GF_OK;
}

static GF_Err flacdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck, *dst_pck;
	u8 *data, *output;
	u8 *joined = NULL;
	Bool framed;
	u32 size, out_size, frame_size;
	FLAC__StreamDecoder *decoder;
	FLAC__StreamDecoderInitStatus init_status;
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)gf_filter_get_udta(filter);

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	data = (u8 *)gf_filter_pck_get_data(pck, &size);

	if (!data)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_IO_ERR;
	}

	if (ctx->head && ((size < 4) || memcmp(data, "fLaC", 4)))
	{
		joined = (u8 *)gf_malloc(ctx->head_size + size);
		if (!joined)
		{
			gf_filter_pid_drop_packet(ctx->ipid);
			return GF_OUT_OF_MEM;
		}
		memcpy(joined, ctx->head, ctx->head_size);
		memcpy(joined + ctx->head_size, data, size);
		data = joined;
		size += ctx->head_size;
	}

	decoder = FLAC__stream_decoder_new();
	if (!decoder)
	{
		gf_free(joined);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OUT_OF_MEM;
	}
	FLAC__stream_decoder_set_metadata_respond(decoder, FLAC__METADATA_TYPE_STREAMINFO);

	memset(&ctx->mem, 0, sizeof(ctx->mem));
	ctx->mem.data = data;
	ctx->mem.size = size;

	ctx->sample_rate = ctx->num_channels = ctx->bits_per_sample = 0;
	ctx->total_samples = 0;
	ctx->has_error = GF_FALSE;

	init_status = FLAC__stream_decoder_init_stream(decoder,
		flacdec_mem_read_cb, flacdec_mem_seek_cb, flacdec_mem_tell_cb, flacdec_mem_length_cb, flacdec_mem_eof_cb,
		flacdec_write_cb, flacdec_metadata_cb, flacdec_error_cb, ctx);


	if (init_status != FLAC__STREAM_DECODER_INIT_STATUS_OK)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[FLAC] init_stream failed: %s\n", FLAC__StreamDecoderInitStatusString[init_status]));
		FLAC__stream_decoder_delete(decoder);
		gf_free(joined);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_NON_COMPLIANT_BITSTREAM;
	}

	if (!FLAC__stream_decoder_process_until_end_of_metadata(decoder))
	{
		FLAC__stream_decoder_finish(decoder);
		FLAC__stream_decoder_delete(decoder);
		gf_free(joined);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_NON_COMPLIANT_BITSTREAM;
	}


	if (!ctx->sample_rate || !ctx->num_channels)
	{
		FLAC__stream_decoder_finish(decoder);
		FLAC__stream_decoder_delete(decoder);
		gf_free(joined);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_NON_COMPLIANT_BITSTREAM;
	}

	/* the length is that of the whole stream, or unknown, or wrong in a damaged
	 * file: the buffer starts small and grows */
	ctx->sample_size = flacdec_sample_size(ctx->bits_per_sample);
	frame_size = ctx->num_channels * ctx->sample_size;
	ctx->out_alloc = 16384 * frame_size;
	if (!joined && (ctx->total_samples / 64 < size) && (ctx->total_samples * frame_size < FLACDEC_MAX_OUT))
		ctx->out_alloc = (u32)(ctx->total_samples * frame_size) + 1;
	ctx->out_pos = 0;
	ctx->out_buf = (u8 *)gf_malloc(ctx->out_alloc);
	if (!ctx->out_buf)
	{
		FLAC__stream_decoder_finish(decoder);
		FLAC__stream_decoder_delete(decoder);
		gf_free(joined);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OUT_OF_MEM;
	}

	FLAC__stream_decoder_process_until_end_of_stream(decoder);

	FLAC__stream_decoder_finish(decoder);
	FLAC__stream_decoder_delete(decoder);
	framed = joined ? GF_TRUE : GF_FALSE;
	gf_free(joined);

	if (!ctx->out_pos)
	{
		/* a damaged packet: the next one may be right */
		gf_free(ctx->out_buf);
		ctx->out_buf = NULL;
		gf_filter_pid_drop_packet(ctx->ipid);
		return framed ? GF_OK : GF_NON_COMPLIANT_BITSTREAM;
	}

	if ((ctx->out_rate != ctx->sample_rate) || (ctx->out_channels != ctx->num_channels)
		|| (ctx->out_size != ctx->sample_size))
	{
		ctx->out_rate = ctx->sample_rate;
		ctx->out_channels = ctx->num_channels;
		ctx->out_size = ctx->sample_size;
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(flacdec_format(ctx->sample_size)));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(ctx->sample_rate));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(ctx->num_channels));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CHANNEL_LAYOUT, &PROP_LONGUINT(flacdec_layout(ctx->num_channels)));
	}

	out_size = ctx->out_pos;
	dst_pck = gf_filter_pck_new_alloc(ctx->opid, out_size, &output);
	if (!dst_pck)
	{
		gf_free(ctx->out_buf);
		ctx->out_buf = NULL;
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OUT_OF_MEM;
	}
	memcpy(output, ctx->out_buf, out_size);
	gf_free(ctx->out_buf);
	ctx->out_buf = NULL;

	gf_filter_pck_merge_properties(pck, dst_pck);
	gf_filter_pck_set_dependency_flags(dst_pck, 0);
	gf_filter_pck_send(dst_pck);

	gf_filter_pid_drop_packet(ctx->ipid);
	return GF_OK;
}

static void flacdec_finalize(GF_Filter *filter)
{
	GF_FLACDecCtx *ctx = (GF_FLACDecCtx *)gf_filter_get_udta(filter);
	gf_free(ctx->head);
}

static const GF_FilterCapability FLACDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_FLAC),
		CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_UNFRAMED, GF_TRUE),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister FLACDecoderRegister = {
	.name = "flacdec",
	GF_FS_SET_DESCRIPTION("FLAC decoder")
		GF_FS_SET_HELP("This filter decodes FLAC audio using libFLAC, from a file or from the packets of a container.")
			.private_size = sizeof(GF_FLACDecCtx),
	SETCAPS(FLACDecCaps),
	.configure_pid = flacdec_configure_pid,
	.process = flacdec_process,
	.finalize = flacdec_finalize,
};

const GF_FilterRegister * EMSCRIPTEN_KEEPALIVE flacdec_register(GF_FilterSession *session)
{
	return &FLACDecoderRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_flacdec(void) {
    gf_filter_auto_register("flacdec", flacdec_register);
}
