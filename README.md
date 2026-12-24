# MacX

A clean-room research emulator for the Xbox Series S on macOS 14+ (Apple Silicon). It runs
unencrypted homebrew x86-64 PE32+ executables. It contains no Microsoft code, keys or firmware, and
does not decrypt or load retail packages.

## Status

| Part | State |
| --- | --- |
| `core/common` | Guest address space (software MMU), logging |
| `core/cpu_x86` | Interpreter for integer x86-64 and SSE moves; decoder, disassembler, trace hook |
| `core/os_hle` | PE32+ loader, TEB/PEB, HLE dispatch, a small set of kernel32/ntdll functions, `XInputGetState` |
| `core/io_audio_input` | GameController to XInput/GameInput bridge; `AVAudioEngine` PCM sink |
| `core/gpu_dx12_metal` | Direct3D 12 style device, command lists, descriptor heaps and swap chain on Metal 3 |
| `app/macos_ui` | MacX.app: viewport, debug console, registers, run/pause/step/reset |

**Guest programs cannot draw or play sound yet.** The graphics layer is a C++ interface with
Direct3D 12 semantics and takes shaders as Metal source. The guest-facing COM interfaces and a DXIL
shader translator do not exist, and no guest audio API is connected. The app's Debug menu has
self-tests for both paths, which are host code and do not involve the guest.

Anything unsupported stops with a report: an unknown import or raw syscall raises
`UnimplementedSyscallException` with its arguments, and an unknown instruction stops the CPU with its
bytes. Not yet supported: SSE/AVX arithmetic, `cpuid`, bit-scan and bit-test instructions, threads,
exceptions, DLL loading, TLS callbacks.

## Build

Needs Xcode, CMake 3.24+ and Ninja (`brew install cmake ninja`).

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
open build/MacX.app
```

CMake builds Swift only with Ninja or Xcode (`-G Xcode`); other generators skip the app. The
portable core also builds on Linux, where `test_cpu_native` checks the interpreter against the host
x86-64 CPU.

## Run something

```sh
brew install llvm lld
export PATH="$(brew --prefix llvm)/bin:$(brew --prefix lld)/bin:$PATH"
samples/hello/build.sh build
build/macx-run --verbose build/hello.exe
```

`--trace` logs every instruction and `--max-instructions N` bounds the run. In the app, use
File → Load Homebrew PE32+ (.exe).

## Shader binding convention

Root parameter N is `[[buffer(N)]]`, vertex buffer slot S is `[[buffer(16 + S)]]`, and input element
N is `[[attribute(N)]]`. A descriptor table is an array of 24-byte entries (`DescriptorEntry` in
`core/gpu_dx12_metal/device.hpp`); `test_scene.cpp` shows the matching Metal declarations.

## Design notes

- **Guest addresses are not host addresses.** arm64 macOS reserves the low 4 GiB, uses 16 KiB pages
  and forbids RWX mappings without `MAP_JIT`, so permissions are enforced in software per 4 KiB
  guest page. Guest code is never mapped executable on the host.
- **HLE calls are backend-neutral.** Each import resolves to a slot in a reserved guest range; a
  backend calls the dispatcher when RIP enters it. A JIT needs only to honour the contract in
  `core/cpu_x86/cpu_backend.hpp`.
- **Command lists are planned before Metal sees them.** Recording validates state and groups draws
  into render passes, turning clears into load actions. That part is portable and tested on Linux;
  `metal_device.mm` only replays the result.
