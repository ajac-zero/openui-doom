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
scripts/demo.sh auto     # headless evidence run -> build/shots/*.ppm
cat demo/tactical.openui | scripts/demo.sh live
scripts/ask.sh "get me to safety" | scripts/demo.sh live   # LLM bridge (needs API key env)
scripts/test.sh          # core tests + official conformance fixtures
```

Requires CMake, a C compiler, SDL2 (e.g. Homebrew `sdl2-compat`),
Python 3 (fixture runner), and network access for the pinned fetches
in `scripts/fetch-deps.sh`. Everything else is fetched into `build/`
(gitignored); nothing is installed system-wide.

By default the demo launches straight into E1M1 with **IRIS**, an
event-driven non-blocking corner HUD (Milestone 3): gameplay events
(level start, low health, low ammo, weapon/key pickups, kill
milestones) stream compact OpenUI Lang cards into a 150x74 top-right
rect at ~2400 B/s while WASD, firing, turning and mouse look pass
straight through to DOOM. Press **F** (or F9) to run the card's
primary action (`@TrackTarget`/`@EquipWeapon`), `` ` `` to dismiss
or summon a card; cards auto-dismiss after ~5 seconds. A tracked
target keeps the live waypoint compass strip at the top-center at
35fps, and every event is also written as NDJSON to
`-openui-events-out` with a refreshed telemetry snapshot. The
blocking modal visor is still available with `-openui-modal`
(`scripts/demo.sh tokyo`): press `` ` `` or F9 to toggle it, arrows
+ Enter drive every control, and a successful equip/target pick
closes it back to pure gameplay.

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
  binary headless against Freedoom and captures 5 IRIS frames
  (`build/shots/`): the sector brief mid-stream over live E1M1, the
  complete brief card, a synthetic low-health triage card, pure
  gameplay with the medkit waypoint compass after pressing F, and a
  synthetic weapon-pickup card — status bar intact in every frame.

## Licences

GPL-3.0-or-later for this repository's code (see `LICENSE`);
Chocolate Doom is GPL-3.0-or-later, Freedoom is BSD-3-Clause, the
font is public domain. Full inventory in `docs/LICENSES.md`.
