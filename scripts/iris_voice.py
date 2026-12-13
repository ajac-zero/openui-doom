#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "faster-whisper",
#     "sounddevice",
#     "numpy",
# ]
# ///
"""Iris -- hands-free LOCAL voice companion for OpenDOOM (Milestone 4).

Talks to the game over stdout using the -openui-stdin protocol:
each reply is a compact OpenUI Lang card, a blank line, and an
optional immediate action line such as @TrackTarget("medkit").
Chocolate Doom executes bare action lines at once (see pump_live
in openui/ouil_doom.c), so "Iris, track medkit" shows the card AND
starts tracking without pressing F.

Modes:
  uv run scripts/iris_voice.py                 live mic (16 kHz,
                                               energy VAD, local
                                               faster-whisper)
  uv run scripts/iris_voice.py --wav FILE.wav  transcribe a WAV file
  uv run scripts/iris_voice.py --text "Iris, where is the medkit?"
                                               deterministic testing
  --no-wake   always listen (skip the "Iris" wake word)
  --local     never call an LLM (fast offline generator only)
  --telemetry PATH (default build/shots/telemetry.json)

Wake word: utterances must start with "iris" (fuzzy tiny.en
variants eyris / arris / "i risk" / "high risk" also match).
With OPENUI_LLM_API_KEY (or OPENAI_API_KEY) set, replies come from
an OpenAI-compatible chat model fed telemetry.json; otherwise a
fast local intent generator answers in <10 ms, fully offline.
All diagnostics go to stderr; stdout is pure game protocol.
"""
import argparse
import json
import os
import re
import sys
import urllib.request

# Compact startup pulse emitted to the game the moment the mic is
# hot: a single translucent green IRIS line, no button, so the
# player knows immediately that voice is listening.
READY_CARD = (
    "root = Stack([badge, txt])\n"
    'badge = Tag("IRIS", "green")\n'
    'txt = TextContent("VOICE READY - SAY IRIS")\n'
    "\n"
)

# Hard cap on one captured utterance: 60 chunks x 100 ms = 6.0 s.
# Continuous background noise therefore never grows an unbounded
# buffer (and Whisper never gets an endless stream).
MAX_UTTERANCE_CHUNKS = 60
CHUNK_SAMPLES = 1600  # 100 ms at 16 kHz

WAKE_RE = re.compile(
    r"^(?:hey\s+|ok\s+|okay\s+|yo\s+)?"
    r"(iris|eyris|arris|i\s+risk|high\s+risk|air\s+is|our\s+is)\b[\s,]*"
)


def normalize(text):
    text = text.lower()
    text = re.sub(r"[^a-z0-9\s]", " ", text)
    text = re.sub(r"\s+", " ", text).strip()
    # tiny.en often splits compounds Whisper hears as two words
    for split, joined in (("med kit", "medkit"), ("shot gun", "shotgun")):
        text = text.replace(split, joined)
    return text


def strip_wake(text, no_wake=False):
    """Return the command after the wake word, or None if absent."""
    norm = normalize(text)
    if no_wake:
        return norm or None
    m = WAKE_RE.match(norm)
    if not m:
        return None
    return norm[m.end():].strip()


def load_telemetry(path):
    """Read telemetry.json; missing/bad file yields safe defaults."""
    tele = {}
    try:
        with open(path) as f:
            tele = json.load(f)
        if not isinstance(tele, dict):
            tele = {}
    except Exception:
        tele = {}
    return tele


def _target(tele, key):
    t = tele.get(key) or {}
    return t if isinstance(t, dict) else {}


def enemy_dist_bearing(tele):
    d = tele.get("nearest_enemy_m")
    b = tele.get("nearest_enemy_bearing")
    t = _target(tele, "nearest_enemy")
    if d is None:
        d = t.get("dist", 0)
    if b is None:
        b = t.get("bearing_deg", 0)
    found = bool(t.get("found")) or bool(d)
    return int(d or 0), int(b or 0), found


