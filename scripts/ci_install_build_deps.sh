#!/bin/sh
set -eu

# Build-Depends are derived from debian/control so the CI jobs and the build
# image never disagree about dependencies
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

apt-get update
# shellcheck disable=SC2046
apt-get install -y $(perl -ne 'next if /^#/; $p=(s/^Build-Depends:\s*/ / or (/^ / and $p)); s/,|\n|\([^\)]+\)//mg; print if $p' < "$ROOT/debian/control")