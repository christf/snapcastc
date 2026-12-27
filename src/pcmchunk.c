#include "pcmchunk.h"
#include "alloc.h"
#include "flaccodec.h"
#include "opuscodec.h"
#include "snapcast.h"
#include "util.h"

#include <arpa/inet.h>
#include <time.h>
#include "timespec.h"

static opuscodec_ctx opuscodec;

void get_emptychunk(pcmChunk *ret, unsigned int length_ms) {
	if (!ret)
		return;
	uint64_t bytes = (uint64_t)ret->samples * length_ms * ret->channels * ret->frame_size / 1000;
	ret->size = bytes > UINT16_MAX ? UINT16_MAX : (uint16_t)bytes;
	ret->play_at_tv_sec = 0L;
	ret->play_at_tv_nsec = 0L;
	ret->data = snap_alloc0(ret->size);
	ret->codec = CODEC_PCM;
	log_debug("generated chunks with size %d and length %lu ms\n", ret->size, length_ms);
}

struct timespec chunk_get_play_at(pcmChunk *chunk) {
	return chunk ? (struct timespec){.tv_sec = chunk->play_at_tv_sec, .tv_nsec = chunk->play_at_tv_nsec} : (struct timespec){};
}

int chunk_getduration_ms(pcmChunk *chunk) {
	chunk_decode(chunk);  // chunk must be in pcm format to obtain the correct duration
	return (chunk->channels && chunk->frame_size && chunk->samples) ? 1000 * chunk->size / chunk->channels / chunk->frame_size / chunk->samples
									: 0;
}

bool chunk_is_empty(pcmChunk *c) { return !(c && c->play_at_tv_sec); }

bool chunk_decode(pcmChunk *c) {
	if (!c)
		return false;
	if (c->codec == CODEC_OPUS) {
		decode_opus_handle(&opuscodec, c);
		return true;
	} else if (c->codec == CODEC_FLAC) {
		decode_flac_handle(c);
		return true;
	} else if (c->codec != CODEC_PCM) {
		log_error("unknown transport codec %u in audio chunk; a client upgrade may be required\n", c->codec);
		free(c->data);
		c->data = NULL;
		c->size = 0;
		pcmChunk empty = {
		    .samples = c->samples,
		    .channels = c->channels,
		    .frame_size = c->frame_size,
		};
		get_emptychunk(&empty, EMPTY_CHUNK_SIZE_MS);
		c->data = empty.data;
		c->size = empty.size;
		c->codec = CODEC_PCM;
		return true;
	}
	return false;
}

void chunk_ntoh(pcmChunk *chunk) {
	chunk->play_at_tv_sec = ntohl(chunk->play_at_tv_sec);
	chunk->play_at_tv_nsec = ntohl(chunk->play_at_tv_nsec);
	chunk->samples = ntohl(chunk->samples);
	chunk->size = ntohs(chunk->size);
}

void chunk_free_members(pcmChunk *chunk) {
	if (chunk) {
		free(chunk->data);
		chunk->play_at_tv_sec = 0;
		chunk->data = NULL;
		chunk->size = 0;
	}
}

void pcmchunk_shaveoff(pcmChunk *chunk, int frames) {
	// remove the first frames from a chunk.

	int removebytes = chunk->channels * chunk->frame_size * frames;
	uint8_t *ndata = snap_alloc(chunk->size - removebytes);
	memcpy(ndata, &chunk->data[removebytes], chunk->size - removebytes);
	free(chunk->data);
	chunk->data = ndata;
	chunk->size -= removebytes;

	struct timespec play_at = {.tv_sec = chunk->play_at_tv_sec, .tv_nsec = chunk->play_at_tv_nsec};

	play_at = timeAddMs(&play_at, frames * 1000 / chunk->samples);
	chunk->play_at_tv_sec = play_at.tv_sec;
	chunk->play_at_tv_nsec = play_at.tv_nsec;
}

void chunk_hton(pcmChunk *chunk) {
	chunk->play_at_tv_sec = htonl(chunk->play_at_tv_sec);
	chunk->play_at_tv_nsec = htonl(chunk->play_at_tv_nsec);
	chunk->samples = htonl(chunk->samples);
	chunk->size = htons(chunk->size);
}

int chunk_cmp(pcmChunk *c1, pcmChunk *c2) {
	if (c1->play_at_tv_sec > c2->play_at_tv_sec)
		return 1;
	else if (c1->play_at_tv_sec < c2->play_at_tv_sec)
		return -1;
	else if (c1->play_at_tv_nsec > c2->play_at_tv_nsec)
		return 1;
	else if (c1->play_at_tv_nsec < c2->play_at_tv_nsec)
		return -1;

	return 0;
}

void chunk_copy_meta(pcmChunk *dest, const pcmChunk *src) {
	dest->play_at_tv_sec = src->play_at_tv_sec;
	dest->play_at_tv_nsec = src->play_at_tv_nsec;
	dest->samples = src->samples;
	dest->frame_size = src->frame_size;
	dest->channels = src->channels;
	dest->size = src->size;
	dest->codec = src->codec;
}
