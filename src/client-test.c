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
#include "alsaplayer.h"
#include "error.h"
#include "flaccodec.h"
#include "intercom_client.h"
#include "opuscodec.h"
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
#include <math.h>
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

int pqueue(void) {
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

int clientid_check(void) {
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
	VECTOR_FREE(ctx.recent_packets);

	return 0;
}

int malformed_intercom_packets(void) {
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

static size_t make_audio_packet(uint8_t *packet, uint32_t seq, uint32_t samples, uint8_t channels, uint8_t frame_size, uint16_t size, uint8_t codec) {
	memset(packet, 0, 2048);
	packet[0] = PACKET_FORMAT_VERSION;
	packet[1] = AUDIO_DATA;
	uint16_t cid = htons(1);
	memcpy(&packet[2], &cid, sizeof(cid));
	uint32_t nonce = htonl(seq);
	memcpy(&packet[4], &nonce, sizeof(nonce));
	uint16_t bufferms = htons(1000);
	memcpy(&packet[8], &bufferms, sizeof(bufferms));
	uint32_t sec = htonl((uint32_t)time(NULL) + 10000);
	memcpy(&packet[10], &sec, sizeof(sec));
	uint32_t s = htonl(samples);
	memcpy(&packet[18], &s, sizeof(s));
	packet[22] = frame_size;
	packet[23] = channels;
	uint16_t sz = htons(size);
	memcpy(&packet[24], &sz, sizeof(sz));
	packet[26] = codec;
	memset(&packet[27], 0xAA, size);
	return 27 + size;
}

int audio_chunk_with_zero_duration_is_dropped(void) {
	intercom_ctx ctx = {};
	VECTOR_INIT(ctx.recent_packets);
	VECTOR_INIT(ctx.missing_packets);
	ctx.nodeid = 1;
	snapctx.alsaplayer_ctx.initialized = true;
	snapctx.alsaplayer_ctx.frame_size = 2;
	snapctx.alsaplayer_ctx.channels = 2;
	snapctx.alsaplayer_ctx.rate = 48000;

	struct in6_addr peer = {};
	uint8_t packet[2048];

	// a valid 10 ms chunk initializes the receive buffer
	size_t len = make_audio_packet(packet, 1, 48000, 2, 2, 1920, CODEC_PCM);
	intercom_handle_packet(&ctx, packet, len, &peer, 1780);
	_assert(ctx.receivebuffer && ctx.receivebuffer->size == 1);

	// a chunk whose duration truncates to 0 ms must be dropped even with an initialized buffer;
	// previously it was enqueued and reached adjust_speed() with duration 0
	len = make_audio_packet(packet, 2, 48000, 2, 2, 8, CODEC_PCM);
	intercom_handle_packet(&ctx, packet, len, &peer, 1780);
	_assert(ctx.receivebuffer->size == 1);

	clear_receivebuffer(&ctx);
	VECTOR_FREE(ctx.recent_packets);
	VECTOR_FREE(ctx.missing_packets);
	return 0;
}

int opus_decode_failure_does_not_kill_the_process(void) {
	opuscodec_ctx ctx = {};

	// decoder creation fails for out-of-range sample rates; must not exit()
	uint8_t payload[100] = {0x41};
	pcmChunk c = {
	    .samples = 3, .channels = 2, .frame_size = 2, .size = sizeof(payload), .data = snap_alloc(sizeof(payload)), .codec = CODEC_OPUS};
	memcpy(c.data, payload, sizeof(payload));
	decode_opus_handle(&ctx, &c);
	_assert(c.codec == CODEC_PCM);
	_assert(c.data != NULL);
	free(c.data);

	// zero-size chunk must not exit() either
	ctx = (opuscodec_ctx){};
	memset(&c, 0, sizeof(c));
	c.samples = 48000;
	c.channels = 2;
	c.frame_size = 2;
	c.codec = CODEC_OPUS;
	c.data = snap_alloc(1);
	decode_opus_handle(&ctx, &c);
	_assert(c.codec == CODEC_PCM);
	_assert(c.data != NULL);
	free(c.data);

	return 0;
}

int alsaplayer_init_with_bogus_device_does_not_crash(void) {
	alsaplayer_ctx ctx = {};
	ctx.pcm.name = "snapcast-test-bogus-device-does-not-exist";
	ctx.channels = 2;
	ctx.frame_size = 2;
	ctx.rate = 48000;

	alsaplayer_init(&ctx);
	_assert(!ctx.initialized);
	_assert(!ctx.pcm_handle);
	return 0;
}

int chunk_decode_flac(void) {
	flaccodec_ctx ctx = {};
	size_t bytes = (size_t)44100 * 20 / 1000 * 2 * 2;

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
	flaccodec_ctx_free(&ctx);
	return 0;
}

int chunk_getduration_flac(void) {
	flaccodec_ctx ctx = {};
	size_t bytes = (size_t)44100 * 20 / 1000 * 2 * 2;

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
	flaccodec_ctx_free(&ctx);
	return 0;
}

int intercom_hello_assembles_tlv(void) {
	intercom_ctx ctx = {};
	taskqueue_init(&snapctx.taskqueue_ctx);
	snapctx.intercom_ctx.nodeid = 42;
	snapctx.alsaplayer_ctx.is_softvol = true;
	snapctx.alsaplayer_ctx.softvol_level = 75;
	ctx.nodeid = 42;
	struct in6_addr peer = {};

	_assert(intercom_hello(&ctx, &peer, 1780));
	struct intercom_task *data = ctx.hello_task->data;
	_assert(data->packet_len == sizeof(intercom_packet_hdr) + sizeof(tlv_hello));
	_assert(data->packet[sizeof(intercom_packet_hdr)] == HELLO);
	_assert(data->packet[sizeof(intercom_packet_hdr) + 1] == sizeof(tlv_hello));

	uint16_t nodeid;
	uint32_t latency;
	memcpy(&nodeid, &data->packet[sizeof(intercom_packet_hdr) + 2], sizeof(nodeid));
	memcpy(&latency, &data->packet[sizeof(intercom_packet_hdr) + 4], sizeof(latency));
	_assert(ntohs(nodeid) == 42);
	_assert(ntohl(latency) == snapctx.alsaplayer_ctx.latency_ms);
	_assert(data->packet[sizeof(intercom_packet_hdr) + 8] == 75);

	drop_task(&snapctx.taskqueue_ctx, ctx.hello_task);
	free(data->packet);
	free(data->recipient);
	free(data);
	close(snapctx.taskqueue_ctx.fd);
	return 0;
}

static int count_zero_crossings(const int16_t *pcm, unsigned int frames) {
	int zc = 0;
	for (unsigned int i = 1; i < frames; i++)
		if ((pcm[2 * (i - 1)] < 0) != (pcm[2 * i] < 0))
			zc++;
	return zc;
}

// feeds `count` chunks of the same sine through the stretcher and concatenates the output
static size_t stretch_sine_chunks(double ratio, int count, const int16_t *sine, unsigned int chunkframes, int16_t **concat) {
	size_t bytes = (size_t)chunkframes * 2 * sizeof(int16_t);
	// output cannot exceed twice the input: adjust_speed clamps the factor to [0.5, 2]
	*concat = snap_alloc((size_t)count * chunkframes * 2 * 2 * sizeof(int16_t));
	size_t total_frames = 0;
	for (int i = 0; i < count; i++) {
		int16_t *buf = snap_alloc(bytes);
		memcpy(buf, sine, bytes);
		pcmChunk c = {
		    .samples = 48000,
		    .channels = 2,
		    .frame_size = 2,
		    .size = (uint16_t)bytes,
		    .data = (uint8_t *)buf,
		    .codec = CODEC_PCM,
		};
		adjust_speed_rubber(&c, ratio);
		unsigned int frames = c.size / c.channels / c.frame_size;
		memcpy(*concat + (size_t)2 * total_frames, c.data, (size_t)frames * 2 * sizeof(int16_t));
		total_frames += frames;
		free(c.data);
	}
	return total_frames * 2 * sizeof(int16_t);
}

int rubberband_speed_adjustment_scales_length_preserves_pitch(void) {
	unsigned int rate = 48000, chunkframes = 960;  // ~20 ms chunks, as the server sends them
	size_t bytes = (size_t)chunkframes * 2 * sizeof(int16_t);

	// 450 Hz has exactly 9 periods per chunk, so consecutive chunks are phase-continuous
	int16_t *sine = snap_alloc(bytes);
	for (unsigned int i = 0; i < chunkframes * 2; i++)
		sine[i] = (int16_t)(10000 * sin(2 * M_PI * 450.0 * (i / 2) / rate));

	snapctx.alsaplayer_ctx.rbs = NULL;

	// the stretcher holds part of its output while the pipeline warms up; discard those chunks
	int16_t *stream = NULL;
	size_t out = stretch_sine_chunks(1.5, 4, sine, chunkframes, &stream);
	free(stream);

	out = stretch_sine_chunks(1.5, 4, sine, chunkframes, &stream);
	size_t ideal = (size_t)(4.0 * chunkframes * 1.5) * 2 * sizeof(int16_t);
	printf("rubberband: %zu of %zu bytes out at factor 1.5\n", out, ideal);
	_assert(out * 10 >= ideal * 9 && out * 10 <= ideal * 11);

	// pitch preservation: zero crossings per second must be unchanged by the stretch
	unsigned int frames = (unsigned)(out / (2 * sizeof(int16_t)));
	int zc = count_zero_crossings(stream, frames);
	double expected_zc = 2 * 450.0 * frames / rate;
	printf("rubberband: %d zero crossings in %u frames, expected ~%.0f\n", zc, frames, expected_zc);
	_assert(zc > expected_zc * 0.9 && zc < expected_zc * 1.1);
	free(stream);

	// the same stretcher state must accept a ratio change: 20 chunks at 1.0 track the input length
	// (wide window: the 512-frame processing blocks and the ratio-switch transient both average out)
	out = stretch_sine_chunks(1.0, 20, sine, chunkframes, &stream);
	ideal = (size_t)(20.0 * chunkframes) * 2 * sizeof(int16_t);
	printf("rubberband: %zu of %zu bytes out at factor 1.0\n", out, ideal);
	_assert(out * 100 >= ideal * 85 && out * 100 <= ideal * 115);
	free(stream);

	rubberband_delete(snapctx.alsaplayer_ctx.rbs);
	snapctx.alsaplayer_ctx.rbs = NULL;
	free(sine);
	return 0;
}

int all_tests(void) {
	_verify(alsaplayer_init_with_bogus_device_does_not_crash);
	_verify(rubberband_speed_adjustment_scales_length_preserves_pitch);
	_verify(opus_decode_failure_does_not_kill_the_process);
	_verify(audio_chunk_with_zero_duration_is_dropped);
	_verify(pqueue);
	_verify(clientid_check);
	_verify(intercom_hello_assembles_tlv);
	_verify(malformed_intercom_packets);
	_verify(chunk_decode_flac);
	_verify(chunk_getduration_flac);
	return 0;
}

int main(int argc, char **argv) {
	(void)argc;
	(void)argv;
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
