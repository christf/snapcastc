#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=${BUILD_DIR:-"$ROOT/build-static-analysis"}

cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DWITH_STRICT_WARNINGS=ON
cmake --build "$BUILD_DIR" -j"$(nproc)"

"$BUILD_DIR/src/snapcast-test-srv" >/dev/null
"$BUILD_DIR/src/snapcast-test-client" >/dev/null

if command -v clang-tidy >/dev/null 2>&1; then
	clang-tidy -p "$BUILD_DIR" --checks='-*,clang-analyzer-*,-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,-clang-analyzer-unix.Malloc,bugprone-sizeof-expression,bugprone-infinite-loop,bugprone-suspicious-semicolon,bugprone-suspicious-string-compare,bugprone-multi-level-implicit-pointer-conversion,bugprone-implicit-widening-of-multiplication-result,bugprone-integer-division,cert-err34-c,security.insecureAPI.gets,security.insecureAPI.strcpy,security.insecureAPI.mkstemp,security.insecureAPI.mktemp' --quiet "$ROOT"/src/*.c "$ROOT"/fuzz/*.c >"$BUILD_DIR/clang-tidy.log" 2>/dev/null
	if grep -Eq '(warning|error):' "$BUILD_DIR/clang-tidy.log"; then
		cat "$BUILD_DIR/clang-tidy.log"
		exit 1
	fi
fi

if command -v cppcheck >/dev/null 2>&1; then
	cppcheck --enable=warning,performance,portability --error-exitcode=1 --inline-suppr \
		--suppress=missingIncludeSystem --suppress=nullPointerRedundantCheck --suppress=normalCheckLevelMaxBranches \
		-DGIT_BRANCH="\"x\"" -DGIT_COMMIT_HASH="\"x\"" -I "$ROOT/src" \
		"$ROOT/src" "$ROOT/fuzz"
fi

SCAN_BUILD=""
if command -v scan-build >/dev/null 2>&1; then
	SCAN_BUILD=scan-build
else
	for candidate in /usr/lib/llvm-*/bin/scan-build; do
		if [ -x "$candidate" ]; then
			SCAN_BUILD=$candidate
			break
		fi
	done
fi

if [ -n "$SCAN_BUILD" ]; then
	"$SCAN_BUILD" cmake --build "$BUILD_DIR" -j"$(nproc)" >"$BUILD_DIR/scan-build.log" 2>&1
	if ! grep -q 'scan-build: No bugs found' "$BUILD_DIR/scan-build.log"; then
		cat "$BUILD_DIR/scan-build.log"
		exit 1
	fi
fi
