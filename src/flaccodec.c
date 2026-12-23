#include "flaccodec.h"
#include "alloc.h"
#include "pcmchunk.h"
#include "util.h"

#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>

#include <string.h>

typedef struct {
	flaccodec_ctx *ctx;
	size_t len;
} flac_encode_arg;

static FLAC__StreamEncoderWriteStatus flac_encode_write_cb(const FLAC__StreamEncoder *encoder, const FLAC__byte buffer[], size_t bytes,
							   uint32_t samples, uint32_t current_frame, void *client_data) {
	flac_encode_arg *arg = client_data;
	size_t needed = arg->len + bytes;

	if (needed > arg->ctx->out_capacity) {
		size_t capacity = arg->ctx->out_capacity ? arg->ctx->out_capacity : 4096;
		while (capacity < needed)
			capacity *= 2;
		arg->ctx->out = snap_realloc(arg->ctx->out, capacity);
		arg->ctx->out_capacity = capacity;
	}

	memcpy(arg->ctx->out + arg->len, buffer, bytes);
	arg->len += bytes;

	return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

// every chunk is an independent stream: a fresh encoder per chunk, so a lost packet can never corrupt decoder state
void encode_flac_handle(flaccodec_ctx *ctx, pcmChunk *chunk) {
	if (!chunk || !chunk->data || !chunk->size || !chunk->channels || !chunk->frame_size) {
		log_error("encode flac: chunk is empty, cannot encode\n");
		return;
	}

	size_t frames = chunk->size / chunk->channels / chunk->frame_size;
	FLAC__int32 pcm[frames * chunk->channels];
	for (size_t i = 0; i < frames * chunk->channels; i++)
		pcm[i] = ((int16_t *)chunk->data)[i];

	flac_encode_arg arg = {.ctx = ctx};
	FLAC__StreamEncoder *encoder = FLAC__stream_encoder_new();
	FLAC__bool ok = encoder && FLAC__stream_encoder_set_channels(encoder, chunk->channels) &&
			FLAC__stream_encoder_set_sample_rate(encoder, chunk->samples) &&
			FLAC__stream_encoder_set_bits_per_sample(encoder, 16) &&
			FLAC__stream_encoder_set_compression_level(encoder, 8);

	if (ok)
		ok = FLAC__stream_encoder_init_stream(encoder, flac_encode_write_cb, NULL, NULL, NULL, &arg) ==
		     FLAC__STREAM_ENCODER_INIT_STATUS_OK;
	if (ok)
		ok = FLAC__stream_encoder_process_interleaved(encoder, pcm, frames);
	if (ok)
		ok = FLAC__stream_encoder_finish(encoder);

	if (encoder)
		FLAC__stream_encoder_delete(encoder);

	if (!ok) {
		log_error("encode flac: encoding failed, dropping the chunk\n");
		return;
	}

	// pcmChunk.size is uint16_t; anything larger would be truncated into a corrupt packet
	if (arg.len > UINT16_MAX) {
		log_error("encode flac: encoded size %zu exceeds the uint16 payload limit\n", arg.len);
		return;
	}

	chunk->data = ctx->out;
	chunk->size = arg.len;
	chunk->codec = CODEC_FLAC;

	log_debug("encode flac: %zu bytes encoded to %zu\n", chunk->size, arg.len);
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

static FLAC__StreamDecoderReadStatus flac_decode_read_cb(const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes,
							 void *client_data) {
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
							   const FLAC__int32 * const buffer[], void *client_data) {
	flac_decode_arg *arg = client_data;
	uint32_t blocksize = frame->header.blocksize;
	uint32_t channels = frame->header.channels;
	size_t needed = arg->out_len + (size_t)blocksize * channels * sizeof(int16_t);

	if (needed > arg->out_capacity) {
		size_t capacity = arg->out_capacity ? arg->out_capacity : 4096;
		while (capacity < needed)
			capacity *= 2;
		arg->out = snap_realloc(arg->out, capacity);
		arg->out_capacity = capacity;
	}

	int16_t *out = (int16_t *)(arg->out + arg->out_len);
	for (uint32_t s = 0; s < blocksize; s++)
		for (uint32_t c = 0; c < channels; c++)
			out[s * channels + c] = (int16_t)buffer[c][s];
	arg->out_len = needed;

	return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void flac_decode_metadata_cb(const FLAC__StreamDecoder *decoder, const FLAC__StreamMetadata *metadata, void *client_data) {
	if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
		flac_decode_arg *arg = client_data;
		arg->streaminfo_rate = metadata->data.stream_info.sample_rate;
		arg->streaminfo_channels = metadata->data.stream_info.channels;
		arg->streaminfo_bps = metadata->data.stream_info.bits_per_sample;
		arg->streaminfo_seen = true;
	}
}

static void flac_decode_error_cb(const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status,
							   void *client_data) {
	log_error("decode flac: decoder error: %s\n", FLAC__StreamDecoderErrorStatusString[status]);
}

// the decoder is created per chunk and holds no state between chunks, so no ctx is needed
void decode_flac_handle(pcmChunk *chunk) {
	flac_decode_arg arg = {};
	FLAC__bool ok = false;

	if (chunk->data && chunk->size && chunk->channels && chunk->frame_size) {
		arg.in = chunk->data;
		arg.in_len = chunk->size;

		FLAC__StreamDecoder *decoder = FLAC__stream_decoder_new();
		if (decoder &&
		    FLAC__stream_decoder_init_stream(decoder, flac_decode_read_cb, NULL, NULL, NULL, NULL, flac_decode_write_cb,
						    flac_decode_metadata_cb, flac_decode_error_cb, &arg) == FLAC__STREAM_DECODER_INIT_STATUS_OK) {
			ok = FLAC__stream_decoder_process_until_end_of_stream(decoder) && arg.streaminfo_seen &&
			     arg.streaminfo_rate == chunk->samples && arg.streaminfo_channels == chunk->channels &&
			     arg.streaminfo_bps == chunk->frame_size * 8;
			FLAC__stream_decoder_finish(decoder);
		}
		else {
			log_error("decode flac: could not initialize decoder\n");
		}
		if (decoder)
			FLAC__stream_decoder_delete(decoder);
	}
	else {
		log_error("decode flac: chunk is empty, cannot decode\n");
	}

	if (ok) {
		free(chunk->data);
		chunk->size = arg.out_len;
		chunk->data = arg.out;
		chunk->codec = CODEC_PCM;
	}
	else {
		free(arg.out);
		free(chunk->data);
		pcmChunk empty = {
			.samples = chunk->samples,
			.channels = chunk->channels,
			.frame_size = chunk->frame_size,
		};
		get_emptychunk(&empty, 5);
		log_error("decode flac failed: degrading chunk to empty\n");
		chunk->data = empty.data;
		chunk->size = empty.size;
		chunk->codec = CODEC_PCM;
	}
}