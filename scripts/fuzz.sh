#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${BUILD:-/tmp/snapcastc-fuzz-build}
SECONDS=${FUZZ_SECONDS:-60}
TARGET=${1:-both}
DICT=${FUZZ_DICT:-"$ROOT/fuzz/intercom.dict"}
MAX_LEN=${FUZZ_MAX_LEN:-8192}
JOBS=${FUZZ_JOBS:-0}
EXTRA=${FUZZ_EXTRA:-}
CMAKE_EXTRA=${FUZZ_CMAKE_EXTRA:-}

if [ "${FUZZ_MSAN:-0}" = "1" ]; then
	CMAKE_EXTRA="$CMAKE_EXTRA -DWITH_MSAN=ON"
fi

cmake -S "$ROOT" -B "$BUILD" -DWITH_FUZZING=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo $CMAKE_EXTRA
cmake --build "$BUILD" --target fuzz-client fuzz-server fuzz-codec fuzz-control -j"$(nproc)"

SEED_DIR=${FUZZ_SEED_DIR:-"$BUILD/seeds"}
python3 "$ROOT/scripts/gen_fuzz_seeds.py" "$SEED_DIR"

mkdir -p "$BUILD/artifacts-client" "$BUILD/artifacts-server" "$BUILD/artifacts-codec" "$BUILD/artifacts-control" \
	"$BUILD/corpus-client" "$BUILD/corpus-server" "$BUILD/corpus-codec" "$BUILD/corpus-control"
cp -n "$SEED_DIR"/client/* "$BUILD/corpus-client/"
cp -n "$SEED_DIR"/server/* "$BUILD/corpus-server/"
cp -n "$SEED_DIR"/codec/* "$BUILD/corpus-codec/"
cp -n "$SEED_DIR"/control/* "$BUILD/corpus-control/"

set -- -max_total_time="$SECONDS" -max_len="$MAX_LEN" -dict="$DICT" -close_fd_mask=3
if [ "$JOBS" -gt 0 ]; then
	set -- "$@" -jobs="$JOBS"
fi
# shellcheck disable=SC2086
set -- "$@" $EXTRA

if [ "$TARGET" = "client" ] || [ "$TARGET" = "both" ] || [ "$TARGET" = "all" ]; then
	# shellcheck disable=SC2086
	"$BUILD/fuzz/fuzz-client" "$@" -artifact_prefix="$BUILD/artifacts-client/" "$BUILD/corpus-client"
fi

if [ "$TARGET" = "server" ] || [ "$TARGET" = "both" ] || [ "$TARGET" = "all" ]; then
	# shellcheck disable=SC2086
	"$BUILD/fuzz/fuzz-server" "$@" -artifact_prefix="$BUILD/artifacts-server/" "$BUILD/corpus-server"
fi

if [ "$TARGET" = "codec" ] || [ "$TARGET" = "all" ]; then
	# shellcheck disable=SC2086
	"$BUILD/fuzz/fuzz-codec" "$@" -artifact_prefix="$BUILD/artifacts-codec/" "$BUILD/corpus-codec"
fi

if [ "$TARGET" = "control" ] || [ "$TARGET" = "all" ]; then
	# shellcheck disable=SC2086
	"$BUILD/fuzz/fuzz-control" "$@" -artifact_prefix="$BUILD/artifacts-control/" "$BUILD/corpus-control"
fi
