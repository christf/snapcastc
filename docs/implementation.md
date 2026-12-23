# Implementation details

## Stream URI parsing (`src/stream.c`)
Format:
```text
pipe:///path/to/fifo?buffer_ms=20&codec=flac&name=default&sampleformat=48000:16:2
```
- `buffer_ms` -> `inputpipe.read_ms`
- `codec` -> `pcm|opus|flac`
- `sampleformat` -> `rate:bits:channels` (bits stored as bytes in `samplesize`)
- Validates required fields and chunk size (`<= UINT16_MAX`).
- FLAC requires 16-bit.
- Opus initializes encoder with MSS derived from MTU minus headers.

## Server loop (`src/server.c`)
- epoll watches: taskqueue, intercom UDP fd, control socket, client control sockets, inputpipe fds.
- On inputpipe readable: `inputpipe_handle()` fills chunk. When complete:
  - FLAC: copy chunk, encode, send only on success (`codec == CODEC_FLAC`).
  - PCM: send chunk directly.
  - OPUS: encode in place, send.
- `intercom_send_audio()` stamps per-client `clientid` before unicast; stores a copy for retransmit.

## Input pipe (`src/inputpipe.c`)
- Reads until `chunksize` bytes complete.
- `chunksize` is `size_t` (computed from ms/rate/channels/frame size).
- Chunk timestamps advance by `read_ms`; on underrun/late start uses current time + offset.

## Intercom packet layout (`src/intercom_common.h`, `src/intercom_srv.c`, `src/intercom_client.c`)
Audio packet:
- `intercom_packet_audio` (hdr + bufferms)
- followed by serialized `pcmChunk` header fields
- followed by payload bytes (`chunk->size`)

Client validates:
- packet addressed to this client id
- `packet_len` within bounds and >= header+chunk
- chunk sample rate, frame size, channel count, size, and codec within safe limits, and `chunk_len` fits payload

Large packets: receiver uses `INTERCOM_MAX_PACKET_SIZE` heap buffer.

## FLAC codec (`src/flaccodec.c`)
Encode:
- builds int32 PCM buffer from S16LE input.
- `FLAC__stream_encoder_new()` + set channels/rate/bps + compression level 8.
- `init_stream` with growable write callback.
- process interleaved, finish, delete.
- rejects encoded size > `UINT16_MAX`.
- on failure logs and sends 5 ms of silence instead of the unencodable chunk.

Decode:
- read callback over in-memory payload; write callback appends decoded S16LE.
- metadata callback captures STREAMINFO.
- accepts only when end-of-stream decode succeeds and STREAMINFO matches header.
- on success swaps `chunk->data` to decoded PCM and sets `CODEC_PCM`.
- on failure frees temp/output and returns 5 ms empty PCM chunk.

## Opus codec (`src/opuscodec.c`)
- Per-chunk decode creates decoder lazily in pcmchunk static ctx.
- Encode writes into MTU-sized stack buffer, copies back into chunk.
- Invalid encode size is treated as error (caller sends silence instead).

## Unknown codecs
- `stream_parse` rejects unknown `codec=` strings with an error hinting a client upgrade may be required.
- `chunk_decode` rejects unknown transport codecs with the same hint and degrades to 5 ms empty PCM.

## Fuzzing
- `fuzz/client_fuzz.c` feeds UDP packets into `intercom_handle_packet()` on a client context.
- `fuzz/server_fuzz.c` feeds UDP client-operation packets into `intercom_handle_packet()` on a server context.
- Build with `cmake -S . -B build-fuzz -DWITH_FUZZING=ON -DCMAKE_BUILD_TYPE=Debug` (requires clang with libFuzzer).
- Run `scripts/fuzz.sh [client|server|both]`; `FUZZ_SECONDS` sets the time budget.

## Tests
- `src/server-test.c`: stream parsing, flac roundtrip (44100/48000, mono/stereo, realloc/growth), malformed decode, STREAMINFO mismatch, intercom malformed-packet handling.
- `src/client-test.c`: pqueue ordering, client-id validation, flac decode and duration.

## Known constraints
- `pcmChunk.size` and wire size field are 16-bit; large `buffer_ms` can overflow for raw PCM and may be too large for encoded payloads.
- Server stores per-stream audio packets for retransmit until aged out.
- Some pre-existing TODOs remain (see `stream.c`, `server.c`).
