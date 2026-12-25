// Interface between the emulator and an execution engine (interpreter today, ARM64 JIT later).
#pragma once

#include "common/guest_memory.hpp"
#include "cpu_x86/cpu_state.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>

namespace macx::cpu {

struct DecodedInst;

enum class StopReason {
    None,                     // Still running (only returned by step()).
    InstructionLimit,         // The instruction budget was used up.
    StopRequested,            // requestStop() was called.
    HookStopped,              // A host-call or syscall handler asked to stop.
    Blocked,                  // A host call is waiting. RIP is still there: run again to retry it.
    Breakpoint,               // INT3. RIP is past it, so running again resumes.
    SoftwareInterrupt,        // INT n. RIP is past it.
    Syscall,                  // SYSCALL with no handler installed. RIP is at the instruction.
    MemoryFault,              // #PF
    GeneralProtection,        // #GP
    DivideError,              // #DE
    InvalidOpcode,            // #UD
    UnimplementedInstruction, // Valid (or possibly valid) x86-64 this backend does not support.
};
const char* toString(StopReason reason);

struct StopInfo {
    StopReason reason = StopReason::None;
    uint64_t rip = 0;            // Address of the instruction that caused the stop.
    uint64_t instructions = 0;   // Instructions retired by this call.
    GuestAddr faultAddress = 0;  // MemoryFault only.
    uint8_t vector = 0;          // SoftwareInterrupt only.
    std::string detail;
};

enum class HookAction {
    Continue,
    Stop,  // StopReason::HookStopped
    Block, // StopReason::Blocked. For host calls only. The handler must leave the state alone.
};

// Called before each instruction executes, with the state it will execute against.
using TraceHook = std::function<void(const CpuState&, const DecodedInst&)>;
// Called on SYSCALL with RCX and R11 already loaded as the instruction specifies.
using SyscallHandler = std::function<HookAction(CpuState&)>;
// Called instead of fetching when RIP enters the host-call range. Must update RIP.
using HostCallHandler = std::function<HookAction(CpuState&)>;

// Contract for every backend:
//   * A faulting instruction leaves the state as it was before it, with RIP at the instruction.
//     (An interrupted REP string instruction keeps its completed iterations, as on hardware.)
//   * Exceptions thrown by handlers propagate out of run()/step() with that same guarantee,
//     except GuestFault, which is reported as StopReason::MemoryFault.
class ICpuBackend {
public:
    virtual ~ICpuBackend() = default;

    virtual const char* name() const = 0;
    virtual StopInfo run(CpuState& state,
                         uint64_t maxInstructions = std::numeric_limits<uint64_t>::max()) = 0;
    virtual StopInfo step(CpuState& state) = 0;

    // Makes the current run(), or the next one if none is active, return. Callable from any thread.
    virtual void requestStop() = 0;

    virtual void setTraceHook(TraceHook hook) = 0;
    virtual void setSyscallHandler(SyscallHandler handler) = 0;
    virtual void setHostCallRange(GuestAddr base, uint64_t size, HostCallHandler handler) = 0;
};

std::unique_ptr<ICpuBackend> makeInterpreter(GuestMemory& memory);

} // namespace macx::cpu
