#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "intercom_client.h"
#include "alloc.h"
#include "alsaplayer.h"
#include "intercom_common.h"
#include "snapcast.h"
#include "syscallwrappers.h"
#include "timespec.h"
#include "util.h"

#include <netdb.h>

extern uint32_t nonce;
#define REQUEST_RETRY_INTERVAL_MS 100
#define AUDIO_MAX_SAMPLE_RATE 384000
#define AUDIO_MAX_CHANNELS 8
#define AUDIO_MAX_FRAME_SIZE 4

int receivebuffer_cmp(const void *d1, const void *d2) {
	pcmChunk *c1 = (pcmChunk *)d1;
	pcmChunk *c2 = (pcmChunk *)d2;

	return chunk_cmp(c2, c1);  // we want smallest first
}

static void clear_receivebuffer(intercom_ctx *ctx) {
	if (!ctx->receivebuffer)
		return;
	pcmChunk *p;
	while ((p = pqueue_dequeue(ctx->receivebuffer))) {
		chunk_free_members(p);
		free(p);
	}
	pqueue_delete(ctx->receivebuffer);
	ctx->receivebuffer = NULL;
}

void realloc_intercom_buffer(intercom_ctx *ctx, size_t elements) {
	log_verbose("Adjusting an initializing local buffer size to %zu elements. Previous size: %zu elements.\n", elements,
		    ctx->receivebuffer ? ctx->receivebuffer->capacity : 0);
	clear_receivebuffer(ctx);
	ctx->receivebuffer = pqueue_new(receivebuffer_cmp, elements);
}

void realloc_intercom_buffer_when_required(intercom_ctx *ctx, int serverbufferms, size_t chunk_ms) {
	if (chunk_ms == 0 || serverbufferms <= 0) {
		log_error("cannot initialize receive buffer: invalid buffer_ms %d or chunk duration %zu\n", serverbufferms, chunk_ms);
		return;
	}
	// should we be able to do this when retaining the content of the buffer?
	size_t calculated_elements = serverbufferms / chunk_ms + 1;
	if (!ctx->receivebuffer || calculated_elements != ctx->receivebuffer->capacity) {
		realloc_intercom_buffer(ctx, calculated_elements);
		snapctx.bufferms = serverbufferms;
	}
}

int parse_volume(uint8_t *packet, uint8_t *volume) {
	*volume = packet[2];
	return packet[1];
}

static void clear_missing_packets(intercom_ctx *ctx) {
	while (VECTOR_LEN(ctx->missing_packets)) {
		audio_packet *ap = &VECTOR_INDEX(ctx->missing_packets, 0);
		free(ap->data);
		VECTOR_DELETE(ctx->missing_packets, 0);
	}
}

void limit_missing_packets(intercom_ctx *ctx, size_t maxsize) {
	while (VECTOR_LEN(ctx->missing_packets) > maxsize) {
		log_error("We have more missing packets (%zu) registered than we can hold in our packet buffer (%zu). Dropping oldest.",
			  VECTOR_LEN(ctx->missing_packets), maxsize);

		audio_packet *ap = &VECTOR_INDEX(ctx->missing_packets, 0);
		free(ap->data);
		ap->data = NULL;
		VECTOR_DELETE(ctx->missing_packets, 0);
	}
}

void prune_missing_packets(intercom_ctx *ctx, uint32_t oldestnonce) {
	for (int i = VECTOR_LEN(ctx->missing_packets) - 1; i >= 0; --i) {
		audio_packet *ap = &VECTOR_INDEX(ctx->missing_packets, i);

		if (ap->nonce <= oldestnonce) {
			VECTOR_DELETE(ctx->missing_packets, i);
			log_error("deleting outdated packet from missing packets vector\n");
		}
	}
}

int assemble_hello(uint8_t *packet) {
	packet[0] = HELLO;
	packet[1] = 9;
	uint16_t s_tmp = htons(snapctx.intercom_ctx.nodeid);
	memcpy(&packet[2], &s_tmp, sizeof(uint16_t));
	log_verbose("nodeid: %zu\n", snapctx.intercom_ctx.nodeid);
	uint32_t n_tmp = htonl(snapctx.alsaplayer_ctx.latency_ms);
	memcpy(&packet[4], &n_tmp, sizeof(uint32_t));
	packet[8] = obtain_volume(&snapctx.alsaplayer_ctx);
	return packet[1];
}

