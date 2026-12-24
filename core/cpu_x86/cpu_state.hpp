// Architectural state of one x86-64 guest thread.
#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace macx::cpu {

// Hardware encoding order, as used by ModRM, SIB and REX.
enum Gpr : uint8_t {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15,
};

namespace flags {
inline constexpr uint64_t CF = 1u << 0;
inline constexpr uint64_t PF = 1u << 2;
inline constexpr uint64_t AF = 1u << 4;
inline constexpr uint64_t ZF = 1u << 6;
inline constexpr uint64_t SF = 1u << 7;
inline constexpr uint64_t TF = 1u << 8;
inline constexpr uint64_t IF = 1u << 9;
inline constexpr uint64_t DF = 1u << 10;
inline constexpr uint64_t OF = 1u << 11;
inline constexpr uint64_t NT = 1u << 14;
inline constexpr uint64_t AC = 1u << 18;
inline constexpr uint64_t ID = 1u << 21;
inline constexpr uint64_t kAlwaysSet = 1u << 1;
inline constexpr uint64_t kArithmetic = CF | PF | AF | ZF | SF | OF;
} // namespace flags

struct alignas(16) Xmm {
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool operator==(const Xmm&) const = default;
};

struct CpuState {
    std::array<uint64_t, 16> gpr{};
    uint64_t rip = 0;
    uint64_t rflags = flags::kAlwaysSet | flags::IF;
    uint64_t fsBase = 0;
    uint64_t gsBase = 0; // Points at the TEB in 64-bit Windows user mode.
    std::array<Xmm, 16> xmm{};
    uint32_t mxcsr = 0x1F80; // Power-on default: all exceptions masked, round to nearest.

    bool flag(uint64_t mask) const { return (rflags & mask) != 0; }
    void setFlag(uint64_t mask, bool value) { rflags = value ? rflags | mask : rflags & ~mask; }

    bool operator==(const CpuState&) const = default;
};

// Multi-line register dump for crash reports and the register viewer.
std::string dumpRegisters(const CpuState& state);

} // namespace macx::cpu
