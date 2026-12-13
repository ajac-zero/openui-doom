# openui-doom

Can DOOM run OpenUI? A streaming native renderer for Burn the Chat.

This repository builds a native [OpenUI Lang](https://github.com/thesysdev/openui)
client into Chocolate Doom (GPL), painting streamed programs directly
into the engine's paletted software framebuffer. The game underneath
is stock Chocolate Doom running Freedoom data; the overlay is an
engine UI extension, not a game recreation. No webview, no external
overlay, no commercial assets.

## Quick start (M1 macOS)

```sh
scripts/demo.sh          # build (pinned deps) + IRIS HUD in E1M1 (non-blocking)
scripts/demo.sh tokyo    # the original Tokyo weekend replay demo (modal)
scripts/demo.sh voice    # hands-free local Whisper voice companion ("Iris, ...")
scripts/demo.sh auto     # headless evidence run -> build/shots/*.ppm
scripts/record_demo.sh   # 52s showcase video -> build/openui-doom-demo.mp4
cat demo/tactical.openui | scripts/demo.sh live
scripts/ask.sh "get me to safety" | scripts/demo.sh live   # LLM bridge (needs API key env)
scripts/test.sh          # core tests + official conformance fixtures
```

Requires CMake, a C compiler, SDL2 (e.g. Homebrew `sdl2-compat`),
Python 3 (fixture runner), and network access for the pinned fetches
in `scripts/fetch-deps.sh`. Everything else is fetched into `build/`
(gitignored); nothing is installed system-wide.

By default the demo launches straight into E1M1 with **IRIS**
(Milestone 4): a silent-by-default, truly translucent mini-HUD.
Level-start, low-health/ammo, weapon-pickup and kill-milestone
events are only logged (NDJSON + telemetry) -- they never pop up
over the status bar. What does appear: a compact crimson **FLANK**
strip when an alerted monster is behind you within 14m, the
translucent top-center waypoint compass for a tracked target, and
a 44x44 **threat radar** top-left (on by default, **R** or
`@ToggleRadar` toggles) with colour-coded blips for monsters,
medkits, keys/exit and ammo. Cards render in a 5x7 font into a
118-wide top-right rect anchored inside the 3D viewport whose
`OUIL_P_GLASS` backs darken the 3D
scene through the engine colormaps (outside pixels stay fully
see-through) while WASD, firing, turning and mouse look pass
straight through. Press **F** (or F9) for a card's primary action,
`` ` `` to dismiss/summon a card on demand; cards auto-dismiss
after ~5s (FLANK ~3.5s). `scripts/demo.sh voice` pipes the local
Whisper companion (`uv run scripts/iris_voice.py`, PEP 723) into
the game — a translucent green **VOICE READY** pulse shows the
moment the mic is hot (6 s utterance cap; closing Doom exits the
companion cleanly, no orphaned mic listener). Say *"Iris, where's
the medkit?"*, *"Iris, switch to shotgun"* or *"Iris, hide
radar"* and Iris answers with a compact card plus an immediate
`@TrackTarget`/`@EquipWeapon`/`@ToggleRadar` action line. The blocking modal visor is still
available with `-openui-modal` (`scripts/demo.sh tokyo`): press
`` ` `` or F9 to toggle it, arrows + Enter drive every control,
and a successful equip/target pick closes it back to gameplay.

## Layout

- `openui/` — the client: parser/evaluator (`ouil.c`), layout and
  palette painter (`ouil_render.c`), public-domain 8×8 font
  (`font8x8_basic.h`) + 5x7 mini-HUD font (`font5x7_basic.h`),
  DOOM adapter (`ouil_doom.c`), and the engine telemetry/action
  bridge (`ouil_game.h`/`.c`, compiled in the `doom` library).
  `scripts/iris_voice.py` is the optional local voice companion.
- `patches/chocolate-hooks.patch` — the hook set applied to
  pinned Chocolate Doom 3.1.1 at build time (see `docs/DESIGN.md`).
- `demo/tactical.openui` — the Tactical Visor program (default);
  `demo/tokyo.openui` — the Tokyo weekend program.
- `tests/` — unit suite (parser chunks, malformed/oversized input,
  actions, rendered frames) and the official-fixture runner.
- `docs/` — design/subset honesty notes, the LibrarySpec, licences.

## Evidence

- Core suite: 94 checks (streaming equivalence, partial streams,
  fences/comments, malformed and 1 MiB-oversized input, expressions,
  built-ins, `@Each` capture, select/input binding, edit merge,
  deterministic frames), also clean under ASan/UBSan.
- Official conformance fixtures (thesysdev/openui @ `d347e54`),
  54 cases: **51 pass** (root tree, error codes, and final state
  match), 3 excluded by design (they need host-provided custom
  library functions, which this client deliberately does not offer).
  Run `scripts/test.sh` to reproduce.
- Real engine: `scripts/demo.sh auto` builds and runs the patched
  binary headless against Freedoom and captures 5 Milestone-4
  frames (`build/shots/`): clean gameplay + translucent radar, a
  synthetic crimson FLANK strip, a voice-nav card with the compass
  locked on the medkit, a voice-threat card, and clean gameplay
  again with the radar toggled off — zero residue, status bar
  intact in every frame.
- Showcase video (Milestone 5): `scripts/record_demo.sh` builds the
  engine, confirms live voice generation with a real Whisper WAV
  check (*"Iris, where is the nearest medkit?"* via `say` + local
  faster-whisper), then captures real headless framebuffer frames
  (`-openui-record-rgb`): a 42 s scripted E1M1 drive
  (`-openui-showcase`, 1470 tics of genuine movement/firing through
  the engine event queue — radar cruise, voice MEDKIT card +
  waypoint compass, FLANK alert + F-track, voice THREAT card,
  radar-off clean finish) plus a 10 s modal Tokyo demo (Cards,
  BarChart, buttons on the 256-colour framebuffer). It encodes
  `build/openui-doom-demo.mp4` at 1280×800 (4× nearest-neighbour,
  35 fps, H.264) with act captions and synthesized voice-prompt
  audio — 52 s total, temporary `.rgb` streams cleaned up.

## Licences

GPL-3.0-or-later for this repository's code (see `LICENSE`);
Chocolate Doom is GPL-3.0-or-later, Freedoom is BSD-3-Clause, the
font is public domain. Full inventory in `docs/LICENSES.md`.