static struct gaicb *dns_req[1];

void obtain_ip_from_getaddr(struct in6_addr *res) {
	struct addrinfo *resi = dns_req[0]->ar_result;
	struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)resi->ai_addr;
	memcpy(res->s6_addr, &s6->sin6_addr, sizeof(struct in6_addr));
	freeaddrinfo(dns_req[0]->ar_result);
	dns_req[0]->ar_result = NULL;
	log_verbose("resolution result: %s\n", print_ip(res));
}

// true if addr is among the resolved server addresses; consumes the result list
static bool ip_in_resolution(const struct in6_addr *addr) {
	struct addrinfo *ai = dns_req[0]->ar_result;
	bool found = false;
	while (ai) {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ai->ai_addr;
		if (!memcmp(&s6->sin6_addr, addr, sizeof(struct in6_addr))) {
			found = true;
			break;
		}
		ai = ai->ai_next;
	}
	freeaddrinfo(dns_req[0]->ar_result);
	dns_req[0]->ar_result = NULL;
	return found;
}

void hello_task(void *d) {
	log_verbose("saying hello to server\n");
	struct intercom_task *data = d;
	intercom_ctx *ictx = data->ctx;
	int ret;

	ret = gai_error(dns_req[0]);
	switch (ret) {
		case EAI_INPROGRESS:
			break;
		case EAI_CANCELED:
			break;
		case 0:
			if (!ip_in_resolution(data->recipient)) {
				log_error("server address %s of %s is no longer resolved\n", print_ip(data->recipient), snapctx.servername);
				intercom_uninit(ictx);
				alsaplayer_uninit(&snapctx.alsaplayer_ctx);
				intercom_reinit(ictx);
				return;
			}
			__attribute__((fallthrough));

		default:
			if (!!ret) {
				log_error("could not resolve host %s, getaddrinfo failed: %s\n", snapctx.servername, gai_strerror(ret));
			}

			log_verbose("starting new dns resolution attempt of %s\n", dns_req[0]->ar_name);
			int tmp = getaddrinfo_a(GAI_NOWAIT, dns_req, 1, NULL);
			if (tmp) {
				log_error("getaddrinfo_a() failed: %s\n", gai_strerror(tmp));
			}
			break;
	}

	intercom_packet_hello *hello = (intercom_packet_hello *)data->packet;

	hello->hdr.nonce = get_nonce(&nonce);

	intercom_send_packet_unicast(&snapctx.intercom_ctx, data->recipient, (uint8_t *)data->packet, data->packet_len, snapctx.intercom_ctx.port);
	data->ctx->hello_task = post_task(&snapctx.taskqueue_ctx, 1, 500, hello_task, NULL, data);
}

struct timespec intercom_get_time_next_audiochunk(intercom_ctx *ctx) {
	pcmChunk *buf = pqueue_peek(ctx->receivebuffer);
	return chunk_get_play_at(buf);
}

static bool underrun = false;

bool intercom_getnextaudiochunk(intercom_ctx *ctx, pcmChunk *ret) {
	pcmChunk *c = pqueue_dequeue(ctx->receivebuffer);
	if (!c) {
		bool is_consecutive_underrun = underrun;
		if (is_consecutive_underrun)
			log_verbose("NETWORK BUFFER UNDERRUN\n");
		else
			log_error("NETWORK BUFFER UNDERRUN\n");

		underrun = true;
	} else {
		underrun = false;
		log_verbose("retrieved audio chunk [size: %d, samples: %d, channels: %d, timestamp %zu.%zu]  cached chunks: %zu/%zu\n", c->size,
			    c->samples, c->channels, c->play_at_tv_sec, c->play_at_tv_nsec, ctx->receivebuffer->size, ctx->receivebuffer->capacity);
		print_packet(c->data, c->size);

		if (ret) {
			memcpy(ret, c, sizeof(pcmChunk));
		}
		free(c);
	}
	return !!c;
}