def arrow_for(bearing):
    if bearing <= -60:
        return "<<<"
    if bearing < -15:
        return "<"
    if bearing <= 15:
        return "^"
    if bearing <= 60:
        return ">"
    return ">>>"


def dir_word(bearing):
    """One-word direction (keeps card text on a single 20-char line)."""
    a = abs(bearing)
    if a <= 15:
        return "AHEAD"
    if a >= 115:
        return "BEHIND"
    return "LEFT" if bearing < 0 else "RIGHT"


# weapon phrase -> (display, equip name, weapontype bit)
WEAPONS = [
    (("super shotgun", "ssg"), "SSG", "ssg", 8),
    (("rocket launcher", "rocket"), "ROCKET", "rocket", 4),
    (("plasma gun", "plasma"), "PLASMA", "plasma", 5),
    (("chainsaw",), "CHAINSAW", "chainsaw", 7),
    (("chaingun",), "CHAINGUN", "chaingun", 3),
    (("shotgun",), "SHOTGUN", "shotgun", 2),
    (("bfg",), "BFG", "bfg", 6),
    (("pistol",), "PISTOL", "pistol", 1),
    (("fist",), "FIST", "fist", 0),
]
# backup preference (mirrors OUIL_GameBestBackup thresholds loosely)
BACKUP_ORDER = ["shotgun", "chaingun", "plasma", "rocket", "bfg", "ssg", "pistol"]
BACKUP_MIN_AMMO = {"shotgun": 3, "chaingun": 6, "plasma": 11, "rocket": 2,
                   "bfg": 11, "ssg": 3, "pistol": 6}
WEAPON_AMMO_IDX = {"pistol": 0, "chaingun": 0, "shotgun": 1, "ssg": 1,
                   "rocket": 3, "plasma": 2, "bfg": 2}


def find_weapon(cmd):
    for phrases, disp, equip, bit in WEAPONS:
        for ph in phrases:
            if re.search(r"\b%s\b" % re.escape(ph), cmd):
                return disp, equip, bit
    return None


def best_backup(tele):
    owned = int(tele.get("weapons_owned") or 0)
    ready = tele.get("ready_weapon")
    ammo = tele.get("ammo") or [0, 0, 0, 0]
    by_equip = {equip: (disp, bit) for _, disp, equip, bit in WEAPONS}
    for equip in BACKUP_ORDER:
        disp, bit = by_equip[equip]
        if bit == ready or not (owned & (1 << bit)):
            continue
        ai = WEAPON_AMMO_IDX.get(equip, -1)
        if ai >= 0 and int(ammo[ai]) > BACKUP_MIN_AMMO.get(equip, 0):
            return disp, equip
    return None


def make_card(badge, color, body, btn_label, action_expr, immediate=None):
    """body: list of (var, lang) in paint order. Returns (lang, action)."""
    vars_ = ["badge"] + [v for v, _ in body] + ["act"]
    lines = [
        "// IRIS voice card. [F] runs the button; action lines run now.",
        "root = Stack([%s])" % ", ".join(vars_),
        'badge = Tag("%s", "%s")' % (badge, color),
    ]
    for var, lang in body:
        lines.append("%s = %s" % (var, lang))
    lines.append('act = Button("%s", %s, "primary")' % (btn_label, action_expr))
    return "\n".join(lines) + "\n", immediate


def _has(cmd, *words):
    return any(re.search(r"\b%s\b" % re.escape(w), cmd) for w in words)


