#!/bin/sh
# Tests the converter on this PC with made-up discs. Needs only Docker.
set -e
cd "$(dirname "$0")/.."
export MSYS_NO_PATHCONV=1
dir=$(pwd -W 2>/dev/null || pwd)
docker build -q -t wiibeam-tests - < tests/Dockerfile >/dev/null
for part in formats checkers; do
  memory=""
  [ $part = checkers ] && memory="--tmpfs /tmp:exec,size=3g" # much faster than the disk
  docker run --rm --init $memory --security-opt seccomp=unconfined -v "$dir:/src:ro" wiibeam-tests python3 -B /src/tests/test.py $part &
  jobs="$jobs $!"
done
result=0
for job in $jobs; do wait $job || result=1; done
[ $result = 0 ] && echo "all tests passed"
exit $result
