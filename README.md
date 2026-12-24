# MacX

A clean-room research emulator for the Xbox Series S on macOS 14+ (Apple Silicon). It runs
unencrypted homebrew x86-64 PE32+ executables. It contains no Microsoft code, keys or firmware, and
does not decrypt or load retail packages.

## Status

| Part | State |
| --- | --- |
| `core/common` | Guest address space (software MMU), logging |
| `core/cpu_x86` | Interpreter for integer x86-64 and SSE moves; decoder, disassembler, trace hook |
| `core/os_hle` | PE32+ loader, TEB/PEB, HLE dispatch, a small set of kernel32/ntdll functions |
| `core/io_audio_input` | GameController to XInput/GameInput bridge. Audio not started |
| `core/gpu_dx12_metal`, `app/macos_ui` | Not started |

Anything unsupported stops with a report: an unknown import or raw syscall raises
`UnimplementedSyscallException` with its arguments, and an unknown instruction stops the CPU with its
bytes. Not yet supported: SSE/AVX arithmetic, `cpuid`, bit-scan and bit-test instructions, threads,
exceptions, DLL loading, TLS callbacks.

## Build

Needs CMake 3.24+ and the Xcode command line tools.

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

For an Xcode project (needs full Xcode), configure with `cmake -S . -B build-xcode -G Xcode`. The
portable core also builds on Linux, where `test_cpu_native` checks the interpreter against the host
x86-64 CPU.

## Run something

```sh
brew install llvm lld
export PATH="$(brew --prefix llvm)/bin:$(brew --prefix lld)/bin:$PATH"
samples/hello/build.sh build
build/macx-run --verbose build/hello.exe
```

`--trace` logs every instruction and `--max-instructions N` bounds the run.

## Design notes

- **Guest addresses are not host addresses.** arm64 macOS reserves the low 4 GiB, uses 16 KiB pages
  and forbids RWX mappings without `MAP_JIT`, so permissions are enforced in software per 4 KiB
  guest page. Guest code is never mapped executable on the host.
- **HLE calls are backend-neutral.** Each import resolves to a slot in a reserved guest range; a
  backend calls the dispatcher when RIP enters it. A JIT needs only to honour the contract in
  `core/cpu_x86/cpu_backend.hpp`.
