#!/bin/sh
# ask.sh -- live LLM telemetry bridge.
#
# Reads the engine telemetry snapshot (JSON written by Chocolate
# Doom with -openui-telemetry-out, default build/shots/telemetry.json)
# plus a user prompt, asks an OpenAI-compatible or Anthropic model
# for an OpenUI Lang program bound to the live $game_* state, and
# streams that program to stdout for piping into the game:
#
#   scripts/demo.sh auto   # produces build/shots/telemetry.json
#   scripts/ask.sh "I'm hurt and low on shells, get me to safety" \
#       | scripts/demo.sh live
#
# Environment (no hardcoded secrets; fail-fast when unset):
#   OPENAI_API_KEY     API key for an OpenAI-compatible endpoint
#   OPENAI_BASE_URL    base URL (default https://api.openai.com/v1)
#   ANTHROPIC_API_KEY  used when OPENAI_API_KEY is unset
#   OPENUI_MODEL       model override (provider defaults otherwise)
#   OPENUI_TELEMETRY   telemetry JSON path override
set -eu
cd "$(dirname "$0")/.."

if [ $# -eq 0 ]; then
    echo "usage: scripts/ask.sh <prompt...>" >&2
    echo "  env: OPENAI_API_KEY (or ANTHROPIC_API_KEY), optional" >&2
    echo "       OPENAI_BASE_URL, OPENUI_MODEL, OPENUI_TELEMETRY" >&2
    exit 2
fi
if [ -z "${OPENAI_API_KEY:-}" ] && [ -z "${ANTHROPIC_API_KEY:-}" ]; then
    echo "ask.sh: no API key set." >&2
    echo "  set OPENAI_API_KEY (optional OPENAI_BASE_URL / OPENUI_MODEL)" >&2
    echo "  or ANTHROPIC_API_KEY, then re-run:" >&2
    echo "  scripts/ask.sh \"<prompt>\"" >&2
    exit 1
fi

PROMPT="$*"
TELEMETRY="${OPENUI_TELEMETRY:-build/shots/telemetry.json}"
if [ -f "$TELEMETRY" ]; then
    TELEMETRY_JSON=$(cat "$TELEMETRY")
else
    echo "ask.sh: telemetry not found at $TELEMETRY - sending empty snapshot" >&2
    echo "  (run the game with -openui-telemetry-out $TELEMETRY first)" >&2
    TELEMETRY_JSON='{}'
fi
export PROMPT TELEMETRY_JSON

python3 - <<'PYEOF'
import json, os, sys, urllib.request

prompt = os.environ["PROMPT"]
telemetry = os.environ["TELEMETRY_JSON"]
try:
    telemetry = json.dumps(json.loads(telemetry))
except Exception:
    telemetry = "{}"

system = (
    "You write OpenUI Lang programs for a tactical visor inside a "
    "DOOM game. Output ONLY one OpenUI Lang program (no prose). "
    "Declare $state variables with defaults and a root component. "
    "Live engine state is available as $game_hp, $game_armor, "
    "$game_map, $game_weapon, $game_bullets, $game_shells, "
    "$game_cells, $game_rockets, $game_kills, $game_total_kills, "
    "$game_enemies, $game_has_shotgun, $game_has_chaingun, "
    "$game_nearest_key, $game_key_dist, $game_medkit_dist, "
    "$game_exit_dist, $game_enemy_dist, $game_tracked. "
    "Buttons may call @EquipWeapon(\"fist\"|\"pistol\"|\"shotgun\"|"
    "\"chaingun\"|\"rocket\"|\"plasma\"|\"bfg\"|\"chainsaw\"|\"ssg\"), "
    "@TrackTarget(\"exit\"|\"key\"|\"medkit\"|\"enemy\"|\"none\"), "
    "@ToggleAutomap(), or @CloseVisor(). Components: Stack, Card, "
    "Header, Text, Tag, Metric, Button, Separator, BarChart, "
    "Series, Table, Col, Form, FormControl, Input, Select, "
    "SelectItem. Keep the layout compact (288x152 visor). "
    "Current telemetry snapshot: " + telemetry
)
user = prompt

def post(url, headers, payload):
    req = urllib.request.Request(
        url, data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json", **headers},
        method="POST")
    return urllib.request.urlopen(req, timeout=120)

def stream_openai(url, key, model):
    resp = post(url.rstrip("/") + "/chat/completions",
                {"Authorization": "Bearer " + key},
                {"model": model, "stream": True, "messages": [
                    {"role": "system", "content": system},
                    {"role": "user", "content": user}]})
    for raw in resp:
        line = raw.decode("utf-8", "replace").strip()
        if not line.startswith("data:"):
            continue
        data = line[5:].strip()
        if data == "[DONE]":
            break
        try:
            chunk = json.loads(data)
            text = chunk["choices"][0]["delta"].get("content") or ""
        except Exception:
            continue
        sys.stdout.write(text)
        sys.stdout.flush()

def stream_anthropic(key, model):
    resp = post("https://api.anthropic.com/v1/messages",
                {"x-api-key": key,
                 "anthropic-version": "2023-06-01"},
                {"model": model, "max_tokens": 4096, "stream": True,
                 "system": system,
                 "messages": [{"role": "user", "content": user}]})
    for raw in resp:
        line = raw.decode("utf-8", "replace").strip()
        if not line.startswith("data:"):
            continue
        try:
            event = json.loads(line[5:].strip())
            if event.get("type") == "content_block_delta":
                text = event["delta"].get("text") or ""
                sys.stdout.write(text)
                sys.stdout.flush()
        except Exception:
            continue

openai_key = os.environ.get("OPENAI_API_KEY")
anthropic_key = os.environ.get("ANTHROPIC_API_KEY")
model = os.environ.get("OPENUI_MODEL")
try:
    if openai_key:
        base = os.environ.get("OPENAI_BASE_URL",
                              "https://api.openai.com/v1")
        stream_openai(base, openai_key, model or "gpt-4o-mini")
    else:
        stream_anthropic(anthropic_key,
                         model or "claude-3-5-sonnet-20241022")
except urllib.error.HTTPError as e:
    body = e.read().decode("utf-8", "replace")
    sys.stderr.write("ask.sh: API error %s: %s\n" % (e.code, body[:500]))
    sys.exit(1)
except Exception as e:
    sys.stderr.write("ask.sh: request failed: %s\n" % e)
    sys.exit(1)
PYEOF
