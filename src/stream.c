#include "stream.h"
#include "alloc.h"
#include "inputpipe.h"
#include "intercom_common.h"
#include "snapcast.h"
#include "util.h"

#include "clientmgr.h"

#include <stdlib.h>
#include <string.h>

#define PROTOCOL_DELIMITER "://"

// TODO: get rid of these hard-coded values. This is an accident waiting to happen
//
// this is the overhead of ipv6
#define IPOVERHEAD_BYTES 40
#define UDPOVERHEAD_BYTES 8

int stream_free_members(stream *s) {
	free(s->inputpipe.fname);
	s->inputpipe.fname = NULL;
	free(s->name);
	s->name = NULL;
	free(s->raw);
	s->raw = NULL;
	flaccodec_ctx_free(&s->flaccodec_ctx);
	uninit(&s->opuscodec_ctx);
	return 0;
}

int parse_codec(const char *codec) {
	if (!codec)
		return INVALID;
	if (!strcmp(codec, "opus"))
		return OPUS;
	if (!strcmp(codec, "pcm"))
		return PCM;
	if (!strcmp(codec, "flac"))
		return FLAC;
	log_error("unknown codec '%s' in stream configuration; a client upgrade may be required\n", codec);
	return INVALID;
}

stream *stream_find(const client_t *client) {
	for (size_t s = 0; s < VECTOR_LEN(snapctx.streams); s++) {
		stream *candidate = &VECTOR_INDEX(snapctx.streams, s);
		if (get_client(candidate, client->id))
			return candidate;
	}
	return NULL;
}

stream *stream_find_name(const char *name) {
	for (int i = VECTOR_LEN(snapctx.streams) - 1; i >= 0; --i) {
		stream *s = &VECTOR_INDEX(snapctx.streams, i);
		if (!strncmp(s->name, name, strlen(s->name)))
			return s;
	}
	return NULL;
}

stream *stream_find_fd(int fd) {
	for (int i = VECTOR_LEN(snapctx.streams) - 1; i >= 0; --i) {
		stream *s = &VECTOR_INDEX(snapctx.streams, i);
		if (fd == s->inputpipe.fd)
			return s;
	}
	return NULL;
}

