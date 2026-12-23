#include "opuscodec.h"
#include "alloc.h"
#include "error.h"
#include "pcmchunk.h"
#include "snapcast.h"
#include "util.h"

#include "syscallwrappers.h"

// opus knows of audio chunks of up to 120 milliseconds.
#define OPUS_MAX_CHUNK_LENGTH_MS 120

static void substitute_silence(pcmChunk *chunk) {
	free(chunk->data);
	pcmChunk empty = {
	    .samples = chunk->samples, .channels = chunk->channels, .frame_size = chunk->frame_size,
	};
	get_emptychunk(&empty, 5);

	chunk->data = empty.data;
	chunk->size = empty.size;
	chunk->codec = CODEC_PCM;
}

void decode_opus_handle(opuscodec_ctx *ctx, pcmChunk *chunk) {
	if (!chunk)
		return;
	if (!chunk->channels || !chunk->frame_size || !chunk->size || !chunk->data) {
		log_error("cannot decode opus chunk: empty chunk received from network\n");
		substitute_silence(chunk);
		return;
	}

	if (!ctx->decoder) {
		log_verbose("initializing opus codec\n");
		if (opus_init_decoder(ctx, chunk->samples, chunk->channels) != 0) {
			log_error("cannot decode opus chunk: decoder init failed for samples %u channels %d\n", chunk->samples, chunk->channels);
			substitute_silence(chunk);
			return;
		}
	}

	log_debug("Decoding opus data for chunk\n");

	int MAX_FRAMES = chunk->samples * OPUS_MAX_CHUNK_LENGTH_MS / 1000;
	uint8_t *out = snap_alloc(MAX_FRAMES * chunk->channels * chunk->frame_size);
	int frames = opus_decode(ctx->decoder, chunk->data, chunk->size, (opus_int16 *)out, MAX_FRAMES, 0);
	if (frames <= 0) {
		free(out);
		log_error("decoder failed: %s\n", opus_strerror(frames));
		substitute_silence(chunk);
	} else {
		free(chunk->data);
		chunk->size = frames * chunk->channels * chunk->frame_size;
		chunk->codec = CODEC_PCM;

		if (frames < MAX_FRAMES) {
			void *discard = realloc(out, chunk->size);
		}

		chunk->data = out;
	}
}

void encode_opus_handle(opuscodec_ctx *ctx, pcmChunk *chunk) {
	unsigned char out[snapctx.intercom_ctx.mtu - sizeof(intercom_packet_audio)];

	int frames = chunk->size / chunk->frame_size / chunk->channels;
	log_debug("encode opus: chunk: chunksize: %d %d %d %d\n", chunk->size, chunk->samples, chunk->frame_size, frames);

	int nbBytes = opus_encode(ctx->encoder, (opus_int16 *)chunk->data, frames, out, ctx->mss);
	if (nbBytes < 0) {
		log_error("encode failed: %s\n", opus_strerror(nbBytes));
	}

	chunk->size = nbBytes;
	memcpy(chunk->data, out, nbBytes);
	chunk->codec = CODEC_OPUS;

	log_debug("encode happened, adjusting chunk size: %d\n", chunk->size);
}

int opus_init_decoder(opuscodec_ctx *ctx, size_t samples, size_t channels) {
	int err = 0;
	ctx->decoder = opus_decoder_create(samples, channels, &err);
	if (err < 0) {
		log_error("failed to create decoder: %s\n", opus_strerror(err));
		ctx->decoder = NULL;
		return -1;
	}
	return 0;
}

void opus_init_encoder(opuscodec_ctx *ctx, int mss, size_t samples, size_t channels) {
	int err = 0;
	ctx->mss = mss;
	ctx->encoder = opus_encoder_create(samples, channels, OPUS_APPLICATION_AUDIO, &err);

	if (err < 0)
		exit_error("failed to create an encoder: %s\nfor parameters: mss %lu samples %lu channels %lu\n", opus_strerror(err), mss, samples,
			   channels);

	if (opus_encoder_ctl(ctx->encoder, OPUS_SET_BITRATE(ctx->bitrate)) < 0)
		exit_error("failed to set bitrate: %s\n", opus_strerror(err));
}

void uninit(opuscodec_ctx *ctx) {
	opus_encoder_destroy(ctx->encoder);
	opus_decoder_destroy(ctx->decoder);
	ctx->decoder = NULL;
	ctx->encoder = NULL;
}
