#!/usr/bin/env python3
"""iris_voice.py unit tests: wake filtering, intent -> OpenUI Lang
generation, immediate action lines. Stdlib only (no faster-whisper
needed): the voice module imports heavy deps lazily, so plain
python3 runs this suite offline. Exit status = failures."""
import importlib.util
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location(
    "iris_voice", ROOT / "scripts" / "iris_voice.py")
iris = importlib.util.module_from_spec(spec)
spec.loader.exec_module(iris)

checks = 0
failures = 0


def CHECK(cond, msg):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL: %s" % msg)


TELE = {
    "in_level": 1, "health": 63, "armor": 20, "ready_weapon": 1,
    "weapons_owned": 0b111,  # fist, pistol, shotgun
    "ammo": [50, 8, 0, 0],
    "nearest_medkit": {"found": True, "dist": 13, "bearing_deg": 30},
    "nearest_key": {"found": True, "dist": 20, "bearing_deg": -40,
                    "label": "BLUE KEY"},
    "exit": {"found": True, "dist": 59, "bearing_deg": 80},
    "nearest_enemy": {"found": True, "dist": 12, "bearing_deg": -170},
    "nearest_enemy_m": 12, "nearest_enemy_bearing": -170,
    "flank_count": 1, "flank_dist_m": 8, "flank_bearing": -170,
    "radar_on": 1,
    "nearby": [{"kind": "monster", "dist_m": 8, "bearing": -170, "alert": 1}],
}


def out_for(text, tele=None):
    return iris.handle_text(text, TELE if tele is None else tele,
                            use_llm=False)


def lang_of(out):
    return out.split("\n\n")[0] if out else ""


def check_card_shape(out, msg):
    lang = lang_of(out)
    CHECK("root = Stack([" in lang, msg + ": Stack root")
    for m in re.finditer(r'TextContent\("([^"]*)"\)', lang):
        CHECK(len(m.group(1)) <= 20, msg + ": text line fits 20 chars")
    for m in re.finditer(r'Button\("([^"]*)"', lang):
        CHECK(len(m.group(1)) <= 18, msg + ": button label fits 18 chars")


# --- wake-word filtering -------------------------------------------------
for heard, frag in [
    ("Iris, where is the medkit?", "where is the medkit"),
    ("iris track medkit", "track medkit"),
    ("Hey Iris, hide radar", "hide radar"),
    ("Eyris, switch to shotgun", "switch to shotgun"),
    ("Arris, clear HUD", "clear hud"),
    ("I risk, show radar", "show radar"),
    ("High risk, track enemy", "track enemy"),
]:
    got = iris.strip_wake(heard)
    CHECK(got == frag, "wake variant %r -> %r (got %r)" % (heard, frag, got))
CHECK(iris.strip_wake("hello there") is None, "no wake word ignored")
CHECK(iris.strip_wake("track medkit", no_wake=True) == "track medkit",
      "--no-wake passes commands through")
CHECK(out_for("hello there") is None, "no-wake utterance yields no output")

# --- intent cards + immediate actions --------------------------------------
cases = [
    ("Iris, where is the nearest medkit?",
     ['Tag("MEDKIT"', "MEDKIT 13m RIGHT", '@TrackTarget("medkit")'],
     '@TrackTarget("medkit")'),
    ("Iris, where is the key?",
     ['Tag("KEY"', "BLUE KEY 20m LEFT", '@TrackTarget("key")'],
     '@TrackTarget("key")'),
    ("Iris, get me to the exit",
     ['Tag("EXIT"', "EXIT 59m RIGHT", '@TrackTarget("exit")'],
     '@TrackTarget("exit")'),
    ("Iris, switch to shotgun",
     ['Tag("LOADOUT"', "SHOTGUN READY", '@EquipWeapon("shotgun")'],
     '@EquipWeapon("shotgun")'),
    ("Iris, hide radar",
     ['Tag("RADAR"', "@ToggleRadar()"],
     "@ToggleRadar()"),
    ("Iris, clear HUD",
     ['Tag("IRIS"', "HUD CLEARED", "@CloseVisor()"],
     "@CloseVisor()"),
    ("Iris, what's behind me?",
     ['Tag("FLANK"', "Row([txt, hp])", 'Progress("HP 63", 63, 100)',
      '@TrackTarget("enemy")'],
     '@TrackTarget("enemy")'),
    ("Iris, track enemy",
     ["Row([txt, hp])", '@TrackTarget("enemy")'],
     '@TrackTarget("enemy")'),
    ("Iris, how much ammo?",
     ['Tag("LOADOUT"', "BUL 50 SHL 8"],
     None),
]
for query, needles, action in cases:
    out = out_for(query)
    CHECK(out is not None, "%r produces output" % query)
    if not out:
        continue
    lang = lang_of(out)
    for n in needles:
        CHECK(n in lang, "%r card contains %s" % (query, n))
    if action:
        # card, blank line, then the immediate action line
        CHECK(out.rstrip("\n").endswith(action),
              "%r ends with immediate action %s (after blank line)"
              % (query, action))
        CHECK("\n\n" + action in out, "%r blank-line frame separator" % query)
    check_card_shape(out, query)

# unowned weapon: card says so, no immediate equip
out = out_for("Iris, switch to plasma")
CHECK(out is not None and "PLASMA NOT OWNED" in lang_of(out),
      "unowned plasma card reports NOT OWNED")
