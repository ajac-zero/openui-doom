#!/bin/sh
# One-command demo. Usage:
#   scripts/demo.sh            interactive window (tactical replay; press `~`)
#   scripts/demo.sh tactical   same as the default
#   scripts/demo.sh tokyo      interactive window (Tokyo replay demo)
#   scripts/demo.sh live       live stdin: cat demo/tactical.openui | this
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
        exec "$BIN" $COMMON -openui-stdin
        ;;
    auto)
        HOME=build/home SDL_VIDEODRIVER=dummy "$BIN" $COMMON -warp 1 1 \
            -openui demo/tactical.openui -openui-auto \
            -openui-shot build/shots \
            -openui-telemetry-out build/shots/telemetry.json
        echo "frames: build/shots/*.ppm"
        ;;
    tokyo)
        exec "$BIN" $COMMON -openui demo/tokyo.openui
        ;;
    *)
        exec "$BIN" $COMMON -openui demo/tactical.openui
        ;;
esac
