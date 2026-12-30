#!/bin/sh
set -eu

# Local fuzz runner: builds and runs the libFuzzer harnesses, and on a new
# crash minimizes the artifact, records it in a ledger and pipes an alert
# JSON to NOTIFY_CMD (stdin) when set. Delivery is pluggable, e.g.:
#   NOTIFY_CMD='sendxmpp -s server.tld bot@server.tld'
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${BUILD:-/tmp/snapcastc-fuzz-build}
SECONDS=${FUZZ_SECONDS:-300}
TARGETS=${FUZZ_TARGETS:-client server codec control}
LEDGER=${FUZZ_LEDGER:-$HOME/.local/state/snapcastc-fuzz/ledger.jsonl}
MINIMIZE_SECONDS=${FUZZ_MINIMIZE_SECONDS:-120}
NOTIFY_CMD=${NOTIFY_CMD:-}
MAX_INLINE=${FUZZ_MAX_INLINE:-65536}

mkdir -p "$(dirname "$LEDGER")"

for t in $TARGETS; do
	FUZZ_SECONDS="$SECONDS" BUILD="$BUILD" "$ROOT/scripts/fuzz.sh" "$t" || true

	for crash in "$BUILD/artifacts-$t"/crash-*; do
		[ -e "$crash" ] || continue
		hash=$(sha256sum "$crash" | cut -d" " -f1)
		if [ -f "$LEDGER" ] && grep -q "$hash" "$LEDGER"; then
			echo "known crash $hash ($t), skipping"
			continue
		fi

		mkdir -p "$BUILD/minimized-$t"
		"$BUILD/fuzz/fuzz-$t" -minimize_crash=1 -max_total_time="$MINIMIZE_SECONDS" \
			-artifact_prefix="$BUILD/minimized-$t/" "$crash" >/dev/null 2>&1 || true
		min=$(ls -t "$BUILD/minimized-$t"/minimized-* 2>/dev/null | head -1)
		if [ -n "$min" ]; then
			final=$min
			minimized=true
		else
			final=$crash
			minimized=false
		fi

		size=$(wc -c <"$final" | tr -d " ")
		if [ "$size" -le "$MAX_INLINE" ]; then
			b64=$(base64 -w0 "$final")
		else
			b64=""
		fi
		ts=$(date -u +%FT%TZ)
		alert=$(printf '{"ts":"%s","target":"%s","sha256":"%s","minimized":%s,"bytes":%s,"artifact":"%s","artifact_base64":"%s","repro":"%s/fuzz/fuzz-%s %s"}' \
			"$ts" "$t" "$hash" "$minimized" "$size" "$final" "$b64" "$BUILD" "$t" "$final")

		printf '%s\n' "$alert" >>"$LEDGER"
		echo "NEW CRASH fuzz-$t: $hash (minimized=$minimized, $size bytes) -> $LEDGER"
		if [ -n "$NOTIFY_CMD" ]; then
			# shellcheck disable=SC2086
			printf '%s\n' "$alert" | $NOTIFY_CMD
		fi
	done
done