#!/bin/sh
# Builds the Direct3D 12 and XAudio2 samples with the public mingw-w64 headers
# (macOS: brew install mingw-w64; Debian and Ubuntu: apt install g++-mingw-w64-x86-64).
# Usage: build.sh [output-directory]
set -eu
src=$(cd "$(dirname "$0")" && pwd)
out=${1:-.}
build() {
    # No C runtime: its startup code needs more of Windows than the emulator has. No vectorized
    # loops: the interpreter does not implement SSE arithmetic.
    x86_64-w64-mingw32-g++ -std=c++20 -O2 -fno-tree-vectorize -Wall -Wextra -Werror -fno-exceptions \
        -fno-rtti -fno-asynchronous-unwind-tables -mno-stack-arg-probe -nostdlib -Wl,-e,start \
        "$src/$1.cpp" -o "$out/$1.exe" "$2" -lkernel32
}
build d3d12_clear -ld3d12
build xaudio2_tone -lxaudio2_8
