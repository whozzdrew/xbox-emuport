# MacX

A clean-room research emulator for the Xbox Series S on macOS 14+ (Apple Silicon). It runs
unencrypted homebrew x86-64 PE32+ executables. It contains no Microsoft code, keys or firmware, and
does not decrypt or load retail packages.

## Status

| Part | State |
| --- | --- |
| `core/common` | Guest address space (software MMU), logging |
| `core/cpu_x86` | Interpreter for integer x86-64 and SSE moves; decoder, disassembler, trace hook |
| `core/os_hle` | PE32+ loader, TEB/PEB, HLE dispatch, a small set of kernel32/ntdll functions, `XInputGetState`, `user32.dll` windows and messages, XAudio2, COM objects |
| `core/io_audio_input` | GameController to XInput/GameInput bridge; PCM mixer; `AVAudioEngine` sink |
| `core/gpu_dx12_metal` | `d3d12.dll` and `dxgi.dll` COM interfaces over a Direct3D 12 style device, command lists, descriptor heaps and swap chain on Metal 3 |
| `app/macos_ui` | MacX.app: viewport, debug console, registers, run/pause/step/reset |

**Guest programs can open a window, clear and copy to it with the GPU, and play sound. They
receive keyboard, mouse and controller input. They cannot draw triangles yet.**

- Direct3D 12: devices, direct/compute/copy queues, command lists, buffers and 2D textures, clears,
  copies, barriers, fences, descriptor heaps and root signatures. `CreateGraphicsPipelineState`
  parses the shader containers and then stops, because nothing translates DXIL or DXBC to Metal:
  `IShaderTranslator` in `core/gpu_dx12_metal/shader_translator.hpp` is where that will go. Compute,
  unordered access, multisampling, queries and bundles are not implemented.
- DXGI: factories, the adapter, and flip-model swap chains for a window, shown in the viewport.
  Presents always wait for vsync. Only one swap chain can be on screen, and exclusive fullscreen,
  HDR and frame latency waitable objects are not implemented.
- Windows: classes, window procedures and the message loop. Windows have no frame. The viewport
  sends them keyboard and mouse messages, including typed characters, double-clicks and the wheel.
  Key positions map as on a US keyboard. `GetAsyncKeyState`, `GetCursorPos`, `SetCapture`, raw
  input and cursor shapes are not implemented.
- Events: `CreateEvent`, `SetEvent`, `ResetEvent`, waiting for one or several, and fences that set
  them. There are no other objects to wait for. A wait that could never end stops with a report.
- XAudio2: PCM source voices (8 to 32-bit and float, mono or stereo) with loops, volume and
  frequency ratio. Voice callbacks, submix voices, effects and compressed formats are not
  implemented.

The app's Debug menu has self-tests for graphics and audio. They are host code and do not involve
the guest.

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

`samples/gdk` has Direct3D 12, DXGI and XAudio2 programs, written against the public mingw-w64 headers:

```sh
brew install mingw-w64
samples/gdk/build.sh build
build/macx-run build/d3d12_clear.exe
build/macx-run build/dxgi_window.exe
build/macx-run build/xaudio2_tone.exe
```

`macx-run` gives guests the GPU and the audio output on macOS only. It has no window, so load
`dxgi_window.exe` in MacX.app to see it, and `window_input.exe` there to send it input: click the
viewport, press keys and read the console. `--trace` logs every instruction and
`--max-instructions N` bounds the run. In the app, use File → Load Homebrew PE32+ (.exe).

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
- **Guest COM objects are host objects behind guest vtables.** Vtable entries are HLE slots like
  imports, and reference counts live on the host. `test_samples` runs programs compiled from the
  mingw-w64 headers, which checks the vtable order and structure layouts independently.
- **The host can call guest code.** Window procedures run on the interpreter like any other guest
  code, on the stack of the call that needs them, so pausing and stepping work inside them.
- **`Map` does not copy.** The guest's page table points at the Metal buffer itself.
- **Command lists are planned before Metal sees them.** Recording validates state and groups draws
  into render passes, turning clears into load actions. That part is portable and tested on Linux;
  `metal_device.mm` only replays the result.