bool intercom_peeknextaudiochunk(intercom_ctx *ctx, pcmChunk **ret) {
	*ret = pqueue_peek(ctx->receivebuffer);
	return (!!ret);
}

bool intercom_hello(intercom_ctx *ctx, const struct in6_addr *recipient, const int port) {
	(void)port;
	struct intercom_task *data = snap_alloc0(sizeof(struct intercom_task));

	data->packet_len = sizeof(intercom_packet_op) + sizeof(tlv_hello);
	data->packet = snap_alloc(data->packet_len);

	log_verbose("intercom hello nonce: %lu\n", nonce);
	data->packet_len = assemble_header(&((intercom_packet_op *)data->packet)->hdr, CLIENT_OPERATION, &nonce, ctx->nodeid);
	data->packet_len += assemble_hello(&data->packet[data->packet_len]);

	if (recipient) {
		data->recipient = snap_alloc_aligned(sizeof(struct in6_addr), 16);
		memcpy(data->recipient, recipient, sizeof(struct in6_addr));
	}
	data->ctx = ctx;
	ctx->hello_task = post_task(&snapctx.taskqueue_ctx, 0, 0, hello_task, NULL, data);
	return true;
}

bool intercom_handle_server_operation(intercom_ctx *ctx, intercom_packet_sop *packet, int packet_len) {
	int currentoffset = sizeof(intercom_packet_hdr);
	uint8_t type, *packetpointer;

	while (currentoffset < packet_len) {
		size_t remaining = (size_t)(packet_len - currentoffset);
		packetpointer = &((uint8_t *)packet)[currentoffset];
		type = *packetpointer;
		if (remaining < sizeof(tlv_op) || packetpointer[1] < sizeof(tlv_op) || packetpointer[1] > remaining ||
		    (type == CLIENT_VOLUME && packetpointer[1] < sizeof(tlv_volume))) {
			log_error("dropping malformed server operation segment at offset %d\n", currentoffset);
			break;
		}
		log_debug("offset: %i %p %p\n", currentoffset, packet, packetpointer);
		switch (type) {
			case CLIENT_STOP:
				currentoffset += tlv_get_length(packetpointer);

				clear_missing_packets(ctx);
				clear_receivebuffer(ctx);
				snapctx.intercom_ctx.lastreceviedseqno = 0;
				// TODO: should we stop alsa here?
				break;
			case CLIENT_VOLUME:;
				uint8_t volume;
				currentoffset += parse_volume(packetpointer, &volume);
				log_error("handling volume change to %d %%\n", volume);
				adjustVolume(&snapctx.alsaplayer_ctx, volume);
				break;
			default:
				log_error("unknown segment of type %i found in client operation packet. Ignoring this piece\n", type);
				currentoffset += tlv_get_length(packetpointer);
				break;
		}
	}
	return true;
}

uint32_t get_nonce_from_tlv(uint8_t *tlv) {
	uint32_t tmp;
	memcpy(&tmp, &tlv[2], sizeof(uint32_t));

	return ntohl(tmp);
}

void copy_intercom_task(struct intercom_task *old, struct intercom_task *new) {
	new->packet_len = old->packet_len;
	new->packet = snap_alloc(old->packet_len);
	memcpy(new->packet, old->packet, new->packet_len);

	new->ctx = old->ctx;
	if (old->recipient) {
		new->recipient = snap_alloc_aligned(sizeof(struct in6_addr), sizeof(struct in6_addr));
		memcpy(new->recipient, old->recipient, sizeof(struct in6_addr));
	} else {
		new->recipient = NULL;
	}

	new->retries_left = old->retries_left;
}

bool remove_request(uint32_t nonce) {
	audio_packet key = {.nonce = nonce};
	audio_packet *ap = VECTOR_LSEARCH(&key, snapctx.intercom_ctx.missing_packets, cmp_audiopacket);

	if (ap) {
		int i = VECTOR_GETINDEX(snapctx.intercom_ctx.missing_packets, ap);
		VECTOR_DELETE(snapctx.intercom_ctx.missing_packets, i);
		log_verbose("removing request %zu from missing_packets vector index %d\n", nonce, i);
		return true;
	}
	return false;
}

