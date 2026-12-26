#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${BUILD:-/tmp/snapcastc-scale-build}
DURATION=${FUZZ_SCALE_SECONDS:-600}
JOBS=${FUZZ_JOBS:-4}
DICT=${FUZZ_DICT:-"$ROOT/fuzz/intercom.dict"}
MAX_LEN=${FUZZ_MAX_LEN:-8192}
EXTRA=${FUZZ_EXTRA:-}
CMAKE_EXTRA=${FUZZ_CMAKE_EXTRA:-}

if [ "${FUZZ_MSAN:-0}" = "1" ]; then
	CMAKE_EXTRA="$CMAKE_EXTRA -DWITH_MSAN=ON"
fi

cmake -S "$ROOT" -B "$BUILD" -DWITH_FUZZING=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo $CMAKE_EXTRA
cmake --build "$BUILD" --target fuzz-client fuzz-server fuzz-codec -j"$(nproc)"

SEED_DIR=${FUZZ_SEED_DIR:-"$BUILD/seeds"}
python3 "$ROOT/scripts/gen_fuzz_seeds.py" "$SEED_DIR"

for target in client server codec; do
	corpus="$BUILD/scale-corpus-$target"
	artifacts="$BUILD/scale-artifacts-$target"
	seeds="$SEED_DIR/$target"
	mkdir -p "$corpus" "$artifacts"
	cp -n "$seeds"/* "$corpus/"
	# shellcheck disable=SC2086
	"$BUILD/fuzz/fuzz-$target" -max_total_time="$DURATION" -jobs="$JOBS" -max_len="$MAX_LEN" \
		-dict="$DICT" -close_fd_mask=3 -artifact_prefix="$artifacts/" $EXTRA "$corpus" \
		>"$BUILD/scale-$target.log" 2>&1 || {
		tail -40 "$BUILD/scale-$target.log"
		exit 1
	}
	tail -2 "$BUILD/scale-$target.log"

	if [ "${FUZZ_SCALE_MINIMIZE:-0}" = "1" ]; then
		min="$BUILD/scale-minimized-$target"
		mkdir -p "$min"
		"$BUILD/fuzz/fuzz-$target" -merge=1 "$min" "$corpus" "$seeds" \
			>"$BUILD/scale-min-$target.log" 2>&1
		cp -n "$min"/* "$corpus/"
	fi
done
