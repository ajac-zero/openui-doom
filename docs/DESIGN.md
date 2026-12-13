# Design: native OpenUI Lang renderer in Chocolate Doom

## What this is

An engine UI extension for Burn the Chat: a native OpenUI Lang client
(linked from `thesysdev/openui`, spec v1.1 at commit `d347e54`) built
into a GPL DOOM source port (Chocolate Doom 3.1.1). It is not a
recreation of DOOM; the game underneath is unchanged Chocolate Doom
running Freedoom data. The OpenUI overlay is painted directly into
the engine's paletted software framebuffer (`I_VideoBuffer`) inside
`I_FinishUpdate`, before presentation. There is no webview, no
external overlay process, and no paid service.

## Where the code lives

| Piece | Files |
| --- | --- |
| Parser/evaluator/state/actions (engine-independent C99) | `openui/ouil.c`, `openui/ouil.h` |
| Layout + palette framebuffer painter | `openui/ouil_render.c`, `openui/font8x8_basic.h` |
| DOOM adapter (input pump, transport, palette quantization) | `openui/ouil_doom.c`, `openui/ouil_doom.h` |
| Engine hooks (119-line patch, generated against the pinned commit) | `patches/chocolate-hooks.patch` applied by `scripts/build.sh` |
| Demo program | `demo/tokyo.openui` |

`scripts/build.sh` clones the pinned Chocolate Doom, copies `openui/`
into `src/openui/`, applies the hooks patch, and builds with CMake
(SDL2_mixer/SDL2_net off; only SDL2 is needed). Hook points are all in
`src/i_video.c`: `I_GetEvent` (keyboard/mouse interception),
`I_StartTic` (transport pump + relative-mouse suppression),
`I_FinishUpdate` (pre-blit paint), `I_InitGraphics` (adapter init).

## Input ownership

