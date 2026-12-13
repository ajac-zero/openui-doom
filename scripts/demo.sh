#!/bin/sh
# One-command demo. Usage:
#   scripts/demo.sh            interactive window (replay; press `~`)
#   scripts/demo.sh live       live stdin: cat demo/tokyo.openui | this
#   scripts/demo.sh auto       headless evidence run -> build/shots/*.ppm
set -eu
cd "$(dirname "$0")/.."
sh scripts/build.sh >/dev/null

BIN=build/choco-openui/src/chocolate-doom
WAD=build/wads/freedoom-0.9/freedoom1.wad
COMMON="-iwad $WAD -window -nomusic -nosound -config build/home/choco.cfg"
mkdir -p build/home build/shots

case "${1:-replay}" in
    live)
        exec "$BIN" $COMMON -openui-live
        ;;
    auto)
        HOME=build/home SDL_VIDEODRIVER=dummy "$BIN" $COMMON \
            -openui demo/tokyo.openui -openui-auto \
            -openui-shot build/shots
        echo "frames: build/shots/*.ppm"
        ;;
    *)
        exec "$BIN" $COMMON -openui demo/tokyo.openui
        ;;
esac
