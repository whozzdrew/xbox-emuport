// Headless runner: loads a homebrew PE32+ executable and runs it on the interpreter.
// Guest console output goes to stdout; emulator logs, traces and crash reports go to stderr.
#ifdef MACX_HOST_DEVICES
#include "app/session/host_devices.hpp"
#endif
#include "common/log.hpp"
#include "cpu_x86/cpu_backend.hpp"
#include "cpu_x86/decoder.hpp"
#include "os_hle/guest_process.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <string>

using namespace macx;

namespace {

constexpr int kExitUsage = 64;
constexpr int kExitEmulatorStop = 70; // The guest did not reach a normal exit.

int usage() {
    std::fprintf(stderr, "usage: macx-run [--trace] [--verbose] [--max-instructions N] file.exe\n");
    return kExitUsage;
}

void reportState(os::GuestProcess& process) {
    const cpu::CpuState& state = process.state();
    std::fprintf(stderr, "%s\n", cpu::dumpRegisters(state).c_str());
    if (const std::string slot = process.hle().describe(state.rip); !slot.empty()) {
        std::fprintf(stderr, "at HLE import %s\n", slot.c_str());
        return;
    }
    try {
        cpu::DecodedInst inst;
        if (cpu::decode(process.memory(), state.rip, inst) == cpu::DecodeStatus::Ok) {
            std::fprintf(stderr, "%s\n", cpu::formatTraceLine(inst).c_str());
        }
    } catch (const GuestFault&) {
        std::fprintf(stderr, "rip points at memory that is not executable\n");
    }
}

} // namespace

int main(int argc, char** argv) {
    bool trace = false;
    bool verbose = false;
    uint64_t maxInstructions = std::numeric_limits<uint64_t>::max();
    std::string path;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--trace") {
            trace = true;
        } else if (arg == "--verbose") {
            verbose = true;
        } else if (arg == "--max-instructions" && i + 1 < argc) {
            char* end = nullptr;
            maxInstructions = std::strtoull(argv[++i], &end, 0);
            if (*end != '\0' || end == argv[i]) {
                return usage();
            }
        } else if (path.empty() && !arg.starts_with("--")) {
            path = arg;
        } else {
            return usage();
        }
    }
    if (path.empty()) {
        return usage();
    }

    setLogSink([verbose](LogChannel channel, LogLevel level, std::string_view message) {
        if (verbose || level >= LogLevel::Warning) {
            std::fprintf(stderr, "[%s/%s] %.*s\n", toString(channel), toString(level),
                         static_cast<int>(message.size()), message.data());
        }
    });

    os::GuestProcess process;
    process.setConsoleSink([](std::string_view text) {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fflush(stdout);
    });
    if (trace) {
        process.backend().setTraceHook([](const cpu::CpuState&, const cpu::DecodedInst& inst) {
            std::fprintf(stderr, "%s\n", cpu::formatTraceLine(inst).c_str());
        });
    }

#ifdef MACX_HOST_DEVICES
    // There is no window to show frames in, so they are rendered offscreen.
    app::addHostDevices(process, app::openMetalDevice(), gpu::createOffscreenLayer);
#endif

    try {
        process.load(os::PeFile::open(path));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "macx-run: cannot load %s: %s\n", path.c_str(), error.what());
        return kExitEmulatorStop;
    }
    try {
        const cpu::StopInfo stop = process.run(maxInstructions);
        if (const auto code = process.exitCode()) {
            if (verbose) {
                std::fprintf(stderr, "guest exited with code %u after %" PRIu64 " instructions\n",
                             *code, stop.instructions);
            }
            return static_cast<int>(*code & 0xFF);
        }
        std::fprintf(stderr, "macx-run: %s at 0x%" PRIx64 " after %" PRIu64 " instructions: %s\n",
                     cpu::toString(stop.reason), stop.rip, stop.instructions, stop.detail.c_str());
    } catch (const os::UnimplementedSyscallException&) {
        // Already logged, with its arguments, by the dispatcher.
        std::fprintf(stderr, "macx-run: stopped at an unimplemented guest call\n");
    }
    reportState(process);
    return kExitEmulatorStop;
}
