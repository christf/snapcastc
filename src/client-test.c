/*
 *   Copyright (c) 2019, Christof Schulze <christof@christofschulze.com>
 *   All rights reserved.
 *
 *   Redistribution and use in source and binary forms, with or without
 *   modification, are permitted provided that the following conditions are met:
 *
 *   1. Redistributions of source code must retain the above copyright notice,
 *   this list of conditions and the following disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright notice,
 *   this list of conditions and the following disclaimer in the documentation
 *   and/or other materials provided with the distribution.
 *
 *   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 *   AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 *   ARE
 *   DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 *   FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 *   DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 *   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 *   CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 *   OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 *   OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "alloc.h"
#include "error.h"
#include "flaccodec.h"
#include "intercom_client.h"
#include "snapcast.h"
#include "socket.h"
#include "stream.h"
#include "types.h"
#include "util.h"
#include "vector.h"

#define SIGTERM_MSG "Exiting.\n"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

snapctx_t snapctx = {};

int tests_run = 0;

#define FAIL()                                                                      \
	{                                                                           \
		fprintf(stderr, "\nfailure in %s() line %d\n", __func__, __LINE__); \
		return 1;                                                           \
	}

#define _assert(test)           \
	do {                    \
		if (!(test))    \
			FAIL(); \
	} while (0)

#define _verify(test)                                                        \
	do {                                                                 \
		int r = test();                                              \
		tests_run++;                                                 \
		if (r) {                                                     \
			fprintf(stderr, "Test case %d failed\n", tests_run); \
			return r;                                            \
		}                                                            \
	} while (0)

int pqueue() {
	pcmChunk c1, c2, c3, c4, c5 = {};
	pcmChunk *t;
	PQueue *receivebuffer = pqueue_new(receivebuffer_cmp, 40);

	c1.play_at_tv_sec = 8;
	c2.play_at_tv_sec = 2;
	c3.play_at_tv_sec = 3;
	c4.play_at_tv_sec = 3;
	c5.play_at_tv_sec = 1;
	pqueue_enqueue(receivebuffer, &c1);
	pqueue_enqueue(receivebuffer, &c2);
	pqueue_enqueue(receivebuffer, &c3);
	pqueue_enqueue(receivebuffer, &c4);
	pqueue_enqueue(receivebuffer, &c5);

	t = pqueue_dequeue(receivebuffer);
	printf("chunk: %s\n", print_chunk(t));
	printf("pqueue elements: %zu, capacity %zu\n", receivebuffer->size, receivebuffer->capacity);

	t = pqueue_dequeue(receivebuffer);
	printf("chunk: %s\n", print_chunk(t));
	printf("pqueue elements: %zu, capacity %zu\n", receivebuffer->size, receivebuffer->capacity);

	t = pqueue_dequeue(receivebuffer);
	printf("chunk: %s\n", print_chunk(t));
	printf("pqueue elements: %zu, capacity %zu\n", receivebuffer->size, receivebuffer->capacity);

	t = pqueue_dequeue(receivebuffer);
	printf("chunk: %s\n", print_chunk(t));
	printf("pqueue elements: %zu, capacity %zu\n", receivebuffer->size, receivebuffer->capacity);

	t = pqueue_dequeue(receivebuffer);
	printf("chunk: %s\n", print_chunk(t));

	printf("pqueue elements: %zu, capacity %zu\n", receivebuffer->size, receivebuffer->capacity);
	pqueue_delete(receivebuffer);

	return 0;
}

int clientid_check() {
	intercom_ctx ctx = {};
	VECTOR_INIT(ctx.recent_packets);
	ctx.nodeid = 42;

	// CLIENT_OPERATION is not dispatched by the client, so only the addressing gate and the
	// recently-seen list are exercised, without touching ALSA.
	intercom_packet_op pkt = {};
	pkt.hdr.version = PACKET_FORMAT_VERSION;
	pkt.hdr.type = CLIENT_OPERATION;
	pkt.hdr.clientid = htons(43);
	pkt.hdr.nonce = htonl(1);

	intercom_handle_packet(&ctx, (uint8_t *)&pkt, sizeof(pkt), NULL, 0);
	_assert(VECTOR_LEN(ctx.recent_packets) == 0);

	pkt.hdr.clientid = htons(42);
	intercom_handle_packet(&ctx, (uint8_t *)&pkt, sizeof(pkt), NULL, 0);
	_assert(VECTOR_LEN(ctx.recent_packets) == 1);

	return 0;
}

int malformed_intercom_packets() {
	intercom_ctx ctx = {};
	VECTOR_INIT(ctx.recent_packets);
	struct in6_addr peer = {};
	uint8_t packet[64] = {};

	packet[0] = PACKET_FORMAT_VERSION;

	// too short to hold a header
	packet[1] = SERVER_OPERATION;
	packet[7] = 1;
	intercom_handle_packet(&ctx, packet, 3, &peer, 1780);
	// parsing the header without the length check would register the garbage bytes
	_assert(VECTOR_LEN(ctx.recent_packets) == 0);

	// unknown version: dropped without consulting the payload
	packet[0] = PACKET_FORMAT_VERSION + 1;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);
	_assert(VECTOR_LEN(ctx.recent_packets) == 0);
	packet[0] = PACKET_FORMAT_VERSION;

	// zero-length segment: used to spin forever
	packet[8] = CLIENT_STOP;
	packet[9] = 0;
	packet[7] = 2;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);

	// segment length reaching beyond the packet
	packet[9] = 100;
	packet[7] = 3;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);

	// volume segment too short for its value byte
	packet[8] = CLIENT_VOLUME;
	packet[9] = 2;
	packet[7] = 4;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);

	// audio packet shorter than its headers
	packet[1] = AUDIO_DATA;
	packet[7] = 5;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);

	// audio packet whose chunk size exceeds the payload received
	packet[7] = 6;
	packet[24] = 0xFF;
	packet[25] = 0xFF;
	intercom_handle_packet(&ctx, packet, 29, &peer, 1780);

	// a valid volume segment at the minimum length must still be applied
	snapctx.alsaplayer_ctx.is_softvol = true;
	packet[1] = SERVER_OPERATION;
	packet[7] = 7;
	packet[8] = CLIENT_VOLUME;
	packet[9] = sizeof(tlv_volume);
	packet[10] = 50;
	intercom_handle_packet(&ctx, packet, sizeof(intercom_packet_hdr) + sizeof(tlv_volume), &peer, 1780);
	_assert(snapctx.alsaplayer_ctx.softvol_level == 50);

	VECTOR_FREE(ctx.recent_packets);
	return 0;
}

int chunk_decode_flac() {
	flaccodec_ctx ctx = {};
	size_t bytes = 44100 * 20 / 1000 * 2 * 2;

	int16_t *pcm = snap_alloc(bytes);
	for (size_t i = 0; i < bytes / 2; i++)
		pcm[i] = (int16_t)(i * 37 % 20000 - 10000);

	pcmChunk chunk = {
		.samples = 44100,
		.channels = 2,
		.frame_size = 2,
		.size = bytes,
		.data = (uint8_t *)pcm,
		.codec = CODEC_PCM,
	};

	encode_flac_handle(&ctx, &chunk);
	_assert(chunk.codec == CODEC_FLAC);

	uint8_t *encoded = snap_alloc(chunk.size);
	memcpy(encoded, chunk.data, chunk.size);
	chunk.data = encoded;

	_assert(chunk_decode(&chunk));
	_assert(chunk.codec == CODEC_PCM);
	_assert(chunk.size == 44100 * 20 / 1000 * 2 * 2);
	_assert(memcmp(chunk.data, pcm, bytes) == 0);

	free(chunk.data);
	free(pcm);
	return 0;
}

int chunk_getduration_flac() {
	flaccodec_ctx ctx = {};
	size_t bytes = 44100 * 20 / 1000 * 2 * 2;

	int16_t *pcm = snap_alloc(bytes);
	for (size_t i = 0; i < bytes / 2; i++)
		pcm[i] = (int16_t)(i * 37 % 20000 - 10000);

	pcmChunk chunk = {
		.samples = 44100,
		.channels = 2,
		.frame_size = 2,
		.size = bytes,
		.data = (uint8_t *)pcm,
		.codec = CODEC_PCM,
	};

	encode_flac_handle(&ctx, &chunk);
	_assert(chunk.codec == CODEC_FLAC);

	uint8_t *encoded = snap_alloc(chunk.size);
	memcpy(encoded, chunk.data, chunk.size);
	chunk.data = encoded;

	_assert(chunk_getduration_ms(&chunk) == 20);

	free(chunk.data);
	free(pcm);
	return 0;
}

int all_tests() {
	_verify(pqueue);
	_verify(clientid_check);
	_verify(malformed_intercom_packets);
	_verify(chunk_decode_flac);
	_verify(chunk_getduration_flac);
	return 0;
}

int main(int argc, char **argv) {
	snapctx.verbose = true;
	snapctx.debug = true;
	int result = all_tests();
	if (result == 0)
		printf("PASSED\n");
	else
		printf("FAILED\n");
	printf("Tests run: %d\n", tests_run);

	return result != 0;
}
