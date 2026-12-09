#!/usr/bin/env bash
# Builds Quiver. Needs clang plus the llvm-mingw sysroot (https://github.com/mstorsjo/llvm-mingw).
# Override with CLANG=..., MINGW=... if yours are elsewhere.
set -euo pipefail
cd "$(dirname "$0")"

MINGW=${MINGW:-$HOME/tools/llvm-mingw-20261117-ucrt-x86_64}
CLANG=${CLANG:-$MINGW/bin/clang.exe}
CLANG_INC=$(ls -d "$(dirname "$CLANG")"/../lib/clang/*/include | tail -1)
RESDIR=$(ls -d "$MINGW"/lib/clang/* | tail -1)

TARGET=(--target=x86_64-w64-windows-gnu -nostdinc -isystem "$CLANG_INC" -isystem "$MINGW/include")
CFLAGS=(-std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
        -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -Isrc)
LDFLAGS=(-fuse-ld=lld -rtlib=compiler-rt -resource-dir="$RESDIR" -L"$MINGW/x86_64-w64-mingw32/lib" -static)
LIBS=(-lwinhttp -lshell32 -lole32 -luuid -ladvapi32)

ENGINE=(src/engine.c)
mkdir -p build
what=${1:-all}
if [[ $what == all || $what == cli ]]; then
  "$CLANG" "${TARGET[@]}" "${CFLAGS[@]}" -municode "${ENGINE[@]}" src/cli.c \
    "${LDFLAGS[@]}" -o build/quiver-cli.exe "${LIBS[@]}" -s
  echo "built build/quiver-cli.exe"
fi
if [[ $what == all || $what == ui ]]; then
  # The engine is C; the window is C++ (Direct2D/DirectWrite are COM interfaces).
  "$CLANG" "${TARGET[@]}" "${CFLAGS[@]}" -c src/engine.c -o build/engine.o
  "$MINGW/bin/x86_64-w64-mingw32-windres" -I res res/quiver.rc -O coff -o build/quiver.res.o
  "$MINGW/bin/clang++.exe" --target=x86_64-w64-windows-gnu -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter     -Wno-missing-field-initializers -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -Isrc -municode -mwindows     src/ui.cpp build/engine.o build/quiver.res.o -fuse-ld=lld -static -o build/quiver.exe     -lwinhttp -ld2d1 -ldwrite -lwindowscodecs -ldwmapi -lshell32 -lole32 -luuid -ladvapi32 -luser32 -lgdi32 -s
  echo "built build/quiver.exe"
fi
