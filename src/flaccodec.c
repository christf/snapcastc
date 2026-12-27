#include "flaccodec.h"
#include "alloc.h"
#include "pcmchunk.h"
#include "util.h"

#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>

#include <limits.h>
#include <string.h>

#define FLAC_BUFFER_INITIAL_CAPACITY 4096
#define FLAC_COMPRESSION_LEVEL 8
#define FLAC_MAX_CHANNELS 8
#define FLAC_MAX_DECODED_PCM_SIZE (UINT16_MAX * 8)

typedef struct {
	flaccodec_ctx *ctx;
	size_t len;
} flac_encode_arg;

static bool flac_grow_buffer(uint8_t **buf, size_t *capacity, size_t needed) {
	if (needed <= *capacity)
		return true;
	if (needed > SIZE_MAX / 2)
		return false;

	size_t new_capacity = *capacity ? *capacity : FLAC_BUFFER_INITIAL_CAPACITY;
	while (new_capacity < needed) {
		if (new_capacity > SIZE_MAX / 2) {
			new_capacity = needed;
			break;
		}
		new_capacity *= 2;
	}

	uint8_t *grown = snap_realloc(*buf, new_capacity);
	*buf = grown;
	*capacity = new_capacity;
	return true;
}

static FLAC__StreamEncoderWriteStatus flac_encode_write_cb(const FLAC__StreamEncoder *encoder, const FLAC__byte buffer[], size_t bytes,
							   uint32_t samples, uint32_t current_frame, void *client_data) {
	(void)encoder;
	(void)samples;
	(void)current_frame;
	flac_encode_arg *arg = client_data;
	if (bytes > SIZE_MAX - arg->len || !flac_grow_buffer(&arg->ctx->out, &arg->ctx->out_capacity, arg->len + bytes)) {
		log_error("encode flac: output buffer overflow\n");
		return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
	}

	memcpy(arg->ctx->out + arg->len, buffer, bytes);
	arg->len += bytes;

	return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

static bool flac_encode_input_valid(const pcmChunk *chunk) {
	if (!chunk || !chunk->data || !chunk->size || !chunk->samples || !chunk->channels || !chunk->frame_size) {
		log_error("encode flac: chunk is empty, cannot encode\n");
		return false;
	}
	if (chunk->frame_size != 2 || chunk->channels > FLAC_MAX_CHANNELS || chunk->size % (chunk->channels * chunk->frame_size) != 0) {
		log_error("encode flac: unsupported PCM format (frame_size %u, channels %u, size %u)\n", chunk->frame_size, chunk->channels,
			  chunk->size);
		return false;
	}
	return true;
}

void encode_flac_handle(flaccodec_ctx *ctx, pcmChunk *chunk) {
	if (!flac_encode_input_valid(chunk))
		return;

	size_t original_size = chunk->size;
	size_t frames = chunk->size / chunk->channels / chunk->frame_size;
	if (frames > UINT32_MAX) {
		log_error("encode flac: too many frames (%zu)\n", frames);
		return;
	}

	FLAC__int32 *pcm = snap_alloc(frames * chunk->channels * sizeof(*pcm));
	for (size_t i = 0; i < frames * chunk->channels; i++)
		pcm[i] = ((int16_t *)chunk->data)[i];

	flac_encode_arg arg = {.ctx = ctx};
	FLAC__StreamEncoder *encoder = FLAC__stream_encoder_new();
	FLAC__bool ok = encoder && FLAC__stream_encoder_set_channels(encoder, chunk->channels) &&
			FLAC__stream_encoder_set_sample_rate(encoder, chunk->samples) &&
			FLAC__stream_encoder_set_bits_per_sample(encoder, chunk->frame_size * 8) &&
			FLAC__stream_encoder_set_compression_level(encoder, FLAC_COMPRESSION_LEVEL);

	if (ok)
		ok = FLAC__stream_encoder_init_stream(encoder, flac_encode_write_cb, NULL, NULL, NULL, &arg) == FLAC__STREAM_ENCODER_INIT_STATUS_OK;
	if (ok)
		ok = FLAC__stream_encoder_process_interleaved(encoder, pcm, (uint32_t)frames);
	if (ok)
		ok = FLAC__stream_encoder_finish(encoder);

	free(pcm);
	if (encoder)
		FLAC__stream_encoder_delete(encoder);

	if (!ok) {
		log_error("encode flac: encoding failed\n");
		return;
	}

	if (arg.len == 0 || arg.len > UINT16_MAX) {
		log_error("encode flac: encoded size %zu is outside the uint16 payload limit\n", arg.len);
		return;
	}

	chunk->data = ctx->out;
	chunk->size = arg.len;
	chunk->codec = CODEC_FLAC;

	log_debug("encode flac: %zu PCM bytes encoded to %zu FLAC bytes\n", original_size, arg.len);
}

void flaccodec_ctx_free(flaccodec_ctx *ctx) {
	if (ctx) {
		free(ctx->out);
		ctx->out = NULL;
		ctx->out_capacity = 0;
	}
}

typedef struct {
	const uint8_t *in;
	size_t in_len;
	size_t in_pos;
	uint8_t *out;
	size_t out_len;
	size_t out_capacity;
	uint32_t streaminfo_rate;
	uint32_t streaminfo_channels;
	uint32_t streaminfo_bps;
	bool streaminfo_seen;
} flac_decode_arg;

static FLAC__StreamDecoderReadStatus flac_decode_read_cb(const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes, void *client_data) {
	(void)decoder;
	flac_decode_arg *arg = client_data;
	size_t available = arg->in_len - arg->in_pos;

	*bytes = *bytes < available ? *bytes : available;
	if (*bytes) {
		memcpy(buffer, arg->in + arg->in_pos, *bytes);
		arg->in_pos += *bytes;
		return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
	}
	return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
}

static FLAC__StreamDecoderWriteStatus flac_decode_write_cb(const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
							   const FLAC__int32 *const buffer[], void *client_data) {
	(void)decoder;
	flac_decode_arg *arg = client_data;
	uint32_t blocksize = frame->header.blocksize;
	uint32_t channels = frame->header.channels;

	if (!blocksize || !channels || channels > FLAC_MAX_CHANNELS || blocksize > FLAC__MAX_BLOCK_SIZE)
		return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;

	if ((size_t)blocksize > SIZE_MAX / channels / sizeof(int16_t))
		return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;

	size_t frame_bytes = (size_t)blocksize * channels * sizeof(int16_t);
	if (frame_bytes > FLAC_MAX_DECODED_PCM_SIZE || frame_bytes > SIZE_MAX - arg->out_len)
		return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;

	size_t needed = arg->out_len + frame_bytes;
	if (!flac_grow_buffer(&arg->out, &arg->out_capacity, needed))
		return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;

	int16_t *out = (int16_t *)(arg->out + arg->out_len);
	for (uint32_t s = 0; s < blocksize; s++) {
		for (uint32_t c = 0; c < channels; c++)
			out[s * channels + c] = (int16_t)buffer[c][s];
	}
	arg->out_len = needed;

	return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void flac_decode_metadata_cb(const FLAC__StreamDecoder *decoder, const FLAC__StreamMetadata *metadata, void *client_data) {
	(void)decoder;
	if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
		flac_decode_arg *arg = client_data;
		arg->streaminfo_rate = metadata->data.stream_info.sample_rate;
		arg->streaminfo_channels = metadata->data.stream_info.channels;
		arg->streaminfo_bps = metadata->data.stream_info.bits_per_sample;
		arg->streaminfo_seen = true;
	}
}

static void flac_decode_error_cb(const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status, void *client_data) {
	(void)decoder;
	(void)client_data;
	log_error("decode flac: decoder error: %s\n", FLAC__StreamDecoderErrorStatusString[status]);
}

void decode_flac_handle(pcmChunk *chunk) {
	flac_decode_arg arg = {};
	FLAC__bool ok = false;

	if (chunk->frame_size == 2 && chunk->channels <= FLAC_MAX_CHANNELS && chunk->data && chunk->size && chunk->channels && chunk->frame_size) {
		arg.in = chunk->data;
		arg.in_len = chunk->size;

		FLAC__StreamDecoder *decoder = FLAC__stream_decoder_new();
		if (decoder &&
		    FLAC__stream_decoder_init_stream(decoder, flac_decode_read_cb, NULL, NULL, NULL, NULL, flac_decode_write_cb,
						     flac_decode_metadata_cb, flac_decode_error_cb, &arg) == FLAC__STREAM_DECODER_INIT_STATUS_OK) {
			ok = FLAC__stream_decoder_process_until_end_of_stream(decoder) && arg.streaminfo_seen && arg.out_len > 0 &&
			     arg.out_len <= UINT16_MAX && arg.streaminfo_rate == chunk->samples && arg.streaminfo_channels == chunk->channels &&
			     arg.streaminfo_bps == chunk->frame_size * 8;
			FLAC__stream_decoder_finish(decoder);
		} else {
			log_error("decode flac: could not initialize decoder\n");
		}
		if (decoder)
			FLAC__stream_decoder_delete(decoder);
	} else {
		log_error("decode flac: chunk is empty or has an invalid format, cannot decode\n");
	}

	if (ok) {
		free(chunk->data);
		chunk->size = arg.out_len;
		chunk->data = arg.out;
		chunk->codec = CODEC_PCM;
	} else {
		free(arg.out);
		free(chunk->data);
		pcmChunk empty = {
		    .samples = chunk->samples,
		    .channels = chunk->channels,
		    .frame_size = chunk->frame_size,
		};
		get_emptychunk(&empty, EMPTY_CHUNK_SIZE_MS);
		log_error("decode flac failed: degrading chunk to empty\n");
		chunk->data = empty.data;
		chunk->size = empty.size;
		chunk->codec = CODEC_PCM;
	}
}
