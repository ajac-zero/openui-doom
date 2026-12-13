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
# adapter input-handoff regression tests (stubbed engine boundary)
mkdir -p build/test-adapter
cp openui/ouil_doom.c build/test-adapter/ouil_doom.c
python3 -c "
s = open('build/test-adapter/ouil_doom.c').read()
s = s.replace('../m_argv.h', 'm_argv.h')
open('build/test-adapter/ouil_doom.c', 'w').write(s)"
cat > build/test-adapter/m_argv.h <<'EOF2'
#ifndef M_ARGV_H
#define M_ARGV_H
extern int myargc;
extern char **myargv;
int M_CheckParm(const char *check);
int M_CheckParmWithArgs(const char *check, int num_args);
#endif
EOF2
SDL2_CFLAGS=$(sdl2-config --cflags 2>/dev/null || echo "-I/opt/homebrew/include/SDL2")
cc -std=c99 -Wall -Ibuild/test-adapter -Iopenui $SDL2_CFLAGS \
   -DOUIL_GAME_DETECTOR_ONLY \
   tests/test_adapter.c openui/ouil_game.c \
   openui/ouil.c openui/ouil_render.c -lm -o build/test-adapter/test_adapter
./build/test-adapter/test_adapter 2>/dev/null
# iris voice intent/OpenUI generation tests (stdlib only, offline)
python3 tests/test_voice.py
