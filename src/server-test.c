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
#include "jsonrpc.h"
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

int test_vector_init(void) {
	VECTOR(int) v;
	// initializing vector with bogus values
	v.desc.length = 5;
	v.desc.allocated = 12;

	VECTOR_INIT(v);
	_assert(v.desc.length == 0);
	_assert(v.desc.allocated == 0);

	VECTOR_ADD(v, 12);
	_assert(v.desc.length == 1);
	VECTOR_FREE(v);

	return 0;
}

int pcmchunk_header(void) {
	log_error("CHUNK_HEADER_SIZE: %d\n", CHUNK_HEADER_SIZE);
	_assert(17 == CHUNK_HEADER_SIZE);
	return 0;
}

int parse_streaminfo(void) {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=opus&name=default&sampleformat=48000:16:2");

	if (!stream_parse(&s, optarg))
		FAIL();

	if (s.protocol != PIPE)
		FAIL();
	if (strcmp(s.inputpipe.fname, "/tmp/snapfifo") != 0)
		FAIL();
	if (strcmp(s.name, "default") != 0)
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

	stream_free_members(&s);
	return 0;
}

int parse_streaminfo_flac(void) {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=flac&name=default&sampleformat=44100:16:2");

	if (!stream_parse(&s, optarg))
		FAIL();
	if (s.protocol != PIPE)
		FAIL();
	if (strcmp(s.inputpipe.fname, "/tmp/snapfifo") != 0)
		FAIL();
	if (strcmp(s.name, "default") != 0)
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

	stream_free_members(&s);
	return 0;
}

int parse_streaminfo_flac_rejects_non_16bit(void) {
	char optarg[1024];
	stream s = {};
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=20&codec=flac&name=default&sampleformat=44100:24:2");
	if (stream_parse(&s, optarg))
		FAIL();
	stream_free_members(&s);
	return 0;
}

int parse_streaminfo_pcm_rejects_oversized_chunk(void) {
	char optarg[1024];
	stream s = {};
	// 48000*2*2*400/1000 = 76800 > UINT16_MAX
	snprintf(optarg, 1024, "pipe:///tmp/snapfifo?buffer_ms=400&codec=pcm&name=default&sampleformat=48000:16:2");
	if (stream_parse(&s, optarg))
		FAIL();
	stream_free_members(&s);
	return 0;
}

