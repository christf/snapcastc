#include "alloc.h"
#include "flaccodec.h"
#include "fuzz_clock.h"
#include "inputpipe.h"
#include "jsonrpc.h"
#include "opuscodec.h"
#include "pcmchunk.h"
#include "snapcast.h"
#include "socket.h"
#include "stream.h"
#include "taskqueue.h"
#include "util.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef FUZZ_MSAN
void __msan_unpoison(const volatile void *a, size_t size);
#define FUZZ_UNPOISON(p, n) __msan_unpoison((p), (n))
#else
#define FUZZ_UNPOISON(p, n) ((void)0)
#endif

snapctx_t snapctx = {};
static opuscodec_ctx opus_ctx;
static int null_fd = -1;

int LLVMFuzzerInitialize(int *argc, char ***argv) {
  (void)argc;
  (void)argv;

  null_fd = open("/dev/null", O_WRONLY);
  taskqueue_init(&snapctx.taskqueue_ctx);
  snapctx.intercom_ctx.fd = -1;
  snapctx.intercom_ctx.mtu = 1500;
  snapctx.bufferms = 100;
  VECTOR_INIT(snapctx.streams);

  opus_ctx.mss = 1275;
  opus_ctx.bitrate = 128000;
  opus_init_encoder(&opus_ctx, 1275, 48000, 2);
  opus_init_decoder(&opus_ctx, 48000, 2);
  return 0;
}

static pcmChunk make_pcm(const uint8_t *data, size_t size, uint32_t samples,
                         uint8_t channels, uint8_t frame_size) {
  pcmChunk chunk = {
      .samples = samples,
      .channels = channels,
      .frame_size = frame_size,
      .size = (uint16_t)size,
      .codec = CODEC_PCM,
      .data = snap_alloc(size ? size : 1),
  };
  if (size)
    memcpy(chunk.data, data, size);
  return chunk;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz_clock_init(data, size);
  if (size < 2)
    return 0;

  uint8_t mode = data[0] & 7;
  const uint8_t *payload = data + 1;
  size_t payload_len = size - 1;

  if (payload_len > 8192)
    payload_len = 8192;

  if (mode == 0 || mode == 1) {
    uint32_t samples = mode == 0 ? 48000 : 44100;
    uint8_t channels = (mode == 0 ? 2 : 1);
    uint8_t frame_size = 2;
    pcmChunk chunk =
        make_pcm(payload, payload_len & ~1U, samples, channels, frame_size);
    uint8_t *pcm = chunk.data;
    flaccodec_ctx flac_ctx = {};
    encode_flac_handle(&flac_ctx, &chunk);
    FUZZ_UNPOISON(flac_ctx.out, flac_ctx.out_capacity);
    if (chunk.data == pcm)
      chunk.data = NULL;
    if (chunk.codec == CODEC_FLAC) {
      uint8_t *encoded = snap_alloc(chunk.size);
      memcpy(encoded, chunk.data, chunk.size);
      flaccodec_ctx_free(&flac_ctx);
      chunk.data = encoded;
      decode_flac_handle(&chunk);
      FUZZ_UNPOISON(chunk.data, chunk.size);
    } else {
      flaccodec_ctx_free(&flac_ctx);
    }
    free(chunk.data);
    free(pcm);
  } else if (mode == 2) {
    pcmChunk chunk = make_pcm(payload, payload_len & ~3U, 48000, 2, 2);
    encode_opus_handle(&opus_ctx, &chunk);
    FUZZ_UNPOISON(chunk.data, chunk.size);
    decode_opus_handle(&opus_ctx, &chunk);
    FUZZ_UNPOISON(chunk.data, chunk.size);
    free(chunk.data);
  } else if (mode == 3) {
    char *raw = snap_alloc(payload_len + 1);
    memcpy(raw, payload, payload_len);
    raw[payload_len] = '\0';
    stream s = {};
    stream_init(&s);
    stream_parse(&s, raw);
    stream_free_members(&s);
    free(raw);
  } else if (mode == 4) {
#ifndef FUZZ_MSAN
    char *line = snap_alloc(payload_len + 1);
    memcpy(line, payload, payload_len);
    line[payload_len] = '\0';
    jsonrpc_request request = {};
    if (jsonrpc_parse_string(&request, line))
      handle_request(&request, null_fd);
    jsonrpc_free_members(&request);
    free(line);
#endif
  } else if (mode == 5) {
    pcmChunk chunk = make_pcm(payload, payload_len, 48000, 2, 2);
    chunk.codec = payload[0] % 3;
    chunk_decode(&chunk);
    FUZZ_UNPOISON(chunk.data, chunk.size);
    free(chunk.data);
  } else if (mode == 6) {
    pcmChunk chunk = make_pcm(payload, payload_len & ~1U, 48000, 2, 2);
    chunk.codec = CODEC_FLAC;
    decode_flac_handle(&chunk);
    FUZZ_UNPOISON(chunk.data, chunk.size);
    free(chunk.data);
  } else {
    int fds[2];
    if (pipe(fds) != 0)
      return 0;
    size_t write_len = payload_len > 4096 ? 4096 : payload_len;
    if (write(fds[1], payload, write_len) == -1) {
      close(fds[0]);
      close(fds[1]);
      return 0;
    }
    close(fds[1]);

    inputpipe_ctx ip = {
        .fname = "fuzz",
        .fd = fds[0],
        .state = IDLE,
        .samples = 48000,
        .samplesize = 2,
        .channels = 2,
        .read_ms = 20,
        .chunksize = 128 + (write_len % 512),
        .initialized = true,
    };
    ip.chunk.data = snap_alloc(ip.chunksize);
    ip.chunk.size = ip.chunksize;
    for (int i = 0; i < 8; ++i) {
      int ret = inputpipe_handle(&ip);
      if (ret == 1 || ret == 2)
        break;
    }
    drop_task(&snapctx.taskqueue_ctx, ip.idle_task);
    chunk_free_members(&ip.chunk);
    close(ip.fd);
  }

  return 0;
}
