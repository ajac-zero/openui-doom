#!/bin/sh
# Reproducible engine build: fresh pinned Chocolate Doom + OpenUI hooks
# patch + this repo's openui/ sources copied in, then CMake.
# SDL2_mixer/SDL2_net are disabled (this demo needs no audio/network);
# only the system SDL2 (sdl2-compat on Homebrew) is used.
set -eu
cd "$(dirname "$0")/.."
sh scripts/fetch-deps.sh

SRC=build/chocolate-doom
# clean any previous OpenUI application, then re-apply from scratch
git -C "$SRC" reset --hard HEAD >/dev/null
rm -rf "$SRC/src/openui"
rm -f "$SRC/src/doom/ouil_game.c" "$SRC/src/doom/ouil_game.h"
mkdir -p "$SRC/src/openui"
cp openui/ouil.c openui/ouil.h openui/ouil_internal.h openui/ouil_render.c \
   openui/ouil_doom.c openui/ouil_doom.h openui/ouil_game.h \
   openui/font8x8_basic.h openui/font5x7_basic.h \
   "$SRC/src/openui/"
# Milestone 2 engine bridge: compiled inside the `doom` library
# (src/doom/CMakeLists.txt gains it via the hooks patch) with
# direct access to the engine headers/globals.
cp openui/ouil_game.c openui/ouil_game.h "$SRC/src/doom/"
git -C "$SRC" apply "$(pwd)/patches/chocolate-hooks.patch"

cmake -S "$SRC" -B build/choco-openui -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_SDL2_NET=OFF -DENABLE_SDL2_MIXER=OFF
cmake --build build/choco-openui -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
    --target chocolate-doom
echo "built: build/choco-openui/src/chocolate-doom"
