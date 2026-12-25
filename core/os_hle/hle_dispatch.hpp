// HLE dispatch table: binds guest imports to host implementations.
//
// Every distinct import gets a 16-byte slot in a reserved guest range, and its IAT entry points at
// that slot. The CPU backend hands control to the dispatcher when RIP enters the range, so the
// mechanism is independent of how guest code is executed.
#pragma once

#include "common/guest_memory.hpp"
#include "cpu_x86/cpu_backend.hpp"
#include "os_hle/pe_loader.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace macx::os {

// The guest reached an import, syscall or OS feature with no implementation. This is the explicit
// boundary of the HLE layer: nothing is ever silently faked.
class UnimplementedSyscallException : public std::runtime_error {
public:
    UnimplementedSyscallException(std::string function, std::array<uint64_t, 4> args,
                                  GuestAddr caller);
    explicit UnimplementedSyscallException(std::string feature);

    const std::string& function() const { return function_; }
    const std::array<uint64_t, 4>& args() const { return args_; } // RCX, RDX, R8, R9
    GuestAddr caller() const { return caller_; }

private:
    std::string function_;
    std::array<uint64_t, 4> args_{};
    GuestAddr caller_ = 0;
};

// One guest-to-host call, seen through the Microsoft x64 calling convention.
class HleCall {
public:
    HleCall(cpu::CpuState& cpu, GuestMemory& memory,
            std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now())
        : cpu_(cpu), memory_(memory), startedAt_(startedAt) {}

    uint64_t arg(size_t index) const;
    uint32_t arg32(size_t index) const { return static_cast<uint32_t>(arg(index)); }
    float argFloat(size_t index) const; // The first four are passed in XMM0 to XMM3.
    void setReturn(uint64_t value) { cpu_.gpr[cpu::RAX] = value; }

    cpu::CpuState& cpu() { return cpu_; }
    GuestMemory& memory() { return memory_; }

    // Calls guest code, such as a window procedure. It runs after the current function returns;
    // `then` runs once the guest code has returned, with its RAX, and completes the original call:
    // it sets the return value or calls guest code again. By then the argument registers are gone,
    // so `then` must capture the arguments it needs.
    using Continuation = std::function<void(HleCall&, uint64_t result)>;
    void callGuest(GuestAddr function, const std::array<uint64_t, 4>& args, Continuation then);

    // Leaves the call unfinished: the guest makes it again, from the same state, when it next runs.
    // Not for use after callGuest. See GuestProcess::block.
    void retryLater() { retry_ = true; }
    // When the guest first made this call, however often it has been retried.
    std::chrono::steady_clock::time_point startedAt() const { return startedAt_; }

    // Ends guest execution after this call instead of returning to the guest.
    void stop() { stopped_ = true; }
    bool stopped() const { return stopped_; }

private:
    friend class HleDispatcher;
    struct GuestCall {
        GuestAddr function;
        std::array<uint64_t, 4> args;
        Continuation then;
    };

    cpu::CpuState& cpu_;
    GuestMemory& memory_;
    std::chrono::steady_clock::time_point startedAt_;
    bool stopped_ = false;
    bool retry_ = false;
    std::optional<GuestCall> guestCall_;
};

using HleFunction = std::function<void(HleCall&)>;

class HleDispatcher {
public:
    explicit HleDispatcher(GuestMemory& memory);

    // Module names are case-insensitive. API-set and Xbox kernel names alias kernel32.dll.
    // Must precede the resolve() of the same function.
    void add(std::string_view module, std::string_view name, HleFunction function);

    // Returns the guest address for an import. Unimplemented functions resolve too, and throw
    // UnimplementedSyscallException if the guest calls them.
    // Logs a warning for unimplemented imports.
    GuestAddr resolve(const ImportRef& import);
    // The same for a function that is not an image import, such as a COM method. Does not warn.
    GuestAddr resolve(std::string_view module, std::string_view name);

    // Installs the host-call range and the syscall handler on a backend.
    void attach(cpu::ICpuBackend& backend);

    // The import a slot belongs to, for debuggers. Empty if the address is not a slot.
    std::string describe(GuestAddr address) const;

private:
    static constexpr GuestAddr kSlotBase = 0x7FF0'0000'0000;
    static constexpr uint64_t kSlotSize = 16;
    static constexpr uint64_t kMaxSlots = 65536;

    struct Slot {
        std::string name;
        HleFunction function; // Empty if unimplemented.
    };

    // A call waiting for guest code that it called.
    struct Suspended {
        std::string name;
        std::array<uint64_t, 4> args;
        GuestAddr returnAddress;
        GuestAddr rsp;         // At the entry of the suspended call.
        GuestAddr callbackRsp; // At the entry of the guest code.
        HleCall::Continuation then;
    };

    // A call to be retried. Recognized by where it is, as nothing else can run in between.
    struct Unfinished {
        GuestAddr rip;
        GuestAddr rsp;
        std::chrono::steady_clock::time_point startedAt;
    };

    cpu::HookAction invoke(cpu::CpuState& state, Suspended frame, const HleFunction& body);
    cpu::HookAction onGuestReturn(cpu::CpuState& state);
    GuestAddr slotFor(const std::string& key, const std::string& displayName);
    cpu::HookAction onHostCall(cpu::CpuState& state);
    [[noreturn]] void onSyscall(cpu::CpuState& state);

    GuestMemory& memory_;
    std::unordered_map<std::string, HleFunction> functions_;
    std::unordered_map<std::string, GuestAddr> addresses_;
    std::deque<Slot> slots_; // Not a vector: functions may add slots while one of them runs.
    GuestAddr guestReturn_ = 0; // The slot that guest code called by the host returns to.
    std::vector<Suspended> suspended_;
    std::optional<Unfinished> unfinished_;
};

} // namespace macx::os
