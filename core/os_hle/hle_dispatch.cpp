#include "os_hle/hle_dispatch.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <utility>

namespace macx::os {
namespace {

std::string canonicalModule(std::string_view module) {
    std::string out(module);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    if (out.find('.') == std::string::npos) {
        out += ".dll";
    }
    if (out == "kernelbase.dll" || out == "kernelx.dll" || out.starts_with("api-ms-win-core-")) {
        return "kernel32.dll";
    }
    return out;
}

std::string makeKey(std::string_view module, std::string_view name) {
    return canonicalModule(module) + "!" + std::string(name);
}

std::array<uint64_t, 4> registerArgs(const cpu::CpuState& state, cpu::Gpr first) {
    return {state.gpr[first], state.gpr[cpu::RDX], state.gpr[cpu::R8], state.gpr[cpu::R9]};
}

} // namespace

UnimplementedSyscallException::UnimplementedSyscallException(std::string function,
                                                             std::array<uint64_t, 4> args,
                                                             GuestAddr caller)
    : std::runtime_error(strf("unimplemented: %s(rcx=0x%" PRIx64 ", rdx=0x%" PRIx64
                              ", r8=0x%" PRIx64 ", r9=0x%" PRIx64 ") called from 0x%" PRIx64,
                              function.c_str(), args[0], args[1], args[2], args[3], caller)),
      function_(std::move(function)), args_(args), caller_(caller) {}

UnimplementedSyscallException::UnimplementedSyscallException(std::string feature)
    : std::runtime_error("unimplemented: " + feature), function_(std::move(feature)) {}

uint64_t HleCall::arg(size_t index) const {
    switch (index) {
    case 0: return cpu_.gpr[cpu::RCX];
    case 1: return cpu_.gpr[cpu::RDX];
    case 2: return cpu_.gpr[cpu::R8];
    case 3: return cpu_.gpr[cpu::R9];
    default:
        // [rsp] is the return address, followed by 32 bytes of home space for the first four.
        return memory_.read<uint64_t>(cpu_.gpr[cpu::RSP] + 8 + index * 8);
    }
}

float HleCall::argFloat(size_t index) const {
    const uint64_t raw = index < 4 ? cpu_.xmm[index].lo : arg(index);
    return std::bit_cast<float>(static_cast<uint32_t>(raw));
}

HleDispatcher::HleDispatcher(GuestMemory& memory) : memory_(memory) {
    // Readable so that guests can inspect import targets; filled with INT3 because no backend
    // executes these bytes while attached.
    if (!memory_.map(kSlotBase, kMaxSlots * kSlotSize, Prot::Read | Prot::Write, "hle-slots")) {
        throw std::runtime_error("HLE slot range is already mapped");
    }
    const std::vector<uint8_t> fill(kMaxSlots * kSlotSize, 0xCC);
    memory_.writeBytes(kSlotBase, fill.data(), fill.size());
    memory_.protect(kSlotBase, kMaxSlots * kSlotSize, Prot::Read | Prot::Exec);
    guestReturn_ = slotFor("macx!ReturnToHost", "macx!ReturnToHost");
}

void HleDispatcher::add(std::string_view module, std::string_view name, HleFunction function) {
    functions_[makeKey(module, name)] = std::move(function);
}

GuestAddr HleDispatcher::resolve(const ImportRef& import) {
    const std::string name =
        import.ordinal ? strf("#%u", static_cast<unsigned>(*import.ordinal)) : import.name;
    const std::string key = makeKey(import.module, name);
    if (!addresses_.contains(key) && !functions_.contains(key)) {
        log(LogChannel::Hle, LogLevel::Warning, "no implementation for " + import.displayName());
    }
    return slotFor(key, import.displayName());
}

GuestAddr HleDispatcher::resolve(std::string_view module, std::string_view name) {
    const std::string key = makeKey(module, name);
    return slotFor(key, key);
}

GuestAddr HleDispatcher::slotFor(const std::string& key, const std::string& displayName) {
    if (const auto known = addresses_.find(key); known != addresses_.end()) {
        return known->second;
    }
    if (slots_.size() == kMaxSlots) {
        throw std::runtime_error("too many distinct imports");
    }
    const auto function = functions_.find(key);
    const bool implemented = function != functions_.end();
    const GuestAddr address = kSlotBase + slots_.size() * kSlotSize;
    slots_.push_back({displayName, implemented ? function->second : HleFunction()});
    addresses_.emplace(key, address);
    return address;
}

void HleDispatcher::attach(cpu::ICpuBackend& backend) {
    backend.setHostCallRange(kSlotBase, kMaxSlots * kSlotSize,
                             [this](cpu::CpuState& state) { return onHostCall(state); });
    backend.setSyscallHandler(
        [this](cpu::CpuState& state) -> cpu::HookAction { onSyscall(state); });
}

std::string HleDispatcher::describe(GuestAddr address) const {
    const uint64_t index = (address - kSlotBase) / kSlotSize;
    return address >= kSlotBase && index < slots_.size() ? slots_[index].name : std::string();
}

void HleCall::callGuest(GuestAddr function, const std::array<uint64_t, 4>& args,
                        Continuation then) {
    guestCall_ = GuestCall{function, args, std::move(then)};
}

cpu::HookAction HleDispatcher::onHostCall(cpu::CpuState& state) {
    if (state.rip == guestReturn_) {
        return onGuestReturn(state);
    }
    const uint64_t offset = state.rip - kSlotBase;
    const uint64_t index = offset / kSlotSize;
    // Read first: a bad stack must fault before the call has side effects.
    const auto returnAddress = memory_.read<uint64_t>(state.gpr[cpu::RSP]);
    const auto args = registerArgs(state, cpu::RCX);
    if (offset % kSlotSize != 0 || index >= slots_.size()) {
        UnimplementedSyscallException error(strf("jump to unassigned HLE slot 0x%" PRIx64,
                                                 state.rip), args, returnAddress);
        log(LogChannel::Hle, LogLevel::Error, error.what());
        throw error;
    }
    const Slot& slot = slots_[index];
    if (!slot.function) {
        UnimplementedSyscallException error(slot.name, args, returnAddress);
        log(LogChannel::Hle, LogLevel::Error, error.what());
        throw error;
    }

    return invoke(state, {slot.name, args, returnAddress, state.gpr[cpu::RSP], 0, {}},
                  slot.function);
}

cpu::HookAction HleDispatcher::invoke(cpu::CpuState& state, Suspended frame,
                                      const HleFunction& body) {
    const auto previous = std::exchange(unfinished_, std::nullopt);
    const bool retried =
        previous && previous->rip == state.rip && previous->rsp == state.gpr[cpu::RSP];
    HleCall call(state, memory_, retried ? previous->startedAt : std::chrono::steady_clock::now());
    try {
        body(call);
    } catch (const UnimplementedSyscallException& feature) {
        // An implemented function hit a case it does not cover: report it with the call's details.
        UnimplementedSyscallException error(frame.name + " [" + feature.function() + "]",
                                            frame.args, frame.returnAddress);
        log(LogChannel::Hle, LogLevel::Error, error.what());
        throw error;
    }
    if (call.retry_) {
        unfinished_ = {state.rip, state.gpr[cpu::RSP], call.startedAt()};
        return cpu::HookAction::Block;
    }
    if (call.guestCall_) {
        // Below the suspended call's return address: 32 bytes of home space, the callee's return
        // address, and padding that keeps RSP + 8 a multiple of 16.
        HleCall::GuestCall& target = *call.guestCall_;
        frame.callbackRsp = frame.rsp - 0x30;
        memory_.write<uint64_t>(frame.callbackRsp, guestReturn_);
        state.gpr[cpu::RCX] = target.args[0];
        state.gpr[cpu::RDX] = target.args[1];
        state.gpr[cpu::R8] = target.args[2];
        state.gpr[cpu::R9] = target.args[3];
        state.gpr[cpu::RSP] = frame.callbackRsp;
        state.rip = target.function;
        frame.then = std::move(target.then);
        suspended_.push_back(std::move(frame));
        return cpu::HookAction::Continue;
    }
    log(LogChannel::Hle, LogLevel::Debug,
        strf("%s(0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ") -> 0x%" PRIx64,
             frame.name.c_str(), frame.args[0], frame.args[1], frame.args[2], frame.args[3],
             state.gpr[cpu::RAX]));
    if (call.stopped()) {
        return cpu::HookAction::Stop;
    }
    state.gpr[cpu::RSP] = frame.rsp + 8;
    state.rip = frame.returnAddress;
    return cpu::HookAction::Continue;
}

