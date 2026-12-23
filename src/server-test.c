/*
   Copyright (c) 2019, Christof Schulze <christof@christofschulze.com>
   All rights reserved.

   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions are met:

   1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.
   2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
   AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
   ARE
   DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
   FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
   DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
   CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
   OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
   OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
   */

#include "alloc.h"
#include "error.h"
#include "flaccodec.h"
#include "intercom_srv.h"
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

int test_vector_init() {
	VECTOR(int) v;
	// initializing vector with bogus values
	v.desc.length = 5;
	v.desc.allocated = 12;

	VECTOR_INIT(v);
	_assert(v.desc.length == 0);
	_assert(v.desc.allocated == 0);

	VECTOR_ADD(v, 12);
	_assert(v.desc.length == 1);

	return 0;
}

int pcmchunk_header() {
	log_error("CHUNK_HEADER_SIZE: %d\n", CHUNK_HEADER_SIZE);
	_assert(17 == CHUNK_HEADER_SIZE);
	return 0;
}

int parse_streaminfo() {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=opus&name=default&sampleformat=48000:16:2");

	if (!stream_parse(&s, optarg))
		FAIL();

	if (s.protocol != PIPE)
		FAIL();
	if (strcmp(s.inputpipe.fname, "/tmp/snapfifo"))
		FAIL();
	if (strcmp(s.name, "default"))
		FAIL();
	if (s.inputpipe.read_ms != 20)
		FAIL();
	if (s.codec != OPUS)
		FAIL();
	if (s.inputpipe.samples != 48000)
		FAIL();
	if (s.inputpipe.samplesize != 2)
		FAIL();
	if (s.inputpipe.channels != 2)
		FAIL();

	return 0;
}

int parse_streaminfo_flac() {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=flac&name=default&sampleformat=44100:16:2");

	if (!stream_parse(&s, optarg))
		FAIL();
	if (s.protocol != PIPE)
		FAIL();
	if (strcmp(s.inputpipe.fname, "/tmp/snapfifo"))
		FAIL();
	if (strcmp(s.name, "default"))
		FAIL();
	if (s.inputpipe.read_ms != 20)
		FAIL();
	if (s.codec != FLAC)
		FAIL();
	if (s.inputpipe.samples != 44100)
		FAIL();
	if (s.inputpipe.samplesize != 2)
		FAIL();
	if (s.inputpipe.channels != 2)
		FAIL();

	return 0;
}

int parse_streaminfo_flac_rejects_non_16bit() {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=flac&name=default&sampleformat=44100:24:2");
	if (stream_parse(&s, optarg))
		FAIL();
	return 0;
}

int parse_streaminfo_pcm_rejects_oversized_chunk() {
	char optarg[1024];
	stream s = {};
	// 48000*2*2*400/1000 = 76800 > UINT16_MAX
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=400&codec=pcm&name=default&sampleformat=48000:16:2");
	if (stream_parse(&s, optarg))
		FAIL();
	return 0;
}

int flac_roundtrip() {
	flaccodec_ctx ctx = {};
	const unsigned rates[] = {44100, 48000};
	const unsigned channel_counts[] = {1, 2};

	for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
		for (unsigned c = 0; c < sizeof(channel_counts) / sizeof(channel_counts[0]); c++) {
			unsigned samples = rates[r];
			unsigned channels = channel_counts[c];
			size_t bytes = samples * 20 / 1000 * channels * 2;

			int16_t *pcm = snap_alloc(bytes);
			for (size_t i = 0; i < bytes / 2; i++)
				pcm[i] = (int16_t)(i * 37 % 20000 - 10000);

			uint8_t *original = snap_alloc(bytes);
			memcpy(original, pcm, bytes);

			pcmChunk chunk = {
			    .samples = samples,
			    .channels = channels,
			    .frame_size = 2,
			    .size = bytes,
			    .data = (uint8_t *)pcm,
			    .codec = CODEC_PCM,
			};

			encode_flac_handle(&ctx, &chunk);
			_assert(chunk.codec == CODEC_FLAC);
			_assert(chunk.size > 0);
			_assert(memcmp(chunk.data, "fLaC", 4) == 0);
			_assert(chunk.data == ctx.out);
			_assert(memcmp(original, pcm, bytes) == 0);

			// the decoder frees the FLAC payload it is given; hand it a copy like the wire path does, never ctx.out
			uint8_t *encoded = snap_alloc(chunk.size);
			memcpy(encoded, chunk.data, chunk.size);
			chunk.data = encoded;

			_assert(chunk_decode(&chunk));
			_assert(chunk.codec == CODEC_PCM);
			_assert(chunk.size == bytes);
			_assert(memcmp(chunk.data, pcm, bytes) == 0);

			free(chunk.data);
			free(original);
			free(pcm);
		}
	}

	return 0;
}

