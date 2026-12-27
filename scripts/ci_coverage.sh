#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${BUILD:-/tmp/snapcastc-coverage-build}
SECONDS_PER_TARGET=${COVERAGE_SECONDS:-60}
DICT=${FUZZ_DICT:-"$ROOT/fuzz/intercom.dict"}

LLVM_BIN=""
for candidate in /usr/lib/llvm-*/bin; do
	if [ -x "$candidate/llvm-profdata" ] && [ -x "$candidate/llvm-cov" ]; then
		LLVM_BIN=$candidate
		break
	fi
done
if [ -z "$LLVM_BIN" ]; then
	LLVM_BIN=$(dirname "$(command -v llvm-profdata)")
fi

cmake -S "$ROOT" -B "$BUILD" -DWITH_FUZZING=ON -DWITH_COVERAGE=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "$BUILD" --target fuzz-client fuzz-server fuzz-codec -j"$(nproc)"

mkdir -p "$BUILD/profiles" "$BUILD/artifacts-client" "$BUILD/artifacts-server" "$BUILD/artifacts-codec" \
	"$BUILD/coverage-corpus-client" "$BUILD/coverage-corpus-server" "$BUILD/coverage-corpus-codec"
SEED_DIR=${FUZZ_SEED_DIR:-"$BUILD/seeds"}
python3 "$ROOT/scripts/gen_fuzz_seeds.py" "$SEED_DIR"
cp -n "$SEED_DIR"/client/* "$BUILD/coverage-corpus-client/"
cp -n "$SEED_DIR"/server/* "$BUILD/coverage-corpus-server/"
cp -n "$SEED_DIR"/codec/* "$BUILD/coverage-corpus-codec/"

for target in client server codec; do
	LLVM_PROFILE_FILE="$BUILD/profiles/${target}-%p.profraw" \
		"$BUILD/fuzz/fuzz-${target}" -max_total_time="$SECONDS_PER_TARGET" -max_len=8192 -dict="$DICT" \
		-close_fd_mask=3 -artifact_prefix="$BUILD/artifacts-${target}/" "$BUILD/coverage-corpus-${target}" \
		>"$BUILD/${target}-fuzz.log" 2>&1
	"$LLVM_BIN/llvm-profdata" merge -sparse "$BUILD"/profiles/${target}-*.profraw -o "$BUILD/${target}.profdata"
	"$LLVM_BIN/llvm-cov" report "$BUILD/fuzz/fuzz-${target}" \
		-instr-profile="$BUILD/${target}.profdata" \
		-ignore-filename-regex='/usr/|/fuzz/' | tee "$BUILD/${target}-coverage.txt"
done