void free_intercom_task(void *d) {
	struct intercom_task *data = d;
	free(data->packet);
	free(data->recipient);
	free(data);
}

void request_task(void *d) {
	struct intercom_task *data = d;
	intercom_packet_hdr *req = (intercom_packet_hdr *)data->packet;
	req->nonce = get_nonce(&nonce);

	uint32_t req_nonce = get_nonce_from_tlv(&data->packet[sizeof(intercom_packet_hdr)]);

	if (data->retries_left > 0) {
		audio_packet key = {.nonce = req_nonce};
		audio_packet *ap = VECTOR_LSEARCH(&key, snapctx.intercom_ctx.missing_packets, cmp_audiopacket);
		if (ap) {
			struct intercom_task *ndata = snap_alloc0(sizeof(struct intercom_task));
			log_debug("Requesting missing packet with id %lu\n", req_nonce);
			copy_intercom_task(data, ndata);
			ndata->retries_left--;

			intercom_send_packet_unicast(&snapctx.intercom_ctx, data->recipient, (uint8_t *)data->packet, data->packet_len,
						     snapctx.intercom_ctx.port);
			post_task(&snapctx.taskqueue_ctx, 0, REQUEST_RETRY_INTERVAL_MS, request_task, free_intercom_task, ndata);
		} else {
			log_debug("Could not find request for id %lu - it was most likely already served.\n", req_nonce);
		}
	} else {
		log_error("no more retries left for packet with id %lu - we are missing data due to shaky network. This will be audible.\n",
			  req_nonce);
		remove_request(req_nonce);
	}
}

int assemble_request(uint8_t *packet, uint32_t nonce) {
	packet[0] = REQUEST;
	packet[1] = 6;
	uint32_t id = htonl(nonce);
	memcpy(&packet[2], &id, sizeof(uint32_t));
	return packet[1];
}

void intercom_send_request(intercom_ctx *ctx, audio_packet *mp) {
	struct intercom_task *data = snap_alloc0(sizeof(struct intercom_task));
	data->packet = snap_alloc(sizeof(intercom_packet_op) + sizeof(tlv_request));

	data->packet_len = assemble_header(&((intercom_packet_op *)data->packet)->hdr, CLIENT_OPERATION, &nonce, ctx->nodeid);
	data->packet_len += assemble_request(&data->packet[data->packet_len], mp->nonce);
	log_debug("assembling request packet for nonce: %lu\n", mp->nonce);

	data->retries_left = snapctx.bufferms / REQUEST_RETRY_INTERVAL_MS;

	data->recipient = snap_alloc_aligned(sizeof(struct in6_addr), sizeof(struct in6_addr));
	memcpy(data->recipient, &ctx->serverip, sizeof(struct in6_addr));

	post_task(&snapctx.taskqueue_ctx, 0, 0, request_task, free_intercom_task, data);
}

void remove_old_data_from_receivebuffer(intercom_ctx *ctx) {
	struct timespec oldest_play_at = {};
	struct timespec ctime = {};

	if (!ctx->receivebuffer)
		return;

	pcmChunk *oldest = pqueue_peek(ctx->receivebuffer);
	if (oldest) {
		obtainsystime(&ctime);
		oldest_play_at = chunk_get_play_at(oldest);
		while (oldest && oldest_play_at.tv_sec && timespec_cmp(ctime, oldest_play_at) > 0) {
			log_verbose("removing old chunk. current time: %s, chunktime: %s\n", print_timespec(&ctime), print_timespec(&oldest_play_at));
			pcmChunk *p = pqueue_dequeue(ctx->receivebuffer);
			chunk_free_members(p);
			free(p);
			oldest = pqueue_peek(ctx->receivebuffer);
			oldest_play_at = chunk_get_play_at(oldest);
		}
	}
	log_debug("queue size %d/%d, oldest chunk in queue to be played at %s, current time %s\n", ctx->receivebuffer->size,
		  ctx->receivebuffer->capacity, oldest ? print_timespec(&oldest_play_at) : "-", print_timespec(&ctime));
}