CHECK(out is not None and "@EquipWeapon(\"plasma\")\n\n" not in out and
      not out.rstrip("\n").endswith('@EquipWeapon("plasma")'),
      "unowned weapon emits no immediate equip")

# missing telemetry: safe defaults, still valid cards
out = out_for("Iris, where is the medkit?", tele={})
CHECK(out is not None and "NO MEDKIT NEAR" in lang_of(out),
      "empty telemetry medkit card is safe")

# CLI --text mode (deterministic, offline)
r = subprocess.run(
    [sys.executable, str(ROOT / "scripts" / "iris_voice.py"),
     "--local", "--text", "Iris, where is the nearest medkit?",
     "--telemetry", str(ROOT / "build" / "shots" / "telemetry.json")],
    capture_output=True, text=True)
CHECK(r.returncode == 0, "CLI --text exits 0")
CHECK("root = Stack([" in r.stdout and '@TrackTarget("medkit")' in r.stdout,
      "CLI --text emits card + action to stdout")
r = subprocess.run(
    [sys.executable, str(ROOT / "scripts" / "iris_voice.py"),
     "--local", "--text", "just chatting", "--no-wake"],
    capture_output=True, text=True)
CHECK(r.returncode == 0 and "root =" in r.stdout,
      "CLI --no-wake always-listen answers")

# --- Milestone 5: startup ready card -------------------------------------
EXPECTED_READY = (
    "root = Stack([badge, txt])\n"
    'badge = Tag("IRIS", "green")\n'
    'txt = TextContent("VOICE READY - SAY IRIS")\n'
    "\n"
)
CHECK(iris.READY_CARD == EXPECTED_READY,
      "READY_CARD is the compact 1-line startup pulse (+ blank line)")
CHECK(iris.READY_CARD.endswith("\n\n") and
      iris.READY_CARD.count("\n") == 4,
      "READY_CARD framing: 3 program lines + blank separator")


class _FakeCol(object):
    def __init__(self, vals):
        self.vals = list(vals)

    @property
    def size(self):
        return len(self.vals)

    def astype(self, _dt):
        return self

    def __mul__(self, _other):
        return _FakeCol([v * v for v in self.vals])


class _FakeFrame(object):
    def __init__(self, vals):
        self._col = _FakeCol(vals)

    def __getitem__(self, _key):
        return self._col


class _FakeNp(object):
    float32 = "float32"
    uint8 = "uint8"

    @staticmethod
    def mean(a):
        return sum(a.vals) / len(a.vals) if a.vals else 0.0

    @staticmethod
    def sqrt(x):
        import math
        return math.sqrt(x)

    @staticmethod
    def concatenate(parts):
        out = []
        for p in parts:
            out.extend(p.vals)
        return _FakeCol(out)

    @staticmethod
    def zeros(n, dtype=None):
        return _FakeCol([0.0] * n)


class _StubStream(object):
    """Endless mic: loud flags per read, then repeats the last one."""

    def __init__(self, flags):
        self.flags = list(flags)
        self.reads = 0

    def read(self, chunk):
        self.reads += 1
        idx = min(self.reads - 1, len(self.flags) - 1)
        val = 0.5 if self.flags[idx] else 0.0
        return _FakeFrame([val] * chunk), False


# --- Milestone 5: utterance cap (6.0 s / 60 chunks) -----------------------
CHECK(iris.MAX_UTTERANCE_CHUNKS == 60 and iris.CHUNK_SAMPLES == 1600,
      "cap constants: 60 chunks x 100 ms = 6.0 s")
CHECK(iris.utterance_should_stop(60, 0), "cap fires at 60 speech chunks")
CHECK(not iris.utterance_should_stop(59, 0), "no stop at 59 chunks")
CHECK(iris.utterance_should_stop(10, 8), "0.8 s silence stops capture")
CHECK(not iris.utterance_should_stop(10, 7), "0.7 s silence keeps going")
CHECK(not iris.utterance_should_stop(0, 8),
      "silence before speech never stops (still waiting for onset)")

# continuous noise: capture must terminate at the cap, bounded buffer
noise = _StubStream([True])
audio = iris.record_utterance(noise, _FakeNp)
CHECK(audio.size == iris.MAX_UTTERANCE_CHUNKS * iris.CHUNK_SAMPLES,
      "continuous noise capped at exactly 6.0 s (%d samples)" % audio.size)
CHECK(noise.reads <= iris.MAX_UTTERANCE_CHUNKS,
      "capture loop terminated on its own after %d reads" % noise.reads)

# short utterance: silence ends it well before the cap
short = _StubStream([True, True, True] + [False] * 30)
audio = iris.record_utterance(short, _FakeNp)
CHECK(0 < audio.size < 60 * 1600,
      "short utterance ends on silence, not the cap (%d samples)"
      % audio.size)


# --- Milestone 5: BrokenPipeError -> clean exit ---------------------------
class _BrokenStream(object):
    def write(self, _text):
        raise BrokenPipeError("downstream closed")

    def flush(self):
        pass


class _GoodStream(object):
    def __init__(self):
        self.data = ""

    def write(self, text):
        self.data += text

    def flush(self):
        pass


good = _GoodStream()
CHECK(iris.emit_output(iris.READY_CARD, good) is True and
      good.data == EXPECTED_READY,
      "emit_output delivers the ready card to a healthy pipe")
CHECK(iris.emit_output("x", _BrokenStream()) is False,
      "emit_output reports a broken pipe instead of raising")

print("voice checks=%d failures=%d" % (checks, failures))
sys.exit(1 if failures else 0)
