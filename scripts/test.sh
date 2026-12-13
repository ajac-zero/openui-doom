#!/bin/sh
# Core tests + official OpenUI conformance fixtures (no engine needed).
set -eu
cd "$(dirname "$0")/.."
sh scripts/fetch-deps.sh >/dev/null
mkdir -p build/test
cc -std=c99 -Wall -Iopenui tests/test_ouil.c openui/ouil.c openui/ouil_render.c \
   -lm -o build/test/test_ouil
./build/test/test_ouil
cc -std=c99 -Wall -Iopenui tests/fixture_dump.c openui/ouil.c openui/ouil_render.c \
   -lm -o build/test/fixture_dump
python3 tests/run_fixtures.py build/openui-spec/spec/fixtures/1.0
