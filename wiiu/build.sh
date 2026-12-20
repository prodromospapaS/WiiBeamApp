#!/bin/sh
# Builds build/wiibeam.wuhb. Needs only Docker.
set -e
cd "$(dirname "$0")"
export MSYS_NO_PATHCONV=1
dir=$(pwd -W 2>/dev/null || pwd)
docker build -q -t wiibeam-wiiu-builder . >/dev/null
docker run --rm -v "$dir:/project" wiibeam-wiiu-builder make "$@"