def card_for_intent(cmd, tele):
    """Map a wake-stripped command + telemetry to (OpenUI Lang, action).

    action is an immediate @Action line (or None for pure info cards).
    """
    hp = int(tele.get("health") or 0)
    # --- radar on/off -------------------------------------------------
    if "radar" in cmd:
        on = bool(tele.get("radar_on", True))
        hide = _has(cmd, "hide", "off", "disable", "close") or (
            not _has(cmd, "show", "on", "enable") and on)
        txt = "RADAR OFF" if hide else "RADAR ON"
        return make_card("RADAR", "blue",
                         [("txt", 'TextContent("%s")' % txt)],
                         "[F] TOGGLE", "@ToggleRadar()",
                         immediate="@ToggleRadar()")
    # --- clear / dismiss the HUD --------------------------------------
    if _has(cmd, "clear", "dismiss") or (
            _has(cmd, "close", "hide") and _has(cmd, "hud", "screen", "card")):
        return make_card("IRIS", "gray",
                         [("txt", 'TextContent("HUD CLEARED")')],
                         "[F] CLOSE", "@CloseVisor()",
                         immediate="@CloseVisor()")
    # --- weapon switch --------------------------------------------------
    weapon = find_weapon(cmd)
    if weapon and _has(cmd, "switch", "equip", "use", "take", "grab",
                       "get", "bring", "out") or (
            weapon and not _has(cmd, "medkit", "health", "key", "exit",
                                "enemy", "hostile", "ammo", "radar")):
        disp, equip, bit = weapon
        owned = bool(int(tele.get("weapons_owned") or 0) & (1 << bit))
        txt = "%s READY" % disp if owned else "%s NOT OWNED" % disp
        label = ("[F] EQUIP %s" % disp)[:18]
        return make_card("LOADOUT", "green" if owned else "gold",
                         [("txt", 'TextContent("%s")' % txt)],
                         label, '@EquipWeapon("%s")' % equip,
                         immediate=('@EquipWeapon("%s")' % equip)
                         if owned else None)
    # --- navigation: medkit / key / exit / enemy -----------------------
    if _has(cmd, "medkit", "medikit", "health pack", "heal") or (
            _has(cmd, "hurt", "dying") ):
        t = _target(tele, "nearest_medkit")
        if t.get("found"):
            txt = "MEDKIT %dm %s" % (t.get("dist", 0),
                                     dir_word(int(t.get("bearing_deg", 0))))
        else:
            txt = "NO MEDKIT NEAR"
        return make_card("MEDKIT", "green",
                         [("txt", 'TextContent("%s")' % txt)],
                         "[F] TRACK", '@TrackTarget("medkit")',
                         immediate='@TrackTarget("medkit")')
    if "key" in cmd or "skull" in cmd:
        t = _target(tele, "nearest_key")
        label = (t.get("label") or "KEY").upper()
        if t.get("found"):
            txt = "%s %dm %s" % (label, t.get("dist", 0),
                                 dir_word(int(t.get("bearing_deg", 0))))
        else:
            txt = "NO KEY NEAR"
        return make_card("KEY", "gold",
                         [("txt", 'TextContent("%s")' % txt[:20])],
                         "[F] TRACK", '@TrackTarget("key")',
                         immediate='@TrackTarget("key")')
    if _has(cmd, "exit", "door", "way out"):
        t = _target(tele, "exit")
        txt = ("EXIT %dm %s" % (t.get("dist", 0),
                                dir_word(int(t.get("bearing_deg", 0)))))
        if not t.get("found"):
            txt = "EXIT UNKNOWN"
        return make_card("EXIT", "gold",
                         [("txt", 'TextContent("%s")' % txt)],
                         "[F] TRACK", '@TrackTarget("exit")',
                         immediate='@TrackTarget("exit")')
    # --- threat / flank / enemy -----------------------------------------
    if _has(cmd, "enemy", "hostile", "monster", "demon", "behind",
            "around", "flank", "threat", "danger", "kill me", "attacking"):
        dist, bearing, found = enemy_dist_bearing(tele)
        flank_n = int(tele.get("flank_count") or 0)
        if flank_n > 0:
            fd = int(tele.get("flank_dist_m") or dist)
            txt = "%dm BEHIND" % fd
            badge, color = "FLANK", "red"
        elif found:
            short = ("AHEAD" if abs(bearing) <= 15 else
                     "BEHIND" if abs(bearing) >= 115 else
                     "LEFT" if bearing < 0 else "RIGHT")
            txt = "%dm %s" % (dist, short)
            badge, color = "THREAT", "red"
        else:
            txt = "NO HOSTILE"
            badge, color = "THREAT", "green"
        # Row halves are ~60px (10 chars) each, so txt stays <=10
        # chars; definitions may follow use (builder-card style).
        lines = [
            "// IRIS voice card. [F] runs the button; action lines run now.",
            "root = Stack([badge, row, act])",
            'badge = Tag("%s", "%s")' % (badge, color),
            "row = Row([txt, hp])",
            'txt = TextContent("%s")' % txt[:10],
            'hp = Progress("HP %d", %d, 100)' % (hp, hp),
            'act = Button("[F] TRACK", @TrackTarget("enemy"), "primary")',
        ]
        return "\n".join(lines) + "\n", '@TrackTarget("enemy")'
    # --- health status -----------------------------------------------------
    if _has(cmd, "health", "hp", "status", "how am i", "armor", "armour"):
        color = "red" if hp < 40 else "green"
        return make_card("STATUS", color,
                         [("hp", 'Progress("HP %d", %d, 100)' % (hp, hp))],
                         "[F] TRACK", '@TrackTarget("medkit")')
    # --- ammo / loadout ------------------------------------------------------
    if _has(cmd, "ammo", "bullets", "shells", "loadout", "arsenal"):
        ammo = tele.get("ammo") or [0, 0, 0, 0]
        try:
            a0, a1, a2 = int(ammo[0]), int(ammo[1]), int(ammo[2])
        except Exception:
            a0 = a1 = a2 = 0
        txt = "BUL %d SHL %d CEL %d" % (a0, a1, a2)
        backup = best_backup(tele)
        if backup:
            disp, equip = backup
            return make_card("LOADOUT", "gold",
                             [("txt", 'TextContent("%s")' % txt[:20])],
                             ("[F] EQUIP %s" % disp)[:18],
                             '@EquipWeapon("%s")' % equip)
        return make_card("LOADOUT", "gold",
                         [("txt", 'TextContent("%s")' % txt[:20])],
                         "[F] TRACK", '@TrackTarget("enemy")')
    # --- fallback help ---------------------------------------------------------
    return make_card("IRIS", "pink",
                     [("txt", 'TextContent("TRY TRACK MEDKIT")')],
                     "[F] TRACK", '@TrackTarget("medkit")')


