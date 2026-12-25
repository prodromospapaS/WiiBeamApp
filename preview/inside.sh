# Runs inside the preview container, started by run.sh.
set -e
export PREVIEW_BASE=/tmp/base PREVIEW_OUT=/out PREVIEW_FONT=/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc
export SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=1
mkdir -p /vol/content "/tmp/run/fs:/vol/external01"
cp /src/content/* /vol/content/
cd /tmp/run
python3 -B /src/preview/games.py "/tmp/run/fs:/vol/external01/wiibeam/games" &
g++ -std=c++20 -O1 -g -fsanitize=${SANITIZE:-address,undefined} -Wall -Wextra -Wno-missing-field-initializers -I/src/preview \
  $(ls /src/source/*.cpp | grep -v console.cpp) /src/preview/*.cpp \
  $(pkg-config --cflags --libs sdl2 SDL2_ttf SDL2_image libcurl) -lmbedcrypto -lzstd -lz -pthread -o app
wait
case "$*" in *downloads*) # these use a pretend Archive.org and Nintendo server
  python3 -B /src/preview/fakenet.py "/tmp/run/fs:/vol/external01/wiibeam/games/Sports.rvz" &
  until [ -e /tmp/fakenet/ready ]; do sleep 0.2; done
  printf 'first_run_done=1\ntarget=1\n' > "/tmp/run/fs:/vol/external01/wiibeam/wiiu.txt" ;;
esac
launch=""; [ "$SANITIZE" = thread ] && launch="setarch -R" # the race detector needs fixed addresses
for script in $*; do # one after another, so later ones start with the settings the first one saved
  PREVIEW_SCRIPT=/src/preview/$script ASAN_OPTIONS=detect_leaks=0 timeout 100 $launch ./app || { echo "$script failed: $?"; exit 1; }
  echo "$script passed"
done
find "/tmp/run/fs:" -type f | grep -v /games/ | grep -v /covers/ | sort
cat "/tmp/run/fs:/vol/external01/wiibeam/wiiu.txt"
echo "--- queue.txt"
cat "/tmp/run/fs:/vol/external01/wiibeam/queue.txt" 2>/dev/null || echo "(none)"
echo "--- exit.log"
cat "/tmp/run/fs:/vol/external01/wiibeam/exit.log" 2>/dev/null || echo "(none)"