bool intercom_put_chunk(intercom_ctx *ctx, pcmChunk *chunk) {
	remove_old_data_from_receivebuffer(ctx);

	if (!pqueue_enqueue(ctx->receivebuffer, chunk)) {
		log_error("receive buffer is full: dropping chunk\n");
		chunk_free_members(chunk);
		free(chunk);
		return false;
	}
	underrun = false;

	log_debug("placed chunk in receivebuffer\n");
	return true;
}

bool is_next_chunk(uint32_t seq) {
	intercom_ctx *ctx = &snapctx.intercom_ctx;

	return (((seq == 0) && (ctx->lastreceviedseqno == NONCE_MAX)) ||
		((seq - 1) == ctx->lastreceviedseqno && ctx->lastreceviedseqno != NONCE_MAX));
};

bool already_requesting(intercom_ctx *ctx, uint32_t nonce) {
	audio_packet ap = {.nonce = nonce};
	audio_packet *already_requesting = VECTOR_LSEARCH(&ap, ctx->missing_packets, cmp_audiopacket);
	return !!already_requesting;
}

bool intercom_handle_audio(intercom_ctx *ctx, intercom_packet_audio *packet, int packet_len) {
	// TODO: Implementing TLV format for audio data will de-couple readms from the packet size.
	uint8_t *packetpointer = &((uint8_t *)packet)[sizeof(intercom_packet_audio)];
	int currentoffset = CHUNK_HEADER_SIZE + sizeof(intercom_packet_audio);

	if (packet_len < currentoffset) {
		log_error("dropping audio packet: %d bytes is shorter than its headers\n", packet_len);
		return false;
	}

	pcmChunk *chunk = snap_alloc(sizeof(pcmChunk));
	pcmChunk pchunk = {};
	memcpy(&pchunk, packetpointer, CHUNK_HEADER_SIZE);

	chunk_copy_meta(chunk, &pchunk);
	chunk_ntoh(chunk);

	if (chunk->size > packet_len - currentoffset) {
		log_error("dropping audio packet: chunk size %d exceeds the %d payload bytes received\n", chunk->size, packet_len - currentoffset);
		free(chunk);
		return false;
	}

	if (chunk->codec > CODEC_FLAC || !chunk->samples || chunk->samples > AUDIO_MAX_SAMPLE_RATE || !chunk->channels ||
	    chunk->channels > AUDIO_MAX_CHANNELS || !chunk->frame_size || chunk->frame_size > AUDIO_MAX_FRAME_SIZE) {
		log_error("dropping audio packet with invalid chunk format: samples %u, frame_size %u, channels %u, codec %u\n", chunk->samples,
			  chunk->frame_size, chunk->channels, chunk->codec);
		free(chunk);
		return false;
	}

	chunk->data = chunk->size ? snap_alloc(chunk->size) : NULL;
	if (chunk->size)
		memcpy(chunk->data, &((uint8_t *)packet)[currentoffset], chunk->size);

	uint32_t this_seqno = ntohl(packet->hdr.nonce);
	remove_request(this_seqno);  // we received the packet all right. Let's not request it again.

	log_debug("handling audio data\n");
	int chunk_ms = chunk_getduration_ms(chunk);
	if (chunk_ms <= 0) {
		log_error("dropping audio packet: chunk duration is %d ms\n", chunk_ms);
		free(chunk->data);
		free(chunk);
		return false;
	}
	// when buffer is empty, it may not have been initialized and thus the server may have adjusted its chunk size.
	if (!(ctx->receivebuffer && ctx->receivebuffer->capacity)) {
		log_error("buffer not initialized. Old size: %lu\n", ctx->receivebuffer ? ctx->receivebuffer->capacity : 0);
		realloc_intercom_buffer_when_required(ctx, ntohs(packet->bufferms), chunk_ms);
	}
	if (!ctx->receivebuffer || !ctx->receivebuffer->capacity) {
		log_error("dropping audio packet: receive buffer is not initialized\n");
		chunk_free_members(chunk);
		free(chunk);
		return false;
	}

	struct timespec play_at = {
	    .tv_sec = chunk->play_at_tv_sec,
	    .tv_nsec = chunk->play_at_tv_nsec,
	};

	log_verbose("read chunk from packet (%d): %d samples: %d frame size: %d channels: %d packet length: %d, to be played at %s\n", this_seqno,
		    chunk->size, chunk->samples, chunk->frame_size, chunk->channels, packet_len, print_timespec(&play_at));

	struct timespec ctime;
	obtainsystime(&ctime);

	if (timespec_cmp(play_at, ctime) > 0) {
		if (!is_next_chunk(this_seqno)) {
			if (this_seqno == ctx->lastreceviedseqno) {
				log_debug("dropping duplicate audio chunk with seqno %u\n", this_seqno);
				chunk_free_members(chunk);
				free(chunk);
				return false;
			}
			bool is_chunk_retransmit = this_seqno < ctx->lastreceviedseqno;
			uint32_t gap = this_seqno - ctx->lastreceviedseqno;
			bool is_chunk_far_in_future = (!is_chunk_retransmit) && gap >= ctx->receivebuffer->capacity;

			if (!is_chunk_retransmit) {
				if (is_chunk_far_in_future) {
					log_error("WARN: huge loss of %u packets detected. Resetting seqno. This will be audible\n", gap);
					ctx->lastreceviedseqno = this_seqno;
					realloc_intercom_buffer(ctx, ctx->receivebuffer->capacity);
				} else {
					log_error(
					    "Packet loss for %u packets detected: Last received audio chunk had seqno %u, we just received %u.\n",
					    gap - 1, ctx->lastreceviedseqno, this_seqno);

					// TODO: place multiple TLV for request into a single packet for more efficiency
					uint32_t oldest_needed =
					    this_seqno > ctx->receivebuffer->capacity ? this_seqno - ctx->receivebuffer->capacity : 0;
					uint32_t max_requests = (ctx->lastreceviedseqno > oldest_needed ? ctx->lastreceviedseqno : oldest_needed) + 1;
					for (uint32_t i = max_requests; i < this_seqno; ++i) {
						if (!already_requesting(ctx, i)) {
							audio_packet ap = {.nonce = i};
							VECTOR_ADD(snapctx.intercom_ctx.missing_packets, ap);
							limit_missing_packets(ctx, ctx->receivebuffer->capacity);
							intercom_send_request(ctx, &ap);
							log_verbose("requested packet with seqno: %u for client: %u\n", i, ctx->nodeid);
						}
					}
				}
			}
		}

		log_debug("storing chunk\n");
		if (!intercom_put_chunk(ctx, chunk))
			return false;
		if (this_seqno > ctx->lastreceviedseqno)
			ctx->lastreceviedseqno = this_seqno;

		if (chunk->frame_size != snapctx.alsaplayer_ctx.frame_size || (chunk->channels != snapctx.alsaplayer_ctx.channels) ||
		    (chunk->samples != snapctx.alsaplayer_ctx.rate)) {
			log_error("chunk size is not equal to alsa init size - (re-)initializing with samples: %lu sample size: %d, channels %d\n",
				  chunk->samples, chunk->frame_size, chunk->channels);

			alsaplayer_remove_task(&snapctx.alsaplayer_ctx);
			alsaplayer_uninit(&snapctx.alsaplayer_ctx);
		}

		if (!snapctx.alsaplayer_ctx.initialized) {
			snapctx.alsaplayer_ctx.frame_size = chunk->frame_size;
			snapctx.alsaplayer_ctx.channels = chunk->channels;
			snapctx.alsaplayer_ctx.rate = chunk->samples;

			alsaplayer_init(&snapctx.alsaplayer_ctx);
			if (snapctx.alsaplayer_ctx.initialized)
				init_alsafd(&snapctx.alsaplayer_ctx);
		}
		return true;
	} else {
		log_error("discarding chunk %d (play at: %s) - too late, it is now %s.\n", this_seqno, print_timespec(&play_at),
			  print_timespec(&ctime));
		chunk_free_members(chunk);
		free(chunk);
		if (this_seqno > ctx->lastreceviedseqno) {
			ctx->lastreceviedseqno = this_seqno;
		}
		prune_missing_packets(ctx, this_seqno);
		return false;
	}
}

