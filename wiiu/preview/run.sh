#!/bin/sh
# Runs the Wii U interface on this PC with a script of button presses and touches, against the real server
# with made-up games. Pictures go to wiiu/build/preview. Needs only Docker.
#   preview/run.sh ["scripts"] [game IDs] [covers]    ("covers" downloads real covers)
set -e
cd "$(dirname "$0")/../.."
export MSYS_NO_PATHCONV=1
dir=$(pwd -W 2>/dev/null || pwd)
docker build -q -t wiibeam:dev wiibeam >/dev/null
docker build -q -t wiibeam:preview - < wiiu/preview/Dockerfile >/dev/null
mkdir -p wiiu/build/preview
docker run --rm -v "$dir:/src:ro" -v "$dir/wiiu/build/preview:/out" wiibeam:preview \
  sh /src/wiiu/preview/inside.sh "${1:-tour.txt touch.txt quit.txt}" "${2:-RSPE01,RMCP01,RSBE01,SMNE01,RZDE01,SOUE01,RMGE01,SB4E01}" "$3"