def try_llm(command, tele):
    """Optional LLM reply via an OpenAI-compatible chat endpoint.

    Returns OpenUI Lang text or None (any failure falls back to the
    fast local generator). Needs OPENUI_LLM_API_KEY or
    OPENAI_API_KEY; OPENUI_BASE_URL / OPENUI_MODEL override defaults.
    """
    key = os.environ.get("OPENUI_LLM_API_KEY") or os.environ.get("OPENAI_API_KEY")
    if not key:
        return None
    base = os.environ.get("OPENUI_BASE_URL", "https://api.openai.com/v1")
    model = os.environ.get("OPENUI_MODEL", "gpt-4o-mini")
    system = (
        "You write compact OpenUI Lang for a 118x38 mini-HUD inside "
        "DOOM. Output ONLY a program: a comment line, root = "
        "Stack([badge, txt, act]) style definitions, Tag, "
        "TextContent, Row, Progress(label, value, max), Button. "
        "Actions: @TrackTarget(\"exit\"|\"key\"|\"medkit\"|\"enemy\""
        "|\"none\"), @EquipWeapon(\"shotgun\"|\"chaingun\"|\"rocket\""
        "|\"plasma\"|\"bfg\"|\"chainsaw\"|\"ssg\"|\"pistol\"|\"fist\"), "
        "@ToggleRadar(), @CloseVisor(). After a blank line you may "
        "add ONE immediate action line like @TrackTarget(\"medkit\"). "
        "Keep every text/button line <=18 chars, one text line per "
        "card. Telemetry JSON: " + json.dumps(tele)
    )
    payload = {
        "model": model,
        "messages": [
            {"role": "system", "content": system},
            {"role": "user", "content": command},
        ],
        "temperature": 0.2,
    }
    req = urllib.request.Request(
        base.rstrip("/") + "/chat/completions",
        data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json",
                 "Authorization": "Bearer " + key},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            data = json.loads(resp.read().decode())
        text = data["choices"][0]["message"]["content"].strip()
    except Exception as exc:
        print("iris: LLM failed (%s); using local generator" % exc,
              file=sys.stderr)
        return None
    text = re.sub(r"^```[a-z]*\n|```$", "", text, flags=re.M).strip()
    if "root =" not in text:
        print("iris: LLM reply had no root; using local generator",
              file=sys.stderr)
        return None
    return text if text.endswith("\n") else text + "\n"


