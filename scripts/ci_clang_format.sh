#!/usr/bin/env sh
set -eu

base_ref="${1:-${GITHUB_BASE_REF:-}}"
if [ -n "$base_ref" ]; then
	git fetch --no-tags --depth=1 origin "$base_ref"
	range="origin/$base_ref...HEAD"
else
	range="HEAD^...HEAD"
fi

files=$(git diff --name-only --diff-filter=ACMR "$range" -- 'src/*.c' 'src/*.h' 'fuzz/*.c' 'fuzz/*.h')
if [ -z "$files" ]; then
	echo "clang-format: no changed C source files"
	exit 0
fi

echo "clang-format: checking:"
echo "$files"
echo "$files" | xargs clang-format --dry-run --Werror
