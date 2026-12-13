#!/bin/sh
# One-command demo. Usage:
#   scripts/demo.sh            IRIS HUD: warp straight into E1M1, non-blocking
#                              corner cards (F = primary action, ` dismiss/summon)
#   scripts/demo.sh tactical   same as the default
#   scripts/demo.sh tokyo      modal visor (Tokyo replay demo, blocking menu)
#   scripts/demo.sh live       live stdin into the IRIS corner HUD:
#                              cat demo/tactical.openui | scripts/demo.sh live
#   scripts/demo.sh auto       headless evidence run -> build/shots/*.ppm
set -eu
cd "$(dirname "$0")/.."
sh scripts/build.sh >/dev/null

BIN=build/choco-openui/src/chocolate-doom
WAD=build/wads/freedoom-0.9/freedoom1.wad
COMMON="-iwad $WAD -window -nomusic -nosound -config build/home/choco.cfg"
mkdir -p build/home build/shots

case "${1:-hud}" in
    live)
        exec "$BIN" $COMMON -warp 1 1 -openui-stdin -openui-hud \
            -openui-events-out build/shots/events.ndjson \
            -openui-telemetry-out build/shots/telemetry.json
        ;;
    auto)
        HOME=build/home SDL_VIDEODRIVER=dummy "$BIN" $COMMON -warp 1 1 \
            -openui-hud -openui-auto \
            -openui-shot build/shots \
            -openui-events-out build/shots/events.ndjson \
            -openui-telemetry-out build/shots/telemetry.json
        echo "frames: build/shots/*.ppm"
        ;;
    tokyo)
        exec "$BIN" $COMMON -openui demo/tokyo.openui -openui-modal
        ;;
    *)
        exec "$BIN" $COMMON -warp 1 1 -openui-hud \
            -openui-events-out build/shots/events.ndjson \
            -openui-telemetry-out build/shots/telemetry.json
        ;;
esac
