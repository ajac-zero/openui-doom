#!/bin/sh
# Milestone 5: reproducible <=55 s showcase video (build/openui-doom-demo.mp4).
#
# Pipeline (native software framebuffer only, no webviews/overlays):
#   1. Build chocolate-doom with the OpenUI hooks (scripts/build.sh).
#   2. Real Whisper check: macOS `say` -> 16 kHz WAV -> local
#      faster-whisper (uv run scripts/iris_voice.py --wav) confirms
#      live voice-to-OpenUI-Lang generation for
#      "Iris, where is the nearest medkit?".
#   3. Headless captures (SDL_VIDEODRIVER=dummy):
#      - 42 s E1M1 gameplay drive (-openui-showcase, 1470 tics):
#        radar cruise, voice MEDKIT card + compass, FLANK alert + F
#        track, voice THREAT card, radar off for a clean finish.
#      - 10 s modal Tokyo demo (-openui-modal): Tabs/Cards/BarChart/
#        Buttons rendered natively on the 256-color framebuffer.
#      Both use -openui-record-rgb (320x200 RGB24 per presented frame).
#   4. ffmpeg: nearest-neighbour 4x upscale to 1280x800, 35 fps,
#      H.264 yuv420p +faststart, subtle burn-in act captions, and
#      synthesized `say` voice-prompt audio cues (acts 2 and 4) over
#      a silent bed. Total 42 s + 10 s = 52 s (<= 55 s).
#   5. Temporary .rgb streams are deleted after encoding.
set -eu
cd "$(dirname "$0")/.."

sh scripts/build.sh

BIN=build/choco-openui/src/chocolate-doom
WAD=build/wads/freedoom-0.9/freedoom1.wad
COMMON="-iwad $WAD -window -nomusic -nosound -config build/home/choco.cfg"
mkdir -p build/home build/shots build/video
# Captures set XSCREENSAVER_WINDOW=1: Chocolate Doom skips its
# ENDOOM keypress wait in screensaver mode, so headless I_Quit
# exits cleanly under SDL_VIDEODRIVER=dummy (see scripts/demo.sh).

GAME_RGB=build/video/showcase.rgb
TOKYO_RGB=build/video/tokyo.rgb
OUT=build/openui-doom-demo.mp4
rm -f "$GAME_RGB" "$TOKYO_RGB" "$OUT"

# --- 1. real Whisper WAV check -------------------------------------------
echo "== voice check: whisper WAV -> OpenUI Lang =="
if command -v say >/dev/null 2>&1 && command -v ffmpeg >/dev/null 2>&1; then
    say -o build/video/prompt-medkit.aiff "Iris, where is the nearest medkit?"
    ffmpeg -y -v error -i build/video/prompt-medkit.aiff \
        -ar 16000 -ac 1 build/video/prompt-medkit.wav
    # --local: fast offline generator; the heavy part under test is
    # real local Whisper transcription of the spoken prompt.
    if uv run scripts/iris_voice.py --wav build/video/prompt-medkit.wav \
           --local --telemetry build/shots/telemetry.json \
           > build/video/whisper-card.openui 2> build/video/whisper.log; then
        if grep -q "MEDKIT" build/video/whisper-card.openui; then
            echo "whisper check OK: $(grep -o 'MEDKIT[^\"]*' build/video/whisper-card.openui | head -1)"
        else
            echo "whisper check WARN: transcript produced no MEDKIT card (see build/video/whisper.log)" >&2
        fi
    else
        echo "whisper check WARN: uv run failed (see build/video/whisper.log); continuing" >&2
    fi
else
    echo "whisper check WARN: say/ffmpeg unavailable; skipping live check" >&2
fi
rm -f build/video/prompt-medkit.aiff

# --- 2. headless RGB captures ---------------------------------------------
echo "== capture: 42 s E1M1 showcase drive =="
HOME=build/home XSCREENSAVER_WINDOW=1 SDL_VIDEODRIVER=dummy "$BIN" $COMMON -warp 1 1 \
    -openui-hud -openui-showcase \
    -openui-record-rgb "$GAME_RGB" \
    -openui-events-out build/shots/events.ndjson \
    -openui-telemetry-out build/shots/telemetry.json
echo "showcase frames: $(( $(stat -f%z "$GAME_RGB" 2>/dev/null || stat -c%s "$GAME_RGB") / 192000 ))"

echo "== capture: 10 s Tokyo modal demo =="
HOME=build/home XSCREENSAVER_WINDOW=1 SDL_VIDEODRIVER=dummy "$BIN" $COMMON \
    -openui demo/tokyo.openui -openui-modal \
    -openui-record-rgb "$TOKYO_RGB" \
    -openui-quit-after 10
echo "tokyo frames: $(( $(stat -f%z "$TOKYO_RGB" 2>/dev/null || stat -c%s "$TOKYO_RGB") / 192000 ))"

