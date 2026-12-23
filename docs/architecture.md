# Architecture

## Binaries
- `snapcast-server` (`src/server.c`): reads pipes, encodes chunks, serves control JSON-RPC, sends audio.
- `snapcast-client` (`src/client.c`): announces itself to server, receives audio, buffers/decodes, plays via ALSA.
- Tests: `snapcast-test-srv`, `snapcast-test-client` (`src/*-test.c`).

## Main modules

### Server side
- `inputpipe.*`: opens named pipe nonblocking, reads fixed-size PCM chunks, timestamps them (`play_at`), handles underrun/idle/throttle.
- `stream.*`: parses `pipe://...?...` stream URIs and owns per-stream state (codec, inputpipe, opus/flac encoder ctx, clients, packet buffer).
- `server.c`: epoll loop; reads inputpipe, dispatches encode/send by `stream->codec`.
- `intercom_srv.*`: builds audio packets, stores them in per-stream `packet_buffer` for retransmit, unicasts to active clients; handles hello/request/ops.
- `clientmgr.*`: server-side client tracking / timeout.
- `socket.*` + `jsonrpc.*`: TCP control API (JSON-RPC) for stream/client control.

### Client side
- `intercom_client.*`: sends hello, receives audio/control packets, validates packet size/source/client id, queues chunks by nonce, requests missing packets.
- `pqueue.*`: min-priority queue for received chunks (ordered by `play_at`).
- `alsaplayer.*`: ALSA init, playback loop, sync correction (drop/insert frames, speed adjustment via soxr), mixer/volume.
- `client.c`: poll loop over ALSA fds + taskqueue + intercom socket.

### Shared
- `pcmchunk.*`: chunk metadata, wire (de)serialization helpers, duration, decode dispatch.
- `opuscodec.*`: Opus encode/decode. Decoder keeps persistent state (`static opuscodec_ctx` in pcmchunk.c) and reinitializes when sample rate/channel count changes.
- `flaccodec.*`: FLAC encode/decode. **Per-chunk independent streams** (fresh encoder/decoder each chunk) so UDP loss does not corrupt later decoding.
- `intercom_common.*`: packet/TLV definitions, common send/receive/recent-packet helpers.
- `taskqueue.*`: timerfd-backed scheduled callbacks.
- `timespec.*`, `util.*`, `alloc.*`, `syscallwrappers.*`, `vector.h`.

## Data flow
1. Server `inputpipe_handle()` reads PCM into `stream->inputpipe.chunk`.
2. `server.c` dispatches:
   - `FLAC`: copy chunk metadata, `encode_flac_handle()` rewrites copy to point at encoder-owned buffer, send copy.
   - `PCM`: send raw chunk as-is.
   - `OPUS` (default): `encode_opus_handle()` encodes in-place into chunk buffer, send.
3. `intercom_send_audio()` builds wire packet `[intercom_packet_audio hdr][pcmChunk header][payload]`, stores packet for retransmit, unicasts to clients.
4. Client `intercom_handle_audio()` validates format and payload length, copies payload (`snap_alloc`), converts header to host order, and queues the chunk by `play_at` in `pqueue`.
5. Player pops due chunks, `chunk_decode()` decodes OPUS/FLAC to PCM, ALSA writes frames.

## Key data structures
- `pcmChunk` (`pcmchunk.h`): wire/header metadata + `data` pointer. `size` is `uint16_t`.
- `intercom_packet_audio` (`intercom_common.h`): UDP audio packet header (`nonce`, `clientid`, `bufferms`).
- `stream` (`stream.h`): per-input stream state.
- `snapctx_t` (`snapcast.h`): global process context (server and client use different fields).
