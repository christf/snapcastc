# Design decisions

## Transport codecs
- `CODEC_PCM = 0`, `CODEC_OPUS = 1`, `CODEC_FLAC = 2` on the wire (`pcmchunk.h`).
- Stream codec is selected by `stream_parse()` from `codec=...` and stored as local enum (`PCM/OPUS/FLAC/INVALID`).
- Default server CLI stream options historically use opus; `parse_codec()` maps `pcm`, `opus`, `flac`.

## FLAC
- **Independent per-chunk streams**: each encoded chunk is a complete FLAC stream (`fLaC` + STREAMINFO + frames). Decoder/encoder are created and destroyed per chunk.
  - Rationale: UDP packets may be lost/reordered/retransmitted; persistent decoder state would corrupt on loss.
- Encoder writes into a **ctx-owned growable buffer** (`flaccodec_ctx.out`). The server passes a **copy** of `inputpipe.chunk` so inputpipe's read buffer is never aliased/freed.
- Decoder allocates a fresh PCM output buffer, frees the encoded packet payload, and on error degrades to a 5 ms empty PCM chunk (same failure model as Opus).
- STREAMINFO is validated against the chunk header (rate/channels/bps); mismatch => empty chunk.
- Compression level is set to maximum (`8`).
- 16-bit only; enforced at parse time.

## PCM passthrough
- `codec=pcm` sends raw PCM chunks without codec transform.
- Raw PCM uses `pcmChunk.size` (`uint16_t`) on the wire, so stream parse rejects chunk sizes that do not fit.

## Opus
- Opus remains default for normal rates.
- Encode uses stack buffer sized from MTU; encoder init fails hard on invalid params (existing behavior).
- Encode now refuses negative/oversized output instead of memcpy'ing a negative size.

## UDP / fragmentation
- Audio packets are sent as single UDP datagrams. FLAC packets may exceed MTU and be IP-fragmented.
- Receiver buffer is `INTERCOM_MAX_PACKET_SIZE` (max uint16 payload + headers), not MTU-sized, to avoid `recvfrom()` truncation dropping fragmented/reassembled-large payloads.
- Retransmits are requested by nonce when the client observes gaps.

## Timing / sync
- Server timestamps chunks with `play_at` based on buffer/read cadence.
- Client drops late chunks, requests missing nonces, and uses ALSA/playback timing to keep sync.

## Memory / ownership
- `chunk.data` ownership is context-specific:
  - server inputpipe owns its read buffer.
  - encoded FLAC output is owned by `flaccodec_ctx.out`.
  - client receive path allocates packet payload copies (`snap_alloc`) and decoder replaces/frees as needed.
- `chunk_free_members()` frees `chunk->data` and resets metadata.
