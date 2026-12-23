#pragma once
#include <stddef.h>
#include "pcmchunk.h"

typedef struct {
	uint8_t *out;  // growable encode output buffer, owned by ctx
	size_t out_capacity;
} flaccodec_ctx;

// Encodes chunk->data (PCM S16LE interleaved) into ctx->out and rewrites the
// given chunk (which MUST be a copy, not inputpipe.chunk): data -> ctx->out,
// size -> encoded length, codec -> CODEC_FLAC. On encoder error the chunk is
// left untouched (stays CODEC_PCM) and the failure is logged.
void encode_flac_handle(flaccodec_ctx *ctx, pcmChunk *chunk);
void flaccodec_ctx_free(flaccodec_ctx *ctx);

// Decodes an in-memory FLAC chunk to PCM (codec -> CODEC_PCM).
// On any failure degrades to an empty chunk.
void decode_flac_handle(pcmChunk *chunk);