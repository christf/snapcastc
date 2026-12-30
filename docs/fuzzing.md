# Fuzzing

## Harnesses

| Target       | Source                | Covers                                                          |
|--------------|-----------------------|-----------------------------------------------------------------|
| `fuzz-client`  | `fuzz/client_fuzz.c`  | client intercom (UDP) receive path                              |
| `fuzz-server`  | `fuzz/server_fuzz.c`  | server UDP intercom path                                        |
| `fuzz-codec`   | `fuzz/codec_fuzz.c`   | opus/flac/pcm chunk codecs                                      |
| `fuzz-control` | `fuzz/control_fuzz.c` | TCP control port: `socket_handle_client()` → JSON-RPC handlers  |

Seeds come from `scripts/gen_fuzz_seeds.py`, the dictionary is `fuzz/intercom.dict`.
All harnesses are libFuzzer-native (`LLVMFuzzerTestOneInput`) and built with
`-DWITH_FUZZING=ON` (clang, ASan+UBSan; `FUZZ_MSAN=1` switches to MSan with an
ALSA stub).

## Running

- Short/smoke: `scripts/fuzz.sh [client|server|codec|control|all]` — knobs:
  `FUZZ_SECONDS` (default 60), `FUZZ_JOBS`, `FUZZ_MAX_LEN`, `BUILD`
- Longer campaigns: `scripts/fuzz-scale.sh` — `FUZZ_SCALE_SECONDS` (default 600
  per target), `FUZZ_JOBS`, `FUZZ_SCALE_MINIMIZE=1` merges a minimized corpus back
- Local runner with crash handling: `scripts/fuzz-notify.sh` — runs each harness,
  minimizes new crashes, appends an alert JSON to the ledger
  (`~/.local/state/snapcastc-fuzz/ledger.jsonl`, dedupe by sha256) and pipes it to
  `NOTIFY_CMD` when set, e.g. `NOTIFY_CMD='sendxmpp -s server.tld bot@server.tld'`.
  Knobs: `FUZZ_SECONDS`, `FUZZ_TARGETS`, `FUZZ_LEDGER`, `FUZZ_MINIMIZE_SECONDS`,
  `FUZZ_MAX_INLINE` (skip base64 above this size)
- CI: the `fuzz-smoke` job runs `scripts/fuzz.sh all` with `FUZZ_SECONDS=10`

## Network driver

`scripts/fuzz_control_network.py` mutates control-protocol lines against a live
server (`--host/--port/--rounds/--seed`). Run the server under ASan so memory
errors become crashes:

```sh
cmake -S . -B build-asan -DWITH_ASAN=ON && cmake --build build-asan
./build-asan/src/snapcast-server &
python3 scripts/fuzz_control_network.py --rounds 1000
```

## Triage

1. Replay: `build/fuzz/fuzz-<target> <artifact>`
2. Minimize: `fuzz-<target> -minimize_crash=1 -artifact_prefix=/tmp/min/ <artifact>`
3. Fix, and add the minimized input as a regression test / seed before pushing.