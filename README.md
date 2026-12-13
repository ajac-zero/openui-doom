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
scripts/demo.sh          # build (pinned deps) + interactive Tactical Visor replay
scripts/demo.sh tokyo    # the original Tokyo weekend replay demo
scripts/demo.sh auto     # headless evidence run -> build/shots/*.ppm
cat demo/tactical.openui | scripts/demo.sh live
scripts/ask.sh "get me to safety" | scripts/demo.sh live   # LLM bridge (needs API key env)
scripts/test.sh          # core tests + official conformance fixtures
```

Requires CMake, a C compiler, SDL2 (e.g. Homebrew `sdl2-compat`),
Python 3 (fixture runner), and network access for the pinned fetches
in `scripts/fetch-deps.sh`. Everything else is fetched into `build/`
(gitignored); nothing is installed system-wide.

In the demo: press `` ` `` (grave) or F9 to toggle the visor.
Arrows + Enter drive every control; typing edits the focused text
field; Esc/`` ` `` closes and returns input to the game. The
Tactical Visor (Milestone 2) renders inset over the live 3D view
with the DOOM status bar always visible, binds to live `$game_*`
telemetry (HP, armor, ammo, kills, nearest key/exit/medkit), and
its `@EquipWeapon`/`@TrackTarget` buttons act on the real game —
a successful equip or target pick closes the visor, and a tracked
target keeps a live waypoint compass strip on the HUD at 35fps.
Programs stream in as an offline timed replay (badge reads
`REPLAY`, fed at `-openui-rate` bytes/tic); `demo/tokyo.openui`
remains selectable via `scripts/demo.sh tokyo`.

## Layout

- `openui/` — the client: parser/evaluator (`ouil.c`), layout and
  palette painter (`ouil_render.c`), public-domain 8×8 font
  (`font8x8_basic.h`), DOOM adapter (`ouil_doom.c`), and the engine
  telemetry/action bridge (`ouil_game.h`/`.c`, compiled in the
  `doom` library).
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
  binary headless against Freedoom and captures 7 frames
  (`build/shots/`): mid-stream partial render, full program, budget
  after two `+Y1000 food` presses, Sunday+Shinjuku selection, typed
  note, booked event, and the restored game frame after closing.

## Licences

GPL-3.0-or-later for this repository's code (see `LICENSE`);
Chocolate Doom is GPL-3.0-or-later, Freedoom is BSD-3-Clause, the
font is public domain. Full inventory in `docs/LICENSES.md`.
