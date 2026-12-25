// One guest process: address space, CPU, HLE table, and the TEB, PEB and stack the image expects.
#pragma once

#include "common/guest_memory.hpp"
#include "cpu_x86/cpu_backend.hpp"
#include "os_hle/guest_heap.hpp"
#include "os_hle/hle_dispatch.hpp"
#include "os_hle/pe_loader.hpp"
#include "os_hle/sync.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace macx::os {

class GuestProcess {
public:
    using BackendFactory = std::function<std::unique_ptr<cpu::ICpuBackend>(GuestMemory&)>;
    using ConsoleSink = std::function<void(std::string_view)>;

    static constexpr uint32_t kProcessId = 0x1000;
    static constexpr uint32_t kThreadId = 0x1004;

    explicit GuestProcess(const BackendFactory& makeBackend = cpu::makeInterpreter);
    GuestProcess(const GuestProcess&) = delete;
    GuestProcess& operator=(const GuestProcess&) = delete;

    // Loads the main image and prepares the initial thread. Call once per process; to reset, make
    // a new GuestProcess.
    void load(const PeFile& file, const std::string& commandLine = {});

    // Runs until the guest exits, faults, hits a breakpoint or uses up its budget. Propagates
    // UnimplementedSyscallException with the CPU state at the offending call.
    cpu::StopInfo run(uint64_t maxInstructions = std::numeric_limits<uint64_t>::max());
    // The same, but also returns, with StopReason::Blocked, every few milliseconds that the guest
    // spends waiting.
    cpu::StopInfo runSlice(uint64_t maxInstructions) { return cpu_->run(state_, maxInstructions); }
    cpu::StopInfo step() { return cpu_->step(state_); }

    GuestMemory& memory() { return memory_; }
    cpu::ICpuBackend& backend() { return *cpu_; }
    cpu::CpuState& state() { return state_; }
    HleDispatcher& hle() { return hle_; }
    GuestHeap& heap() { return heap_; }
    const LoadedImage& image() const { return image_; }
    GuestAddr teb() const { return teb_; }
    GuestAddr peb() const { return peb_; }
    // What GetLastError returns. Needs a loaded image, whose thread it belongs to.
    void setLastError(uint32_t error);
    // For an HLE function that has to wait: sleeps for a moment, or until the wakeup is notified
    // after `epoch` or the deadline passes, and arranges for the function to be called again.
    void block(HleCall& call, uint64_t epoch,
               std::optional<std::chrono::steady_clock::time_point> deadline);
    const std::shared_ptr<Wakeup>& wakeup() const { return wakeup_; }
    EventTable& events() { return events_; }

    // Bases of live VirtualAlloc reservations.
    std::set<GuestAddr>& virtualAllocations() { return virtualAllocations_; }

    void exit(uint32_t code) { exitCode_ = code; }
    std::optional<uint32_t> exitCode() const { return exitCode_; }

    void setConsoleSink(ConsoleSink sink) { console_ = std::move(sink); }
    void writeConsole(std::string_view text) const {
        if (console_) {
            console_(text);
        }
    }

private:
    void createEnvironment(const std::string& commandLine);
    void createStaticTls();

    GuestMemory memory_;
    std::unique_ptr<cpu::ICpuBackend> cpu_;
    HleDispatcher hle_;
    GuestHeap heap_;
    cpu::CpuState state_;
    LoadedImage image_;
    GuestAddr teb_ = 0;
    GuestAddr peb_ = 0;
    std::shared_ptr<Wakeup> wakeup_ = std::make_shared<Wakeup>();
    EventTable events_{wakeup_};
    std::set<GuestAddr> virtualAllocations_;
    std::optional<uint32_t> exitCode_;
    ConsoleSink console_;
};

// Adds the implemented kernel32.dll and ntdll.dll functions to the process's dispatch table.
void registerWin32(GuestProcess& process);
// Adds events, waits and Sleep. Part of the above.
void registerSync(GuestProcess& process);

} // namespace macx::os
