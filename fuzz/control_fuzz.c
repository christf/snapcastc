#include "alloc.h"
#include "clientmgr.h"
#include "fuzz_clock.h"
#include "socket.h"
#include "snapcast.h"
#include "stream.h"
#include "taskqueue.h"
#include "util.h"

#include <fcntl.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

snapctx_t snapctx = {};

int LLVMFuzzerInitialize(int *argc, char ***argv) {
	(void)argc;
	(void)argv;

	snapctx.taskqueue_ctx.fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	snapctx.intercom_ctx.fd = socket(PF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	snapctx.intercom_ctx.port = 1705;
	snapctx.intercom_ctx.mtu = 1500;
	snapctx.bufferms = 100;
	VECTOR_INIT(snapctx.intercom_ctx.recent_packets);
	VECTOR_INIT(snapctx.intercom_ctx.missing_packets);
	VECTOR_INIT(snapctx.socket_ctx.clients);
	VECTOR_INIT(snapctx.streams);

	// a running server always has fully parsed streams: stream_parse() failures
	// exit before the control port is opened
	stream s = {};
	stream_init(&s);
	s.codec = AUDIO_PCM;
	s.inputpipe.read_ms = 20;
	s.inputpipe.fname = snap_strdup("/tmp/snapfifo");
	s.inputpipe.samples = 48000;
	s.inputpipe.samplesize = 2;
	s.inputpipe.channels = 2;
	s.raw = snap_strdup("pipe:///tmp/snapfifo?buffer_ms=20&name=default&sampleformat=48000:16:2");
	s.name = snap_strdup("default");
	client_t c = {.id = 42, .port = 1705};
	VECTOR_ADD(s.clients, c);
	VECTOR_ADD(snapctx.streams, s);

	return 0;
}

// drives socket_handle_client(), the TCP control port entry point, through a
// real socket so the handlers see exactly what a network peer sends
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	fuzz_clock_init(data, size);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		return 0;
	// the server sets accepted sockets to non-blocking; without this the
	// harness blocks in read() whenever the input runs dry
	fcntl(sv[0], F_SETFL, O_NONBLOCK);

	size_t sent = 0;
	while (sent < size) {
		ssize_t n = write(sv[1], data + sent, size - sent);
		if (n <= 0)
			break;
		sent += (size_t)n;
	}

	socketclient sc = {.fd = sv[0]};
	char drain[512];
	for (int i = 0; i < 64; ++i) {
		if (socket_handle_client(&snapctx.socket_ctx, &sc) < 0)
			break;
		// drop responses so the socket buffer cannot fill up and wedge the harness
		while (recv(sv[1], drain, sizeof(drain), MSG_DONTWAIT) > 0)
			;
	}

	close(sv[0]);
	close(sv[1]);
	return 0;
}