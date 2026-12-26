#!/bin/sh
# Runs the app on this PC with made-up games and a script of button presses and touches. The converter is the real one;
# only installing is pretended. Pictures go to build/preview. Needs only Docker.
#   preview/run.sh [script ...]
set -e
cd "$(dirname "$0")/.."
export MSYS_NO_PATHCONV=1
dir=$(pwd -W 2>/dev/null || pwd)
docker build -q -t wiibeam-tests - < tests/Dockerfile >/dev/null
docker build -q -t wiibeam-preview - < preview/Dockerfile >/dev/null
mkdir -p build/preview
docker run --rm --init -e SANITIZE -e PREVIEW_USB_MISSING -e PREVIEW_INSTALL_BLOCKED --security-opt seccomp=unconfined --tmpfs /tmp:exec,size=2g -v "$dir:/src:ro" -v "$dir/build/preview:/out" wiibeam-preview \
  sh /src/preview/inside.sh "${@:-tour.txt}"