cpu::HookAction HleDispatcher::onGuestReturn(cpu::CpuState& state) {
    // Guest code may have jumped out of inner callbacks with longjmp. Those never return.
    while (!suspended_.empty() && suspended_.back().callbackRsp + 8 < state.gpr[cpu::RSP]) {
        suspended_.pop_back();
    }
    if (suspended_.empty() || suspended_.back().callbackRsp + 8 != state.gpr[cpu::RSP]) {
        UnimplementedSyscallException error("return to the host from a call it did not make");
        log(LogChannel::Hle, LogLevel::Error, error.what());
        throw error;
    }
    Suspended frame = std::move(suspended_.back());
    suspended_.pop_back();
    const auto then = std::move(frame.then);
    const uint64_t result = state.gpr[cpu::RAX];
    return invoke(state, std::move(frame), [&](HleCall& call) { then(call, result); });
}

void HleDispatcher::onSyscall(cpu::CpuState& state) {
    // NT system service numbers are private and change between builds, so code that issues them
    // directly instead of going through ntdll has no stable meaning to implement. SYSCALL
    // overwrites RCX, so the first argument is passed in R10.
    UnimplementedSyscallException error(
        strf("raw syscall #0x%" PRIx64 " (first argument from r10)", state.gpr[cpu::RAX]),
        registerArgs(state, cpu::R10), state.gpr[cpu::RCX]);
    log(LogChannel::Hle, LogLevel::Error, error.what());
    throw error;
}

} // namespace macx::os
