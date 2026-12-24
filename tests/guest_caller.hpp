// Calls guest-visible functions as compiled guest code would: through their guest address, with the
// Microsoft x64 calling convention, on the interpreter.
#pragma once

#include "os_hle/guest_process.hpp"

#include <bit>
#include <concepts>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

namespace macx::test {

class GuestCaller {
public:
    struct Arg {
        uint64_t raw = 0;
        bool isFloat = false;
        template <std::integral T>
        Arg(T value) : raw(static_cast<uint64_t>(value)) {}
        Arg(float value) : raw(std::bit_cast<uint32_t>(value)), isFloat(true) {}
    };

    explicit GuestCaller(os::GuestProcess& process) : process_(process) {
        process.hle().add("test.dll", "return", [](os::HleCall& call) { call.stop(); });
        returnAddress_ = process.hle().resolve("test.dll", "return");
        stack_ = memory().allocate(kStackSize, Prot::Read | Prot::Write, "test-stack");
        scratch_ = memory().allocate(kScratchSize, Prot::Read | Prot::Write, "test-scratch");
    }

    GuestMemory& memory() { return process_.memory(); }

    // Returns RAX. Throws std::runtime_error if the call faults, and lets
    // UnimplementedSyscallException through.
    uint64_t call(GuestAddr function, std::initializer_list<Arg> args) {
        static constexpr cpu::Gpr kRegisters[4] = {cpu::RCX, cpu::RDX, cpu::R8, cpu::R9};
        cpu::CpuState& state = process_.state();
        const GuestAddr rsp = stack_ + kStackSize - 0x1008; // As after CALL: 8 modulo 16.
        // Fill the registers that the callee must not depend on, such as a float's integer twin.
        for (size_t i = 0; i < 4; ++i) {
            state.gpr[kRegisters[i]] = 0xBAD0BAD0BAD0BAD0;
            state.xmm[i].lo = 0xBAD0BAD0BAD0BAD0;
        }
        size_t index = 0;
        for (const Arg& arg : args) {
            if (index >= 4) {
                memory().write<uint64_t>(rsp + 8 + index * 8, arg.raw);
            } else if (arg.isFloat) {
                state.xmm[index].lo = arg.raw;
            } else {
                state.gpr[kRegisters[index]] = arg.raw;
            }
            ++index;
        }
        memory().write<uint64_t>(rsp, returnAddress_);
        state.gpr[cpu::RSP] = rsp;
        state.rip = function;
        const cpu::StopInfo stop = process_.run(4096);
        if (stop.reason != cpu::StopReason::HookStopped) {
            throw std::runtime_error("guest call stopped: " + stop.detail);
        }
        return state.gpr[cpu::RAX];
    }
    uint32_t import(std::string_view module, std::string_view name,
                    std::initializer_list<Arg> args) {
        return static_cast<uint32_t>(call(process_.hle().resolve(module, name), args));
    }

    // A method by its position in the object's vtable. `args` starts with `this`.
    uint64_t method(size_t slot, std::initializer_list<Arg> args) {
        const auto vtable = memory().read<GuestAddr>(args.begin()->raw);
        return call(memory().read<GuestAddr>(vtable + slot * 8), args);
    }
    uint32_t hresult(size_t slot, std::initializer_list<Arg> args) {
        return static_cast<uint32_t>(method(slot, args));
    }
    uint32_t release(GuestAddr object) { return hresult(2, {object}); }

    // Copies a value into guest memory that lives as long as the process.
    template <typename T>
    GuestAddr put(const T& value) {
        const GuestAddr address = reserve(sizeof(T));
        memory().write(address, value);
        return address;
    }
    GuestAddr reserve(size_t size) {
        if (size > kScratchSize - used_) {
            throw std::runtime_error("out of test scratch memory");
        }
        const GuestAddr address = scratch_ + used_;
        used_ += (size + 15) & ~size_t{15};
        return address;
    }

private:
    static constexpr uint64_t kStackSize = 0x10000;
    static constexpr uint64_t kScratchSize = 0x100000;

    os::GuestProcess& process_;
    GuestAddr returnAddress_ = 0;
    GuestAddr stack_ = 0;
    GuestAddr scratch_ = 0;
    size_t used_ = 0;
};

} // namespace macx::test