void intercom_handle_packet(intercom_ctx *ctx, uint8_t *packet, ssize_t packet_len, struct in6_addr *peer, uint16_t port) {
	if (packet_len < (ssize_t)sizeof(intercom_packet_hdr)) {
		log_error("dropping packet with %zd bytes: too short to hold an intercom header\n", packet_len);
		return;
	}

	intercom_packet_hdr *hdr = (intercom_packet_hdr *)packet;

	if (hdr->version == PACKET_FORMAT_VERSION) {
		if (ntohs(hdr->clientid) != ctx->nodeid) {
			log_error("dropping packet addressed to client %d, we are client %d\n", ntohs(hdr->clientid), ctx->nodeid);
			return;
		}
		if (intercom_recently_seen(ctx, hdr)) {
			if (already_requesting(ctx, hdr->nonce))
				log_error("DROPPING audio packet with id %lu which we have previously seen yet newly requested.\n", hdr->nonce);
			else
				log_error("DROPPING audio packet with id %lu which we have previously seen.\n", hdr->nonce);
			return;
		}

		intercom_recently_seen_add(ctx, hdr);
		if (hdr->type == SERVER_OPERATION)
			intercom_handle_server_operation(ctx, (intercom_packet_sop *)packet, packet_len);
		if (hdr->type == AUDIO_DATA)
			intercom_handle_audio(ctx, (intercom_packet_audio *)packet, packet_len);

	} else {
		log_error("unknown packet with version %i received on intercom from %s port %i. Ignoring content and dropping the packet\n",
			  hdr->version, print_ip(peer), port);
	}
}

