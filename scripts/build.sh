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
mkdir -p "$SRC/src/openui"
cp openui/ouil.c openui/ouil.h openui/ouil_internal.h openui/ouil_render.c \
   openui/ouil_doom.c openui/ouil_doom.h openui/font8x8_basic.h \
   "$SRC/src/openui/"
git -C "$SRC" apply "$(pwd)/patches/chocolate-hooks.patch"

cmake -S "$SRC" -B build/choco-openui -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_SDL2_NET=OFF -DENABLE_SDL2_MIXER=OFF
cmake --build build/choco-openui -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
    --target chocolate-doom
echo "built: build/choco-openui/src/chocolate-doom"