# --- 3. voice-prompt audio cues (acts 2 and 4) -----------------------------
echo "== audio cues: synthesized voice prompts =="
make_cue() {
    # $1 = output wav, $2 = spoken text
    if command -v say >/dev/null 2>&1; then
        say -o build/video/cue.tmp.aiff "$2"
        ffmpeg -y -v error -i build/video/cue.tmp.aiff -ar 44100 -ac 1 "$1"
        rm -f build/video/cue.tmp.aiff
    else
        echo "WARN: say unavailable, silent cue for: $2" >&2
        ffmpeg -y -v error -f lavfi -i anullsrc=r=44100:cl=mono \
            -t 2 "$1"
    fi
}
make_cue build/video/cue-medkit.wav "Iris, where is the nearest medkit?"
make_cue build/video/cue-threat.wav "Iris, what is the threat status?"

# --- 4. encode: 4x nearest-neighbour, captions, cues, <=55 s ---------------
echo "== encode: $OUT (42 s gameplay + 10 s Tokyo modal = 52 s) =="
# Burn-in act captions as transparent PNG overlays (Homebrew ffmpeg
# here has no libfreetype/drawtext). Pillow comes via uv on demand.
CAPOK=1
uv run --with pillow python3 - build/video <<'PYEOF' || CAPOK=0
import os, sys
from PIL import Image, ImageDraw, ImageFont
out = sys.argv[1]
texts = [
    "ACT 1 - IRIS HUD + LIVE THREAT RADAR",
    "ACT 2 - VOICE: IRIS, WHERE IS THE NEAREST MEDKIT?",
    "ACT 3 - FLANK ALERT - F TO TRACK",
    "ACT 4 - THREAT STATUS - RADAR OFF, CLEAN VIEW",
    "OPENUI 1.0 TOKYO DEMO - NATIVE MODAL RENDERER",
]
font = None
for path in ("/System/Library/Fonts/Supplemental/Arial.ttf",
             "/System/Library/Fonts/Helvetica.ttc"):
    if os.path.exists(path):
        font = ImageFont.truetype(path, 27)
        break
if font is None:
    font = ImageFont.load_default()
for i, text in enumerate(texts, 1):
    img = Image.new("RGBA", (1280, 800), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    bbox = d.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    x = (1280 - tw) // 2
    y = 16
    d.rectangle([x - 16, y - 6, x + tw + 16, y + th + 10],
                fill=(0, 0, 0, 110))
    d.text((x, y), text, font=font, fill=(255, 255, 255, 240))
    img.save(os.path.join(out, "cap%d.png" % i))
print("captions rendered")
PYEOF
if [ "$CAPOK" = 1 ]; then
    PNGIN="-loop 1 -t 52 -i build/video/cap1.png -loop 1 -t 52 -i build/video/cap2.png -loop 1 -t 52 -i build/video/cap3.png -loop 1 -t 52 -i build/video/cap4.png -loop 1 -t 52 -i build/video/cap5.png"
    VCHAIN="[v0][v1]concat=n=2:v=1:a=0[cc];[cc][2:v]overlay=0:0:enable='between(t,0,10)'[c1];[c1][3:v]overlay=0:0:enable='between(t,10,20)'[c2];[c2][4:v]overlay=0:0:enable='between(t,20,30)'[c3];[c3][5:v]overlay=0:0:enable='between(t,30,42)'[c4];[c4][6:v]overlay=0:0:enable='between(t,42,52)'[vout]"
    A1=7; A2=8; A3=9
else
    echo "WARN: caption render failed; encoding without captions" >&2
    PNGIN=""
    VCHAIN="[v0][v1]concat=n=2:v=1:a=0[vout]"
    A1=2; A2=3; A3=4
fi

# shellcheck disable=SC2086  # PNGIN is a controlled input flag list
ffmpeg -y -v error \
    -f rawvideo -pix_fmt rgb24 -s 320x200 -r 35 -i "$GAME_RGB" \
    -f rawvideo -pix_fmt rgb24 -s 320x200 -r 35 -i "$TOKYO_RGB" \
    $PNGIN \
    -i build/video/cue-medkit.wav \
    -i build/video/cue-threat.wav \
    -f lavfi -i anullsrc=r=44100:cl=mono \
    -filter_complex "\
[0:v]trim=end_frame=1470,setpts=PTS-STARTPTS,scale=1280:800:flags=neighbor[v0];\
[1:v]trim=end_frame=350,setpts=PTS-STARTPTS,scale=1280:800:flags=neighbor[v1];\
$VCHAIN;\
[$A1:a]aresample=44100,atrim=0:8,adelay=10000|10000[c1];\
[$A2:a]aresample=44100,atrim=0:8,adelay=30000|30000[c2];\
[$A3:a]atrim=0:52[silent];\
[silent][c1][c2]amix=inputs=3:duration=first:normalize=0[aout]" \
    -map "[vout]" -map "[aout]" \
    -c:v libx264 -pix_fmt yuv420p -r 35 \
    -c:a aac -b:a 96k -movflags +faststart -t 52 \
    "$OUT"
rm -f build/video/cap1.png build/video/cap2.png build/video/cap3.png \
      build/video/cap4.png build/video/cap5.png

# --- 5. cleanup + report ----------------------------------------------------
rm -f "$GAME_RGB" "$TOKYO_RGB"
echo "cleaned temporary .rgb streams"
if command -v ffprobe >/dev/null 2>&1; then
    ffprobe -v error -show_entries format=duration \
        -show_entries stream=codec_name,width,height,r_frame_rate \
        -of default=noprint_wrappers=1 "$OUT"
fi
echo "done: $OUT"