def handle_text(text, tele, no_wake=False, use_llm=True):
    """Transcript -> stdout protocol text (card + action line) or None."""
    cmd = strip_wake(text, no_wake=no_wake)
    if cmd is None:
        print("iris: no wake word in %r (ignored)" % text, file=sys.stderr)
        return None
    if use_llm:
        llm = try_llm(cmd, tele)
        if llm:
            return llm
    lang, action = card_for_intent(cmd, tele)
    out = lang.rstrip("\n") + "\n\n"
    if action:
        out += action + "\n"
    return out


def load_model(model_name):
    from faster_whisper import WhisperModel
    return WhisperModel(model_name, device="cpu", compute_type="int8")


def decode_wav(path):
    """Decode a PCM WAV to float32 mono 16 kHz samples (stdlib only).

    Deliberately avoids faster-whisper's PyAV path: passing an array
    to transcribe() keeps WAV mode working across av versions.
    """
    import wave
    import numpy as np
    with wave.open(path, "rb") as wf:
        sr = wf.getframerate()
        nch = wf.getnchannels()
        width = wf.getsampwidth()
        frames = wf.readframes(wf.getnframes())
    if width == 2:
        data = np.frombuffer(frames, dtype="<i2").astype(np.float32) / 32768.0
    elif width == 4:
        data = np.frombuffer(frames, dtype="<i4").astype(np.float32) / 2147483648.0
    elif width == 1:
        data = (np.frombuffer(frames, dtype=np.uint8).astype(np.float32)
                - 128.0) / 128.0
    else:
        raise ValueError("unsupported WAV sample width %d" % width)
    if nch > 1:
        data = data.reshape(-1, nch)[:, 0].copy()
    if sr != 16000 and data.size:
        # linear resample to Whisper's 16 kHz
        n_out = int(round(data.size * 16000 / sr))
        xp = np.linspace(0, data.size - 1, num=data.size)
        x_new = np.linspace(0, data.size - 1, num=max(n_out, 1))
        data = np.interp(x_new, xp, data).astype(np.float32)
    return np.ascontiguousarray(data, dtype=np.float32)


def transcribe_wav(model, path):
    return transcribe_array(model, decode_wav(path))


def transcribe_array(model, audio):
    segments, _info = model.transcribe(audio, language="en", beam_size=1)
    return " ".join(seg.text.strip() for seg in segments).strip()


def utterance_should_stop(speech_chunks, silence_chunks):
    """End-of-utterance test (pure, unit-testable).

    Stops after 0.8 s of silence (8 chunks) OR once the capture
    hits the hard 6.0 s cap (60 chunks), whichever comes first --
    so continuous noise can never grow an unbounded buffer.
    """
    return (silence_chunks >= 8 and speech_chunks > 0) or \
        speech_chunks >= MAX_UTTERANCE_CHUNKS


def record_utterance(stream, np):
    """Energy-VAD capture: pre-roll + speech until 0.8 s of silence.

    Blocks on the sounddevice stream. Returns float32 mono samples
    at 16 kHz (pre-roll included so quiet word onsets survive).
    Capture is hard-capped at MAX_UTTERANCE_CHUNKS (6.0 s) of
    speech chunks; see utterance_should_stop.
    """
    from collections import deque
    chunk = CHUNK_SAMPLES  # 100 ms
    preroll = deque(maxlen=5)  # 0.5 s
    speech = []
    in_speech = False
    silence_chunks = 0
    while True:
        data, _overflowed = stream.read(chunk)
        frame = data[:, 0].astype(np.float32)
        rms = float(np.sqrt(np.mean(frame * frame))) if frame.size else 0.0
        loud = rms > 0.02
        if not in_speech:
            preroll.append(frame)
            if loud:
                in_speech = True
                speech = list(preroll) + [frame]
                silence_chunks = 0
        else:
            speech.append(frame)
            if loud:
                silence_chunks = 0
            else:
                silence_chunks += 1
        if in_speech and utterance_should_stop(len(speech),
                                                silence_chunks):
            break
    return np.concatenate(speech) if speech else np.zeros(0, dtype=np.float32)


