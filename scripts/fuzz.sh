#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${BUILD:-/tmp/snapcastc-fuzz-build}
SECONDS=${FUZZ_SECONDS:-60}
TARGET=${1:-both}

cmake -S "$ROOT" -B "$BUILD" -DWITH_FUZZING=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build "$BUILD" --target fuzz-client fuzz-server -j"$(nproc)"

SEED_DIR=${FUZZ_SEED_DIR:-"$BUILD/seeds"}
python3 "$ROOT/scripts/gen_fuzz_seeds.py" "$SEED_DIR"

mkdir -p "$BUILD/artifacts-client" "$BUILD/artifacts-server"

if [ "$TARGET" = "client" ] || [ "$TARGET" = "both" ]; then
	"$BUILD/fuzz/fuzz-client" -max_total_time="$SECONDS" \
		-artifact_prefix="$BUILD/artifacts-client/" \
		"$SEED_DIR/client" "$BUILD/artifacts-client"
fi

if [ "$TARGET" = "server" ] || [ "$TARGET" = "both" ]; then
	"$BUILD/fuzz/fuzz-server" -max_total_time="$SECONDS" \
		-artifact_prefix="$BUILD/artifacts-server/" \
		"$SEED_DIR/server" "$BUILD/artifacts-server"
fi
