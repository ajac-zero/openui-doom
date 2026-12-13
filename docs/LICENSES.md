# Source and licence inventory

All dependencies are pinned and fetched by `scripts/fetch-deps.sh`
into `build/` (gitignored). Nothing is vendored except the
public-domain font header. No commercial assets, no copyrighted
game data, and no paid services are used anywhere.

| Component | Version / commit | Licence | Role |
| --- | --- | --- | --- |
| Chocolate Doom | 3.1.1, `410d96855b5df5410ff591a90efeafa889119224` | GPL-3.0-or-later | Engine (base port). Hooks in `patches/chocolate-hooks.patch`; upstream sources are **not** copied into this repository. |
| Freedoom | 0.9 release zip, SHA-256 `959695b4…743b6` (verified in `fetch-deps.sh`) | BSD-3-Clause | Free IWAD data (`freedoom1.wad`) so the engine runs with zero commercial assets. |
| thesysdev/openui | `d347e541969ff2757e9f699977e5177bbfa3eb97` | MIT | OpenUI Lang specification + conformance fixtures (test evidence only; not linked into the binary). |
| font8x8_basic (Daniel Hepper, from IBM public-domain VGA fonts) | `8e279d2d864e79128e96188a6b9526cfa3fbfef9` | Public Domain | 8×8 bitmap font, vendored at `openui/font8x8_basic.h` with its original attribution header intact. |
| SDL2 (system/Homebrew `sdl2-compat`) | system | zlib-style (SDL licence) | Engine windowing/input, provided by the host platform; not vendored. |
| This repository's OpenUI client (`openui/`, `tests/`, `demo/`, `scripts/`) | — | GPL-3.0-or-later | Because it links into the GPL engine; see `LICENSE`. New code only — the demo program, theme, and copy are original. |

Notes:

- Visuals are original: the palette theme, chrome, and layout are
  this project's own terminal styling. No DOOM sprites, textures, or
  trademarked characters appear in the overlay; the underlying game
  frame is Freedoom's free data.
- The engine binary therefore carries Chocolate Doom's GPL terms;
  this repository's own files are offered under GPL-3.0-or-later for
  compatibility. The OpenUI specification documents in
  `build/openui-spec` remain under the upstream MIT licence.
