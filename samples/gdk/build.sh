#!/bin/sh
# Builds the Direct3D 12, DXGI and XAudio2 samples with the public mingw-w64 headers
# (macOS: brew install mingw-w64; Debian and Ubuntu: apt install g++-mingw-w64-x86-64).
# Usage: build.sh [output-directory]
set -eu
src=$(cd "$(dirname "$0")" && pwd)
out=${1:-.}
build() { # name, libraries...
    name=$1
    shift
    # No C runtime: its startup code needs more of Windows than the emulator has. No vectorized
    # loops: the interpreter does not implement SSE arithmetic.
    x86_64-w64-mingw32-g++ -std=c++20 -O2 -fno-tree-vectorize -Wall -Wextra -Werror -fno-exceptions \
        -fno-rtti -fno-asynchronous-unwind-tables -mno-stack-arg-probe -nostdlib -Wl,-e,start \
        "$src/$name.cpp" -o "$out/$name.exe" "$@" -lkernel32
}
build d3d12_clear -ld3d12
build dxgi_window -ld3d12 -ldxgi -luser32
build window_input -luser32
build xaudio2_tone -lxaudio2_8