int flac_malformed_payload() {
	uint8_t garbage[64];
	for (size_t i = 0; i < sizeof(garbage); i++)
		garbage[i] = (uint8_t)(i * 31 + 3);

	pcmChunk chunk = {
	    .samples = 44100,
	    .channels = 2,
	    .frame_size = 2,
	    .size = sizeof(garbage),
	    .data = snap_alloc(sizeof(garbage)),
	    .codec = CODEC_FLAC,
	};
	memcpy(chunk.data, garbage, sizeof(garbage));

	_assert(chunk_decode(&chunk));
	_assert(chunk.codec == CODEC_PCM);
	_assert(chunk.size == 44100 * 5 * 2 * 2 / 1000);
	_assert(chunk.data[0] == 0);

	free(chunk.data);
	return 0;
}

int flac_streaminfo_mismatch() {
	flaccodec_ctx ctx = {};
	size_t bytes = 48000 * 20 / 1000 * 2 * 2;

	int16_t *pcm = snap_alloc(bytes);
	for (size_t i = 0; i < bytes / 2; i++)
		pcm[i] = (int16_t)(i * 37 % 20000 - 10000);

	pcmChunk chunk = {
	    .samples = 48000,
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

	chunk.samples = 44100;

	_assert(chunk_decode(&chunk));
	_assert(chunk.codec == CODEC_PCM);
	_assert(chunk.size == 44100 * 5 * 2 * 2 / 1000);

	free(chunk.data);
	free(pcm);
	return 0;
}

int malformed_intercom_packets() {
	intercom_ctx ctx = {};
	VECTOR_INIT(ctx.recent_packets);
	struct in6_addr peer = {};
	uint8_t packet[64] = {};

	packet[0] = PACKET_FORMAT_VERSION;
	packet[1] = CLIENT_OPERATION;

	// too short to hold a header
	intercom_handle_packet(&ctx, packet, 3, &peer, 1780);
	// parsing the header without the length check would register the garbage bytes
	_assert(VECTOR_LEN(ctx.recent_packets) == 0);
	packet[7] = 1;

	// unknown version: dropped without consulting the payload
	packet[0] = PACKET_FORMAT_VERSION + 1;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);
	_assert(VECTOR_LEN(ctx.recent_packets) == 0);
	packet[0] = PACKET_FORMAT_VERSION;

	// zero-length HELLO: used to spin forever
	packet[8] = HELLO;
	packet[9] = 0;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);
	packet[7] = 2;

	// HELLO too short for tlv_hello: used to parse uninitialized client data
	packet[9] = 2;
	intercom_handle_packet(&ctx, packet, 12, &peer, 1780);
	packet[7] = 3;

	// zero-length REQUEST
	packet[8] = REQUEST;
	packet[9] = 0;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);
	packet[7] = 4;

	// unknown segment type advancing by a zero length byte
	packet[8] = 99;
	packet[9] = 0;
	intercom_handle_packet(&ctx, packet, 10, &peer, 1780);

	VECTOR_FREE(ctx.recent_packets);
	return 0;
}

int all_tests() {
	_verify(test_vector_init);
	_verify(parse_streaminfo);
	_verify(parse_streaminfo_flac);
	_verify(parse_streaminfo_flac_rejects_non_16bit);
	_verify(parse_streaminfo_pcm_rejects_oversized_chunk);
	_verify(pcmchunk_header);
	_verify(malformed_intercom_packets);
	_verify(flac_roundtrip);
	_verify(flac_malformed_payload);
	_verify(flac_streaminfo_mismatch);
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
