#!/bin/sh
# Builds hello.exe with LLVM (macOS: brew install llvm lld; put both bin directories on PATH).
# Usage: build.sh [output-directory]
set -eu
src=$(cd "$(dirname "$0")" && pwd)
out=${1:-.}
clang --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-stack-protector \
    -c "$src/hello.c" -o "$out/hello.obj"
lld-link /lib /machine:x64 "/def:$src/kernel32.def" "/out:$out/kernel32.lib"
lld-link /nologo /subsystem:console /entry:start /nodefaultlib \
    "$out/hello.obj" "$out/kernel32.lib" "/out:$out/hello.exe"