def emit_output(text, stream=None):
    """Write one protocol frame to stdout; False if the pipe broke.

    When Chocolate Doom quits, the game end of the pipe closes and
    the next write raises BrokenPipeError; the live loop treats
    that as a clean shutdown signal instead of a traceback.
    """
    stream = stream if stream is not None else sys.stdout
    try:
        stream.write(text)
        stream.flush()
        return True
    except BrokenPipeError:
        return False


def live_loop(model, telemetry_path, no_wake, use_llm):
    import numpy as np
    import sounddevice as sd
    print("iris: listening (16 kHz, Ctrl-C to stop)", file=sys.stderr)
    try:
        with sd.InputStream(samplerate=16000, channels=1,
                            dtype="float32") as stream:
            # Mic is hot: one-line translucent startup pulse so the
            # player knows immediately (a broken pipe here means the
            # game already went away -- exit cleanly, no traceback).
            if not emit_output(READY_CARD):
                raise BrokenPipeError
            while True:
                audio = record_utterance(stream, np)
                if audio.size < 6400:  # < 0.4 s: coughs/clicks, skip
                    continue
                text = transcribe_array(model, audio)
                print("iris: heard %r" % text, file=sys.stderr)
                if not text:
                    continue
                tele = load_telemetry(telemetry_path)
                out = handle_text(text, tele, no_wake=no_wake,
                                  use_llm=use_llm)
                if out and not emit_output(out):
                    break  # game closed the pipe: clean shutdown
    except BrokenPipeError:
        pass  # downstream (Chocolate Doom) went away mid-write
    _silence_broken_stdout()
    print("iris: stopped (game pipe closed)", file=sys.stderr)


def _silence_broken_stdout():
    """Point stdout at /dev/null so interpreter shutdown cannot
    re-raise BrokenPipeError while flushing a dead pipe."""
    try:
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, sys.stdout.fileno())
    except Exception:
        pass


def main(argv=None):
    ap = argparse.ArgumentParser(description="Iris local voice companion")
    ap.add_argument("--text", help="deterministic text query")
    ap.add_argument("--wav", help="transcribe this WAV file")
    ap.add_argument("--telemetry", default="build/shots/telemetry.json")
    ap.add_argument("--model", default="tiny.en")
    ap.add_argument("--no-wake", action="store_true")
    ap.add_argument("--local", action="store_true",
                    help="skip LLM even if an API key is set")
    args = ap.parse_args(argv)
    use_llm = not args.local
    if args.text is not None:
        tele = load_telemetry(args.telemetry)
        out = handle_text(args.text, tele, no_wake=args.no_wake,
                          use_llm=use_llm)
        if out:
            sys.stdout.write(out)
        return 0
    if args.wav:
        if not os.path.isfile(args.wav):
            print("iris: wav not found: %s" % args.wav, file=sys.stderr)
            return 2
        model = load_model(args.model)
        text = transcribe_wav(model, args.wav)
        print("iris: transcript %r" % text, file=sys.stderr)
        tele = load_telemetry(args.telemetry)
        out = handle_text(text, tele, no_wake=args.no_wake, use_llm=use_llm)
        if out:
            sys.stdout.write(out)
        return 0
    model = load_model(args.model)
    try:
        live_loop(model, args.telemetry, args.no_wake, use_llm)
    except KeyboardInterrupt:
        print("iris: stopped", file=sys.stderr)
    except BrokenPipeError:
        _silence_broken_stdout()
        print("iris: stopped (game pipe closed)", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
