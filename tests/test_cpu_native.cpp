// Differential test: runs register-only instructions on the host x86-64 CPU and the interpreter
// from identical states, and compares every register and every architecturally defined flag.
#include "cpu_x86/cpu_backend.hpp"
#include "cpu_x86/decoder.hpp"
#include "tests/check.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <random>
#include <string>
#include <sys/mman.h>
#include <vector>

using namespace macx;
using namespace macx::cpu;

namespace {

struct NativeState {
    uint64_t regs[8]; // rax, rcx, rdx, rbx, rsi, rdi, r8, r9
    uint64_t rflags;
};
constexpr Gpr kRegs[8] = {RAX, RCX, RDX, RBX, RSI, RDI, R8, R9};

// Loads the state, calls the code, stores the state. The callee touches only listed registers.
void runNative(NativeState& state, const void* code) {
    __asm__ volatile(
        "push %%rbp\n\t"
        "sub $136, %%rsp\n\t" // Step over the red zone; keeps the pushes below balanced.
        "push %[state]\n\t"
        "mov %[code], %%r11\n\t"
        "mov %[state], %%r10\n\t"
        "pushq 64(%%r10)\n\t"
        "mov 0(%%r10), %%rax\n\t"
        "mov 8(%%r10), %%rcx\n\t"
        "mov 16(%%r10), %%rdx\n\t"
        "mov 24(%%r10), %%rbx\n\t"
        "mov 32(%%r10), %%rsi\n\t"
        "mov 40(%%r10), %%rdi\n\t"
        "mov 48(%%r10), %%r8\n\t"
        "mov 56(%%r10), %%r9\n\t"
        "popfq\n\t"
        "call *%%r11\n\t"
        "pushfq\n\t"
        "mov 8(%%rsp), %%r10\n\t"
        "mov %%rax, 0(%%r10)\n\t"
        "mov %%rcx, 8(%%r10)\n\t"
        "mov %%rdx, 16(%%r10)\n\t"
        "mov %%rbx, 24(%%r10)\n\t"
        "mov %%rsi, 32(%%r10)\n\t"
        "mov %%rdi, 40(%%r10)\n\t"
        "mov %%r8, 48(%%r10)\n\t"
        "mov %%r9, 56(%%r10)\n\t"
        "popq 64(%%r10)\n\t"
        "add $8, %%rsp\n\t"
        "add $136, %%rsp\n\t"
        "pop %%rbp\n\t"
        "cld"
        :
        : [state] "r"(&state), [code] "r"(code)
        : "rax", "rcx", "rdx", "rbx", "rsi", "rdi", "r8", "r9", "r10", "r11", "cc", "memory");
}

uint64_t undefinedFlags(const DecodedInst& inst, uint64_t count) {
    using namespace flags;
    const unsigned bits = inst.ops[0].size * 8u;
    switch (inst.mnemonic) {
    case Mnemonic::And: case Mnemonic::Or: case Mnemonic::Xor: case Mnemonic::Test:
        return AF;
    case Mnemonic::Mul: case Mnemonic::Imul:
        return ZF | SF | PF | AF;
    case Mnemonic::Div: case Mnemonic::Idiv:
        return kArithmetic;
    case Mnemonic::Shl: case Mnemonic::Shr: case Mnemonic::Sar: case Mnemonic::Rol:
    case Mnemonic::Ror: case Mnemonic::Rcl: case Mnemonic::Rcr: {
        const uint64_t masked = count & (bits == 64 ? 0x3F : 0x1F);
        if (masked == 0) {
            return 0;
        }
        const bool rotate = inst.mnemonic == Mnemonic::Rol || inst.mnemonic == Mnemonic::Ror ||
                            inst.mnemonic == Mnemonic::Rcl || inst.mnemonic == Mnemonic::Rcr;
        return (rotate ? 0 : AF) | (masked != 1 ? OF : 0) | (!rotate && masked >= bits ? CF : 0);
    }
    default:
        return 0;
    }
}

} // namespace