int flac_roundtrip(void) {
	flaccodec_ctx ctx = {};
	const unsigned rates[] = {44100, 48000};
	const unsigned channel_counts[] = {1, 2};

	for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
		for (unsigned c = 0; c < sizeof(channel_counts) / sizeof(channel_counts[0]); c++) {
			unsigned samples = rates[r];
			unsigned channels = channel_counts[c];
			size_t bytes = (size_t)samples * 20 / 1000 * channels * 2;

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
	flaccodec_ctx_free(&ctx);

	return 0;
}

int flac_malformed_payload(void) {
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

int flac_streaminfo_mismatch(void) {
	flaccodec_ctx ctx = {};
	size_t bytes = (size_t)48000 * 20 / 1000 * 2 * 2;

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
	flaccodec_ctx_free(&ctx);
	return 0;
}

int malformed_intercom_packets(void) {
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

int codec_boundary_and_jsonrpc(void) {
	size_t sizes[] = {2, 3, 4, 128, 65534, 65535};
	flaccodec_ctx flac = {};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
		size_t bytes = sizes[i];
		uint8_t *pcm = snap_alloc(bytes);
		for (size_t j = 0; j < bytes; ++j)
			pcm[j] = (uint8_t)(j * 17 + 5);
		uint8_t *original = snap_alloc(bytes);
		memcpy(original, pcm, bytes);

		pcmChunk chunk = {
		    .samples = 48000,
		    .channels = 2,
		    .frame_size = 2,
		    .size = (uint16_t)bytes,
		    .data = pcm,
		    .codec = CODEC_PCM,
		};
		encode_flac_handle(&flac, &chunk);

		if (bytes >= 4 && bytes % 4 == 0) {
			_assert(chunk.codec == CODEC_FLAC);
			_assert(chunk.size > 0);
			_assert(memcmp(chunk.data, "fLaC", 4) == 0);
			_assert(memcmp(original, pcm, bytes) == 0);

			uint8_t *encoded = snap_alloc(chunk.size);
			memcpy(encoded, chunk.data, chunk.size);
			chunk.data = encoded;
			_assert(chunk_decode(&chunk));
			_assert(chunk.codec == CODEC_PCM);
			_assert(chunk.size == bytes);
			_assert(memcmp(chunk.data, original, bytes) == 0);
		} else {
			_assert(chunk.codec == CODEC_PCM);
			_assert(chunk.data == pcm);
			chunk.data = NULL;
		}
		free(chunk.data);
		free(original);
		free(pcm);
	}
	flaccodec_ctx_free(&flac);

	opuscodec_ctx opus = {.mss = 1275, .bitrate = 128000};
	snapctx.intercom_ctx.mtu = 1500;
	opus_init_encoder(&opus, 1275, 48000, 2);
	opus_init_decoder(&opus, 48000, 2);
	size_t bytes = (size_t)48000 * 20 / 1000 * 2 * 2;
	uint8_t *pcm = snap_alloc(bytes);
	for (size_t i = 0; i < bytes / 2; ++i)
		((int16_t *)pcm)[i] = (int16_t)(i * 37 % 20000 - 10000);
	pcmChunk opus_chunk = {
	    .samples = 48000,
	    .channels = 2,
	    .frame_size = 2,
	    .size = (uint16_t)bytes,
	    .data = pcm,
	    .codec = CODEC_PCM,
	};
	encode_opus_handle(&opus, &opus_chunk);
	_assert(opus_chunk.codec == CODEC_OPUS);
	_assert(opus_chunk.size > 0 && opus_chunk.size < bytes);
	decode_opus_handle(&opus, &opus_chunk);
	_assert(opus_chunk.codec == CODEC_PCM);
	_assert(opus_chunk.size == bytes);
	free(opus_chunk.data);
	uninit(&opus);

	pcmChunk unknown = {
	    .samples = 48000,
	    .channels = 2,
	    .frame_size = 2,
	    .size = 4,
	    .data = snap_alloc(4),
	    .codec = 7,
	};
	_assert(chunk_decode(&unknown));
	_assert(unknown.codec == CODEC_PCM);
	_assert(unknown.size > 0);
	free(unknown.data);

	const char *lines[] = {
	    "",
	    "{",
	    "{\"jsonrpc\":\"2.0\"}",
	    "{\"jsonrpc\":\"1.0\",\"method\":\"Server.GetStatus\"}",
	    "{\"jsonrpc\":\"2.0\",\"method\":123}",
	    "{\"jsonrpc\":\"2.0\",\"method\":\"Server.GetStatus\",\"params\":[]}",
	    "{\"jsonrpc\":\"2.0\",\"method\":\"Server.GetStatus\",\"params\":{\"o\":{\"a\":1},\"s\":\"x\",\"i\":3,\"d\":1.5,\"b\":true,\"n\":null}}",
	};
	for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
		jsonrpc_request req = {};
		bool ok = jsonrpc_parse_string(&req, lines[i]);
		if (ok) {
			_assert(req.method != NULL);
			jsonrpc_free_members(&req);
		}
	}

	long value = 0;
	_assert(parse_long("0", &value) && value == 0);
	_assert(parse_long("-42", &value) && value == -42);
	_assert(!parse_long("abc", &value));
	_assert(!parse_long("", &value));
	_assert(!parse_long("999999999999999999999999", &value));
	return 0;
}

// the control port is unauthenticated; parameter.value is a union, so the
// handlers must only read the member matching parameter.type, and must match
// parameter names exactly instead of by prefix
int control_protocol_param_types(void) {
	const char *lines[] = {
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetVolume\",\"params\":{\"volume\":false}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetVolume\",\"params\":{\"volume\":42}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetVolume\",\"params\":{\"volume\":[1,2]}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetStream\",\"params\":{\"stream_id\":42}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetStream\",\"params\":{\"id\":\"forty-two\",\"stream_id\":\"default\"}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetStream\",\"params\":{\"idx\":42,\"stream_id\":\"default\"}}",
	    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Client.SetVolume\",\"params\":{\"volumex\":{\"volume\":50}}}",
	};
	int sv[2];
	_assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
		socketclient sc = {.fd = sv[0]};
		memcpy(sc.line, lines[i], strlen(lines[i]) + 1);
		_assert(handle_line(&sc) >= 0);
		char drain[256];
		while (recv(sv[1], drain, sizeof(drain), MSG_DONTWAIT) > 0)
			;
	}
	close(sv[0]);
	close(sv[1]);
	return 0;
}

int all_tests(void) {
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
	_verify(codec_boundary_and_jsonrpc);
	_verify(control_protocol_param_types);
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
