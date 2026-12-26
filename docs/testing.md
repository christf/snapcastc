# Testing

## Build
```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

ASAN build (note: existing leaks may cause test binaries to exit nonzero):
```sh
cmake -S . -B build-asan -DWITH_ASAN=On
cmake --build build-asan -j
```

## Unit/integration-style tests
Run both test binaries:
```sh
./build/src/snapcast-test-srv
./build/src/snapcast-test-client
```
Expected: `PASSED` and nonzero `Tests run` count.

Current coverage includes:
- stream URI parsing (including flac 44.1kHz and invalid flac sampleformat)
- oversized raw PCM chunk rejection
- FLAC encode/decode roundtrip, malformed payload handling, STREAMINFO mismatch
- client flac decode/duration
- malformed intercom packet handling, pqueue behavior

## Manual localhost smoke test (FLAC, 44100 Hz)
```sh
tmp=/tmp/snapflac-manual
rm -rf "$tmp"; mkdir -p "$tmp"; mkfifo "$tmp/fifo"

./build/src/snapcast-server -b 1000 \
  -s "pipe://$tmp/fifo?buffer_ms=20&codec=flac&name=default&sampleformat=44100:16:2" \
  -p 17043 -d -v > "$tmp/server.log" 2>&1 & srv=$!

./build/src/snapcast-client -H 127.0.0.1 -p 17043 -s null -v > "$tmp/client.log" 2>&1 & cli=$!
sleep 2

sox "/home/christof/nobackup/musi/neu/Die Fantastischen Vier/Die da_.mp3" \
  -r 44100 -t raw -b 16 -e signed -c 2 "$tmp/fifo" > "$tmp/sox.log" 2>&1 & soxpid=$!

sleep 5
kill $cli $srv $soxpid 2>/dev/null || true; wait 2>/dev/null || true

grep -a "encode flac:\|sending audio packet" "$tmp/server.log" | head
grep -a "buffer not initialized\|chunk size is not equal" "$tmp/client.log" | head
```
Evidence of success: server logs `encode flac:` and `sending audio packet ...`; client initializes ALSA with `samples: 44100 sample size: 2, channels 2`.

## Manual localhost smoke test (Opus, 48000 Hz)
```sh
tmp=/tmp/snapopus-manual
rm -rf "$tmp"; mkdir -p "$tmp"; mkfifo "$tmp/fifo"

./build/src/snapcast-server -b 1000 \
  -s "pipe://$tmp/fifo?buffer_ms=20&codec=opus&name=default&sampleformat=48000:16:2" \
  -p 17044 -d -v > "$tmp/server.log" 2>&1 & srv=$!

./build/src/snapcast-client -H 127.0.0.1 -p 17044 -s null -v > "$tmp/client.log" 2>&1 & cli=$!
sleep 2

sox "/home/christof/nobackup/musi/neu/Die Fantastischen Vier/Die da_.mp3" \
  -r 48000 -t raw -b 16 -e signed -c 2 "$tmp/fifo" > "$tmp/sox.log" 2>&1 & soxpid=$!

sleep 5
kill $cli $srv $soxpid 2>/dev/null || true; wait 2>/dev/null || true

grep -a "encode opus:\|sending audio packet" "$tmp/server.log" | head
grep -a "samples: 48000" "$tmp/client.log" | head
```

## Fuzzing
Requires clang with libFuzzer:
```sh
FUZZ_SECONDS=60 scripts/fuzz.sh all
FUZZ_MSAN=1 FUZZ_SECONDS=30 scripts/fuzz.sh all
FUZZ_SCALE_SECONDS=600 FUZZ_JOBS=4 scripts/fuzz-scale.sh
COVERAGE_SECONDS=60 scripts/ci_coverage.sh
```
`fuzz-client` and `fuzz-server` run ASAN/UBSAN against separate client/server UDP entry points; `fuzz-codec` exercises FLAC/Opus encode/decode, `chunk_decode`, `stream_parse`, JSON-RPC parsing, and `inputpipe_handle`.
Deterministic seeds are generated into the build directory by `scripts/gen_fuzz_seeds.py` using `fuzz/intercom.dict` as the fuzzing dictionary; no binary corpora are tracked in git.
All harnesses drive `obtainsystime()` and the taskqueue clock from a deterministic per-input value via `fuzz/fuzz_clock.c`.
MSan builds stub `snd_pcm_open` to avoid uninstrumented system libasound and unpoison buffers written by uninstrumented libFLAC/libopus.

## Static analysis
```sh
BUILD_DIR=/tmp/snapcastc-static-build scripts/ci_static_analysis.sh
```
Runs the strict warning build and unit tests, curated `clang-tidy` checks, `cppcheck`, and `scan-build`.

## Formatting
```sh
scripts/ci_clang_format.sh master
```
CI runs this check for changed C files on pull requests.

## Notes
- Use `-s null` (if supported by the local ALSA build) for headless smoke tests to avoid real audio device dependencies.
- `NETWORK BUFFER UNDERRUN` can appear in short smoke runs when playback starts before enough buffered audio arrives; it is not by itself proof that codec decode failed.
- Full real-device sync/latency validation requires real ALSA output devices and (for FLAC fragmentation) a real LAN.