int main() {
    constexpr GuestAddr kCode = 0x400000;
    GuestMemory memory;
    memory.map(kCode, 0x1000, Prot::Read | Prot::Write | Prot::Exec, "code");
    const auto cpu = makeInterpreter(memory);
    auto* native = static_cast<uint8_t*>(::mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                                MAP_PRIVATE | MAP_ANON, -1, 0));
    if (native == MAP_FAILED) {
        std::perror("mmap");
        return 1;
    }

    // Opcode templates: ModRM is appended, and `imm` bytes of immediate after it.
    struct Template {
        std::vector<uint8_t> opcode;
        int regField; // -1: any register; otherwise the opcode extension.
        int imm;      // -1: operand-size immediate (at most 4 bytes).
        bool modrm = true;
    };
    std::vector<Template> templates;
    for (uint8_t op = 0; op < 8; ++op) {
        const auto base = static_cast<uint8_t>(op * 8);
        for (uint8_t form = 0; form < 4; ++form) {
            templates.push_back({{static_cast<uint8_t>(base + form)}, -1, 0});
        }
        templates.push_back({{0x80}, op, 1});
        templates.push_back({{0x81}, op, -1});
        templates.push_back({{0x83}, op, 1});
        for (const uint8_t shift : std::initializer_list<uint8_t>{0xC0, 0xC1}) {
            templates.push_back({{shift}, op, 1});
        }
        for (const uint8_t shift : std::initializer_list<uint8_t>{0xD0, 0xD1, 0xD2, 0xD3}) {
            templates.push_back({{shift}, op, 0});
        }
        templates.push_back({{0xF6}, op, op < 2 ? 1 : 0});
        templates.push_back({{0xF7}, op, op < 2 ? -1 : 0});
    }
    for (const uint8_t op : std::initializer_list<uint8_t>{0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x63}) {
        templates.push_back({{op}, -1, 0});
    }
    for (const uint8_t op : std::initializer_list<uint8_t>{0xFE, 0xFF}) {
        templates.push_back({{op}, 0, 0});
        templates.push_back({{op}, 1, 0});
    }
    templates.push_back({{0x69}, -1, -1});
    templates.push_back({{0x6B}, -1, 1});
    for (const uint8_t op : std::initializer_list<uint8_t>{0xAF, 0xB0, 0xB1, 0xB6, 0xB7, 0xBE, 0xBF, 0xC0, 0xC1}) {
        templates.push_back({{0x0F, op}, -1, 0});
    }
    for (uint8_t cc = 0; cc < 16; ++cc) {
        templates.push_back({{0x0F, static_cast<uint8_t>(0x40 + cc)}, -1, 0});
        templates.push_back({{0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, 0});
    }
    for (const uint8_t op : std::initializer_list<uint8_t>{0x98, 0x99, 0xF5, 0xF8, 0xF9}) {
        templates.push_back({{op}, 0, 0, false});
    }

    std::mt19937_64 random(12345);
    const uint64_t interesting[] = {0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0x7FFFFFFF,
                                    0x80000000, 0xFFFFFFFF, 0x7FFFFFFFFFFFFFFF,
                                    0x8000000000000000, ~uint64_t{0}};
    const auto value = [&]() -> uint64_t {
        switch (random() % 3) {
        case 0: return interesting[random() % std::size(interesting)];
        case 1: return random() & 0xFF;
        default: return random();
        }
    };

    int divideErrors = 0;
    int executed = 0;
    for (const Template& t : templates) {
        for (int iteration = 0; iteration < 3000; ++iteration) {
            std::vector<uint8_t> code;
            const bool size16 = random() % 4 == 0;
            const uint64_t rexKind = random() % 3;
            uint8_t rex = 0;
            if (size16) {
                code.push_back(0x66);
            }
            // Registers 0-3, 6 and 7, plus R8 and R9 through REX. RSP and RBP hold host state, so
            // encodings 4 and 5 only appear as AH and CH, i.e. without REX and for byte forms.
            const uint8_t pick[] = {0, 1, 2, 3, 6, 7};
            const uint8_t reg = t.regField >= 0 ? static_cast<uint8_t>(t.regField)
                                                : pick[random() % 6];
            uint8_t rm = pick[random() % 6];
            uint8_t regBits = reg;
            if (rexKind != 0) {
                rex = static_cast<uint8_t>(0x40 | (rexKind == 2 ? 8 : 0));
                if (t.modrm && random() % 2 == 0) {
                    rex |= 1;
                    rm = random() % 2;
                }
                if (t.modrm && t.regField < 0 && random() % 2 == 0) {
                    rex |= 4;
                    regBits = random() % 2;
                }
                code.push_back(rex);
            }
            code.insert(code.end(), t.opcode.begin(), t.opcode.end());
            if (t.modrm) {
                code.push_back(static_cast<uint8_t>(0xC0 | regBits << 3 | rm));
            }
            const int immediate = t.imm < 0 ? (size16 && rexKind != 2 ? 2 : 4) : t.imm;
            for (int i = 0; i < immediate; ++i) {
                code.push_back(static_cast<uint8_t>(random()));
            }

            CpuState state;
            NativeState expected{};
            for (int i = 0; i < 8; ++i) {
                expected.regs[i] = state.gpr[kRegs[i]] = value();
            }
            if (random() % 2 == 0) { // Make in-range divisions common.
                expected.regs[2] = state.gpr[RDX] = random() % 2 ? 0 : ~uint64_t{0};
            }
            state.rflags = flags::kAlwaysSet | flags::IF | (random() & flags::kArithmetic);
            expected.rflags = state.rflags;
            const CpuState initial = state;
            state.rip = kCode;

            memory.writeBytes(kCode, code.data(), code.size());
            const StopInfo stop = cpu->step(state);
            DecodedInst inst;
            if (decode(memory, kCode, inst) != DecodeStatus::Ok || inst.length != code.size()) {
                CHECK(false && "wrong instruction length");
                continue;
            }
            if (stop.reason == StopReason::DivideError) {
                ++divideErrors; // The host would raise SIGFPE; test_cpu covers these.
                continue;
            }
            CHECK(stop.reason == StopReason::None);

            std::memcpy(native, code.data(), code.size());
            native[code.size()] = 0xC3;
            runNative(expected, native);
            ++executed;

            const uint64_t count = inst.ops[1].kind == Operand::Kind::Imm ? inst.ops[1].value
                                                                          : initial.gpr[RCX];
            const uint64_t compared = flags::kArithmetic & ~undefinedFlags(inst, count);
            bool same = (state.rflags & compared) == (expected.rflags & compared);
            for (int i = 0; i < 8; ++i) {
                same = same && state.gpr[kRegs[i]] == expected.regs[i];
            }
            if (!same && test::failures < 20) {
                std::fprintf(stderr, "mismatch: %s\n  before %s\n  ours   %s\n  host rflags=%" PRIx64,
                             formatTraceLine(inst).c_str(), dumpRegisters(initial).c_str(),
                             dumpRegisters(state).c_str(), expected.rflags);
                for (int i = 0; i < 8; ++i) {
                    std::fprintf(stderr, " %" PRIx64, expected.regs[i]);
                }
                std::fprintf(stderr, "\n");
            }
            CHECK(same);
        }
    }
    std::printf("%d instructions compared with the host CPU, %d divide errors skipped\n", executed,
                divideErrors);
    return test::testResult();
}
