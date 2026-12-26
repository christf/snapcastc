#include "alloc.h"
#include "alsaplayer.h"
#include "fuzz_clock.h"
#include "intercom_client.h"
#include "intercom_common.h"
#include "pqueue.h"
#include "snapcast.h"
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
  snapctx.intercom_ctx.nodeid = 42;
  snapctx.intercom_ctx.port = 1705;
  snapctx.intercom_ctx.mtu = 1500;
  snapctx.bufferms = 100;
  VECTOR_INIT(snapctx.intercom_ctx.recent_packets);
  VECTOR_INIT(snapctx.intercom_ctx.missing_packets);
  snapctx.intercom_ctx.receivebuffer = pqueue_new(receivebuffer_cmp, 10);

  snapctx.alsaplayer_ctx.pcm.name = "null";
  snapctx.alsaplayer_ctx.card = "default";
  snapctx.alsaplayer_ctx.mixer = "Master";
  snapctx.alsaplayer_ctx.is_softvol = true;
  snapctx.alsaplayer_ctx.softvol_level = 100;
  snapctx.alsaplayer_ctx.main_poll_fd_capacity = 16;
  snapctx.alsaplayer_ctx.main_poll_fd = snap_alloc0(
      snapctx.alsaplayer_ctx.main_poll_fd_capacity * sizeof(struct pollfd));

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