void intercom_reinit(void *d) {
	intercom_ctx *ctx = (intercom_ctx *)d;

	ctx->receivebuffer = NULL;
	VECTOR_INIT(ctx->recent_packets);
	VECTOR_INIT(ctx->missing_packets);

	int tmp = getaddrinfo_a(GAI_WAIT, dns_req, 1, NULL);
	if (tmp) {
		log_error("getaddrinfo_a() failed: %s\n", gai_strerror(tmp));
	}
	if (!gai_error(dns_req[0]))
		obtain_ip_from_getaddr(&ctx->serverip);
	else
		exit_error("unable to resolve server %s\n", snapctx.servername);
	tmp = getaddrinfo_a(GAI_NOWAIT, dns_req, 1, NULL);
	if (tmp) {
		log_error("getaddrinfo_a() failed: %s\n", gai_strerror(tmp));
	}

	ctx->fd = socket(PF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (ctx->fd < 0)
		exit_error("creating socket for intercom on node-IP");

	// no connect(): sends go through explicit sendto(), and a connected socket
	// would drop replies whose source differs from the peer (e.g. server name
	// resolving to a loopback alias like 127.0.1.1, from which the kernel never
	// sources; it answers from 127.0.0.1).
	intercom_hello(ctx, &ctx->serverip, ctx->port);
}

void intercom_uninit(intercom_ctx *ctx) {
	free(((struct intercom_task *)(ctx->hello_task->data))->packet);
	free(((struct intercom_task *)(ctx->hello_task->data))->recipient);
	free(ctx->hello_task->data);
	drop_task(&snapctx.taskqueue_ctx, ctx->hello_task);
	close(ctx->fd);
	ctx->lastreceviedseqno = 0;

	clear_receivebuffer(ctx);
	clear_missing_packets(ctx);
	VECTOR_FREE(ctx->missing_packets);
	VECTOR_FREE(ctx->recent_packets);
}

void intercom_init(intercom_ctx *ctx) {
	obtainrandom(&nonce, sizeof(uint32_t), 0);
	dns_req[0] = calloc(1, sizeof(*dns_req[0]));
	dns_req[0]->ar_name = strdup(snapctx.servername);
	dns_req[0]->ar_request = calloc(1, sizeof(struct addrinfo));
	struct addrinfo hints = {};
	hints.ai_family = AF_INET6;
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_flags = AI_V4MAPPED | AI_ADDRCONFIG;
	hints.ai_protocol = 0;
	memcpy((struct addrinfo *)dns_req[0]->ar_request, &hints, sizeof(hints));

	intercom_reinit(ctx);
}
