#!/bin/sh
# Fetch pinned dependencies into build/ (nothing is installed system-wide).
#   Chocolate Doom 3.1.1   GPL-3.0-or-later  (engine; hooks patch applied at build)
#   Freedoom 0.9           BSD-3-Clause      (free IWAD data; release zip)
#   thesysdev/openui spec  MIT               (conformance fixtures only)
#   font8x8_basic          Public Domain     (already vendored in openui/)
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/wads

CHOCOLATE_COMMIT=410d96855b5df5410ff591a90efeafa889119224
OPENUI_COMMIT=d347e541969ff2757e9f699977e5177bbfa3eb97
FREEDOOM_ZIP_SHA256=959695b428992feea180942e510e7a6f0109cc7fd47b0d5293d2dbce951743b6

if [ ! -d build/chocolate-doom ]; then
    git clone --depth 1 --branch chocolate-doom-3.1.1 \
        https://github.com/chocolate-doom/chocolate-doom.git \
        build/chocolate-doom
fi
actual=$(git -C build/chocolate-doom rev-parse HEAD)
[ "$actual" = "$CHOCOLATE_COMMIT" ] || {
    echo "chocolate-doom at $actual, expected $CHOCOLATE_COMMIT" >&2; exit 1; }

if [ ! -d build/openui-spec ]; then
    git clone --depth 1 https://github.com/thesysdev/openui.git \
        build/openui-spec
fi
actual=$(git -C build/openui-spec rev-parse HEAD)
[ "$actual" = "$OPENUI_COMMIT" ] || {
    echo "openui spec at $actual, expected $OPENUI_COMMIT" >&2; exit 1; }

if [ ! -f build/wads/freedoom-0.9.zip ]; then
    curl -sL -o build/wads/freedoom-0.9.zip \
        https://github.com/freedoom/freedoom/releases/download/v0.9/freedoom-0.9.zip
fi
echo "$FREEDOOM_ZIP_SHA256  build/wads/freedoom-0.9.zip" | shasum -a 256 -c -
if [ ! -f build/wads/freedoom-0.9/freedoom1.wad ]; then
    (cd build/wads && unzip -o -q freedoom-0.9.zip)
fi
echo "dependencies ready (pinned, checksums verified where applicable)"