bool stream_parse(stream *s, const char *raw) {
	char *parsebuf = NULL;
	char *token = NULL;
	char *key = NULL;
	char *value = NULL;
	char *optionctx = NULL;
	char *valuectx = NULL;
	bool ok = false;

	if (!raw || strncmp(raw, "pipe", 4) != 0) {
		log_error("no known protocol found when parsing input stream %s\n", raw ? raw : "(null)");
		return false;
	}

	s->raw = snap_strdup(raw);
	s->protocol = PIPE;
	parsebuf = snap_strdup(raw);

	char *options = strstr(parsebuf, PROTOCOL_DELIMITER);
	if (!options) {
		log_error("missing protocol delimiter in input stream %s\n", raw);
		goto cleanup;
	}
	token = strtok_r(options + strlen(PROTOCOL_DELIMITER), "?", &optionctx);
	if (!token || !*token) {
		log_error("missing pipe path in input stream %s\n", raw);
		goto cleanup;
	}
	s->inputpipe.fname = snap_strdup(token);
	log_debug("found input: %s\n", s->inputpipe.fname);

	while ((token = strtok_r(NULL, "&", &optionctx))) {
		key = strtok_r(token, "=", &valuectx);
		value = strtok_r(NULL, "=", &valuectx);
		if (!key || !value) {
			log_error("malformed option '%s' in input stream %s\n", token, raw);
			goto cleanup;
		}
		log_debug("section found: %s (%s)\n", key, value);
		if (!strcmp(key, "buffer_ms")) {
			s->inputpipe.read_ms = strtol(value, NULL, 10);
		} else if (!strcmp(key, "codec")) {
			s->codec = parse_codec(value);
			if (s->codec == INVALID)
				goto cleanup;
		} else if (!strcmp(key, "name")) {
			free(s->name);
			s->name = snap_strdup(value);
		} else if (!strcmp(key, "sampleformat")) {
			valuectx = NULL;
			char *samples_str = strtok_r(value, ":", &valuectx);
			char *bits_str = strtok_r(NULL, ":", &valuectx);
			char *channels_str = strtok_r(NULL, ":", &valuectx);
			if (!samples_str || !bits_str || !channels_str) {
				log_error("malformed sampleformat '%s' in input stream %s\n", value, raw);
				goto cleanup;
			}
			s->inputpipe.samples = strtol(samples_str, NULL, 10);
			int bits = strtol(bits_str, NULL, 10);
			s->inputpipe.samplesize = bits > 0 && bits % 8 == 0 ? bits / 8 : 0;
			s->inputpipe.channels = strtol(channels_str, NULL, 10);
		} else {
			log_error("unknown option '%s' - bailing out\n", key);
			goto cleanup;
		}
	}

	if (s->codec == INVALID) {
		log_error("no codec specified in input stream %s; a client upgrade may be required\n", raw);
		goto cleanup;
	}

	uint64_t chunksize = 0;
	if (s->inputpipe.samples > 0 && s->inputpipe.channels > 0 && s->inputpipe.samplesize > 0 && s->inputpipe.read_ms > 0)
		chunksize = (uint64_t)s->inputpipe.samples * s->inputpipe.channels * s->inputpipe.samplesize * s->inputpipe.read_ms / 1000;
	if (chunksize == 0 || chunksize > UINT16_MAX) {
		log_error("stream chunk size is invalid (max %u bytes): samples %ld, samplesize %d, channels %d, read_ms %zd -> %llu\n", UINT16_MAX,
			  s->inputpipe.samples, s->inputpipe.samplesize, s->inputpipe.channels, s->inputpipe.read_ms, (unsigned long long)chunksize);
		goto cleanup;
	}

	if (s->codec == FLAC) {
		// soxr and the playback pipeline are 16-bit; other sample sizes would be silently misinterpreted
		if (s->inputpipe.samplesize != 2) {
			log_error("flac codec requires a 16-bit sampleformat: samples %ld, samplesize %d, channels %d\n", s->inputpipe.samples,
				  s->inputpipe.samplesize, s->inputpipe.channels);
			goto cleanup;
		}
	} else if (s->codec == PCM) {
		// raw PCM is sent as-is; the uint16 wire size limit is enforced above
	} else {
		s->opuscodec_ctx.bitrate = 96000;  // set default
		opus_init_encoder(&s->opuscodec_ctx,
				  snapctx.intercom_ctx.mtu - IPOVERHEAD_BYTES - sizeof(intercom_packet_hdr) - CHUNK_HEADER_SIZE - UDPOVERHEAD_BYTES,
				  s->inputpipe.samples, s->inputpipe.channels);
	}
	ok = true;

cleanup:
	free(parsebuf);
	if (!ok)
		stream_free_members(s);
	return ok;
}
void stream_client_add(stream *s, client_t *c) {
	VECTOR_ADD(s->clients, *c);
	log_verbose("added client %zu(%s) to stream %s\n", c->id, c->name, s->name);
	if ((VECTOR_LEN(s->clients) == 1) && (s->inputpipe.state == IDLE)) {
		// TODO: it would be excellent to re-set the timestamps in the buffer allowing playback where we left off if no other client was
		// active
		if (s->inputpipe.resume_task)
			drop_task(&snapctx.taskqueue_ctx, s->inputpipe.resume_task);
		s->inputpipe.resume_task = NULL;
		inputpipe_resume_read(s);
	}
}

void stream_client_remove(stream *s, client_t *c) {
	int i = VECTOR_GETINDEX(s->clients, c);
	VECTOR_DELETE(s->clients, i);

	if (!VECTOR_LEN(s->clients))
		inputpipe_hold(&s->inputpipe);
}

void stream_init(stream *s) {
	VECTOR_INIT(s->clients);
	VECTOR_INIT(s->packet_buffer);
	s->nonce = 0;
	s->initialized = true;
}
