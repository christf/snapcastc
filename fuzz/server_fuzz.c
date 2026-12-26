#include "alloc.h"
#include "clientmgr.h"
#include "fuzz_clock.h"
#include "intercom_common.h"
#include "intercom_srv.h"
#include "snapcast.h"
#include "stream.h"
#include "taskqueue.h"
#include "util.h"

#include <arpa/inet.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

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
  VECTOR_INIT(snapctx.streams);

  stream s = {};
  stream_init(&s);
  s.codec = FLAC;
  s.inputpipe.read_ms = 20;
  s.name = snap_strdup("default");
  client_t c = {.id = 42, .port = 1705};
  VECTOR_ADD(s.clients, c);
  VECTOR_ADD(snapctx.streams, s);

  return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz_clock_init(data, size);
  struct in6_addr peer = {};
  uint16_t port = 1705;
  intercom_handle_packet(&snapctx.intercom_ctx, (uint8_t *)data, (ssize_t)size,
                         &peer, port);
  return 0;
}
