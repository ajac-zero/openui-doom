#!/bin/sh
# One-command demo. Usage:
#   scripts/demo.sh            IRIS HUD: warp straight into E1M1, non-blocking
#                              corner cards (F = primary action, ` dismiss/summon)
#   scripts/demo.sh tactical   same as the default
#   scripts/demo.sh tokyo      modal visor (Tokyo replay demo, blocking menu)
#   scripts/demo.sh live       live stdin into the IRIS corner HUD:
#                              cat demo/tactical.openui | scripts/demo.sh live
#   scripts/demo.sh voice      hands-free local Whisper companion:
#                              uv run scripts/iris_voice.py | doom -openui-stdin
#                              (say "Iris, track medkit" etc.; needs mic)
#   scripts/demo.sh auto       headless evidence run -> build/shots/*.ppm
set -eu
cd "$(dirname "$0")/.."
sh scripts/build.sh >/dev/null

BIN=build/choco-openui/src/chocolate-doom
WAD=build/wads/freedoom-0.9/freedoom1.wad
COMMON="-iwad $WAD -window -nomusic -nosound -config build/home/choco.cfg"
mkdir -p build/home build/shots
# Headless runs set XSCREENSAVER_WINDOW=1 (below): Chocolate Doom
# skips its ENDOOM keypress wait in screensaver mode, so I_Quit
# actually exits under SDL_VIDEODRIVER=dummy instead of hanging.

case "${1:-hud}" in
    voice)
        # Iris speaks OpenUI Lang (+ immediate @Action lines) straight
        # into the mini-HUD. uv/PEP 723 keeps faster-whisper +
        # sounddevice + numpy out of the system Python (M1-ready).
        # The companion runs through a FIFO in the background and is
        # killed by the trap when Doom exits -- no orphaned mic
        # listener survives closing the game (iris_voice.py also
        # exits cleanly on BrokenPipeError; the kill covers the case
        # where it is blocked waiting for speech, not writing).
        mkdir -p build/shots
        rm -f build/shots/voice.fifo
        mkfifo build/shots/voice.fifo
        uv run scripts/iris_voice.py \
            --telemetry build/shots/telemetry.json \
            > build/shots/voice.fifo 2>build/shots/voice.log &
        VOICE_PID=$!
        trap 'kill $VOICE_PID 2>/dev/null || true; wait $VOICE_PID 2>/dev/null || true; rm -f build/shots/voice.fifo' EXIT INT TERM
        "$BIN" $COMMON -warp 1 1 -openui-stdin -openui-hud \
            -openui-events-out build/shots/events.ndjson \
            -openui-telemetry-out build/shots/telemetry.json \
            < build/shots/voice.fifo
        kill $VOICE_PID 2>/dev/null || true
        wait $VOICE_PID 2>/dev/null || true
        rm -f build/shots/voice.fifo
        trap - EXIT INT TERM
        ;;
    live)
        exec "$BIN" $COMMON -warp 1 1 -openui-stdin -openui-hud \
            -openui-events-out build/shots/events.ndjson \
            -openui-telemetry-out build/shots/telemetry.json
        ;;
    auto)
        HOME=build/home XSCREENSAVER_WINDOW=1 SDL_VIDEODRIVER=dummy "$BIN" $COMMON -warp 1 1 \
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