- Toggle: grave (`` ` `` / `~`) or F9. When closed, every event goes
  to the game exactly as before.
- When open, the SDL event pump hands every key-down/up, mouse
  button, and wheel event to the overlay and posts **nothing** to the
  game event queue; relative mouse reads are also skipped. Closing
  (toggle, F9, or Esc) therefore restores game input with no stuck
  keys from the overlay session (releases during the session are
  consumed too, matching the presses the game never saw).

## IRIS HUD mode (default)

`-openui-hud` (the default) replaces the blocking visor with a
non-blocking corner HUD: `OUIL_IsOpen()` stays false so gameplay
input is never intercepted, and compact event cards stream into a
150x74 rect at top-right (152,16) — the center viewport, weapon,
status bar (y=168..199) and the waypoint compass strip (y=2..13)
are untouched. A pure state-diffing detector in `ouil_game.c`
(`OUIL_GamePollEvent`, zero allocation, cooldown-gated) watches
level starts, low health/ammo, weapon/key pickups and kill
milestones; each event builds a spec-valid card
(`OUIL_GameBuildEventCard`) streamed at ~2400 B/s, writes an
NDJSON line to `-openui-events-out`, refreshes telemetry, and
auto-dismisses ~5s after streaming completes. **F/F9** runs the
card's primary action, backtick dismisses or summons a card.
`-openui-modal` restores the Milestone-2 blocking visor above.

## Transports

- **Live**: `-openui-live` polls stdin nonblocking every tic
  (`poll()` + `read()`), feeds arbitrary chunks to the streaming
  parser, and ends the stream at EOF. Intended use is a pipe, e.g.
  `cat prog.openui | ./chocolate-doom -openui-live`.
- **Offline timed replay**: `-openui <file>` feeds the file at a
  fixed rate (`-openui-rate` bytes/tic, default 24 ≈ 0.7 KB/s at
  35 tics/s) so the build-up is visible. The corner badge reads
  `REPLAY` while feeding and `ENDED` after; replay is never labelled
  `LIVE`.

## Language subset implemented

Verified against the official spec (`spec/language.md` v1.1) and its
conformance fixtures (`spec/fixtures/1.0`, 54 cases):

- Grammar §1: identifiers, `$state`, `@calls`, strings (both quote
  kinds, JSON-ish escapes incl. `\uXXXX`), numbers (incl. the
  previous-token minus rule and dangling-exponent handling),
  operators at spec precedence, ternary (incl. multi-line rule 3),
  member/index/pluck (incl. numeric fields), comments, fences
  (incl. `openui-js` skip and same-line code), `]]>openui:` markers.
- Statements §2: value/state/query/mutation classification, `root`
  entry plus Stack fallback, hoisting, unresolved references,
  later-wins duplicates.
- Evaluation §3: JS-ish coercion/loose equality/truthiness, all
  built-ins (`@Count @First @Last @Sum @Avg @Min @Max @Filter
  @Sort @Round @Abs @Floor @Ceil @Each`), forked per-element action
  capture in `@Each`.
- Streaming §4: arbitrary chunk boundaries, implicit closing of the
  pending tail, pending-never-overwrites-completed, stream-end
  finalization; streaming result equals batch parse (tested
  byte-by-byte and with random chunks).
- State §5: persistent store across re-parses, declared defaults
  with the incomplete→complete replacement rule, two-way `$binding`
  for `Input`/`Select`, user-written values never clobbered.
- Actions §6.3: `@Set @Reset @Run @ToAssistant @OpenUrl`,
  `Action([...])`, one-action shorthand, plain action lists as data,
  and the declared custom action `@CopyToClipboard`. Host events are
  logged to stderr (`[openui] event: ...`) and shown in the status
  bar. `Query` evaluates to its declared defaults and `Mutation` to
  the spec's idle/success object — this client has no host tools, so
  `@Run` records an event and flips mutation status to `success`
  without fetching anything (honest limitation, see below).
- Editing §7: `ouil_merge_patch` merges finished patches by name,
  supports `name = null` deletion, and garbage-collects unreachable
  statements when a `root` exists.
- Errors §8: forgiving recovery — unknown components/functions,
  missing/null required props, type and enum mismatches, excess
  args, inline-reserved `Query`/`Mutation`, and component-slot
  validation, all reported as diagnostics instead of failing.

Component library: `docs/library.json` (the "doomui" LibrarySpec).
Layout supports Stack (row/column), Card, Header, Text/TextContent,
Tag, Metric, Button, Separator, BarChart/Series, Table/Col, Form,
FormControl, Input, Select/SelectItem, with scrolling and
focus-follows-selection.

## Honest limitations

- No host tools: `Query` never fetches (defaults only); `@Run` on a
  mutation marks it `success` and emits a host event. No network.
- Custom library functions are not supported (the fixture library's
  `@Upper` etc. are excluded from conformance runs: 3 of 54 cases).
- Form validation rules (`rules` on Input) are accepted as data but
  not enforced; form state is not attached to events.
- Text is ASCII bitmap only (8×8 public-domain font, scaled 1×/2×);
  non-ASCII bytes render as `?`. Demo copy is romaji accordingly.
- `@Sort` string comparison is a documented approximation of
  `localeCompare("en")` (case- and accent-folding for Latin-1).
- Statement splitting uses token-level heuristics for ternary
  openness (branch-complete-at-newline); pathological nesting beyond
  the fixtures may differ from the reference parser.
- Oversized input: a 1 MiB cap; beyond it the retained prefix renders
  with an `oversized-input` diagnostic and the tail is dropped.
- Mouse support maps window coordinates linearly onto the 320×200
  framebuffer (the engine blits the texture across the window);
  keyboard is the primary, fully supported path.
- Rendering re-evaluates the program each frame (no incremental DOM);
  programs are small by construction (statement/node caps).

## Rendering notes

The painter writes palette indices from a fixed 23-colour theme
(plus a grey ramp). The DOOM adapter maps each theme colour to the
nearest current PLAYPAL entry (rebuilt whenever the palette
changes), so the overlay respects gamma/palette flashes like the
rest of the frame. Text is drawn with the bitmap font directly into
the paletted buffer — no font rasterization at runtime.
