#!/bin/sh
# Builds the app image and runs the tests inside it. Needs only Docker.
set -e
cd "$(dirname "$0")"
export MSYS_NO_PATHCONV=1
dir=$(pwd -W 2>/dev/null || pwd)
docker build -q -t wiibeam:dev . >/dev/null
printf 'FROM wiibeam:dev\nRUN apt-get update -qq && apt-get install -y -qq python3-pytest >/dev/null\n' | docker build -q -t wiibeam:test - >/dev/null
docker run --rm -v "$dir/tests:/tests:ro" -e PYTHONPATH=/opt/server:/tests wiibeam:test \
  python3 -m pytest -q -p no:cacheprovider /tests "$@"
