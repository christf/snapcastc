# Goals

## Project goal
`snapcastc` is a minimal synchronous multi-room audio player.

- A server reads PCM audio from a named pipe, chunks it, timestamps it, and sends it over UDP.
- One or more clients receive chunks, buffer them, decode them if needed, and play them in sync through ALSA.

## Core goals
- **Synchronous playback** across clients by scheduling playback against chunk timestamps and adjusting with ALSA delay / sample drop-insert / resampling.
- **Low-dependency C implementation** (C11/GNU11, small codebase, no C++ runtime like the reference snapcast server).
- **UDP transport** for audio data (`intercom`), with client hello/timeout and per-chunk retransmit requests.
- **Pluggable transport codec per stream**: raw PCM, Opus, or FLAC (16-bit).

## Non-goals / current limitations
- Linux only; ALSA only.
- Fixed client playback format selected at stream start (rate/channels/sample size come from stream/sampleformat).
- No mixer/control protocol compatibility with upstream snapcast beyond what this project implements.
- No authentication/encryption.
- `codec=pcm` and `codec=flac` are constrained by the 16-bit `pcmChunk.size` wire field (`<= 65535` bytes per chunk).
