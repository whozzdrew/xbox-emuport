#include "common/log.hpp"
#include "cpu_x86/cpu_backend.hpp"
#include "cpu_x86/decoder.hpp"

#include <cinttypes>

namespace macx::cpu {
namespace {

constexpr const char* kMnemonicText[] = {
#define MACX_TEXT(id, text) text,
    MACX_X86_MNEMONICS(MACX_TEXT)
#undef MACX_TEXT
};
constexpr const char* kConditions[16] = {"o", "no", "b", "ae", "e", "ne", "be", "a",
                                         "s", "ns", "p", "np", "l", "ge", "le", "g"};
constexpr const char* kGpr64[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
constexpr const char* kGpr32[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
constexpr const char* kGpr16[8] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"};
constexpr const char* kGpr8[8] = {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"};
constexpr const char* kGpr8High[4] = {"ah", "ch", "dh", "bh"};

std::string gprName(uint8_t reg, uint8_t size, bool highByte = false) {
    if (highByte) {
        return kGpr8High[reg & 3];
    }
    if (size == 8) {
        return kGpr64[reg];
    }
    if (reg >= 8) {
        return strf("r%d%s", reg, size == 4 ? "d" : size == 2 ? "w" : "b");
    }
    return size == 4 ? kGpr32[reg] : size == 2 ? kGpr16[reg] : kGpr8[reg];
}

const char* sizePrefix(uint8_t size) {
    switch (size) {
    case 1: return "byte ptr ";
    case 2: return "word ptr ";
    case 4: return "dword ptr ";
    case 8: return "qword ptr ";
    case 16: return "xmmword ptr ";
    }
    return "";
}

std::string memoryText(const DecodedInst& inst, const Operand& op) {
    std::string out = inst.mnemonic == Mnemonic::Lea ? "" : sizePrefix(op.size);
    if (inst.segment != Segment::None && inst.mnemonic != Mnemonic::Lea) {
        out += inst.segment == Segment::Fs ? "fs:" : "gs:";
    }
    out += '[';
    const uint8_t addressSize = inst.addr32 ? 4 : 8;
    if (op.ripRelative) {
        // Show the resolved address: it is what a reader needs to look up.
        out += strf("rip -> 0x%" PRIx64, inst.next() + op.value);
        return out + ']';
    }
    bool first = true;
    if (op.base != Operand::kNoReg) {
        out += gprName(op.base, addressSize);
        first = false;
    }
    if (op.index != Operand::kNoReg) {
        out += strf("%s%s*%d", first ? "" : "+", gprName(op.index, addressSize).c_str(), op.scale);
        first = false;
    }
    const auto displacement = static_cast<int64_t>(op.value);
    if (first) {
        out += strf("0x%" PRIx64, op.value);
    } else if (displacement < 0) {
        out += strf("-0x%" PRIx64, uint64_t{0} - op.value);
    } else if (displacement > 0) {
        out += strf("+0x%" PRIx64, op.value);
    }
    return out + ']';
}

std::string operandText(const DecodedInst& inst, const Operand& op) {
    switch (op.kind) {
    case Operand::Kind::None: return "";
    case Operand::Kind::Reg: return gprName(op.reg, op.size, op.highByte);
    case Operand::Kind::Xmm: return strf("xmm%d", op.reg);
    case Operand::Kind::Mem: return memoryText(inst, op);
    case Operand::Kind::Rel: return strf("0x%" PRIx64, op.value);
    case Operand::Kind::Imm: {
        const uint64_t mask = op.size >= 8 ? ~uint64_t{0} : (uint64_t{1} << (op.size * 8)) - 1;
        return strf("0x%" PRIx64, op.value & mask);
    }
    }
    return "";
}

const char* stringSuffix(uint8_t size) {
    return size == 1 ? "b" : size == 2 ? "w" : size == 4 ? "d" : "q";
}

} // namespace

std::string disassemble(const DecodedInst& inst) {
    std::string out;
    if (inst.lock) {
        out += "lock ";
    }
    std::string name = kMnemonicText[static_cast<size_t>(inst.mnemonic)];
    switch (inst.mnemonic) {
    case Mnemonic::Jcc:
    case Mnemonic::Setcc:
    case Mnemonic::Cmovcc:
        name += kConditions[inst.condition];
        break;
    case Mnemonic::Convert:
        name = inst.opSize == 8 ? "cdqe" : inst.opSize == 4 ? "cwde" : "cbw";
        break;
    case Mnemonic::ConvertDx:
        name = inst.opSize == 8 ? "cqo" : inst.opSize == 4 ? "cdq" : "cwd";
        break;
    case Mnemonic::MovGprXmm:
        name = (inst.ops[0].size == 8 || inst.ops[1].size == 8) ? "movq" : "movd";
        break;
    case Mnemonic::Movs:
    case Mnemonic::Stos:
    case Mnemonic::Lods:
        out += (inst.rep || inst.repne) ? "rep " : "";
        name += stringSuffix(inst.opSize);
        break;
    case Mnemonic::Cmps:
    case Mnemonic::Scas:
        out += inst.rep ? "repe " : inst.repne ? "repne " : "";
        name += stringSuffix(inst.opSize);
        break;
    default:
        break;
    }
    out += name;
    for (size_t i = 0; i < inst.ops.size() && inst.ops[i].kind != Operand::Kind::None; ++i) {
        out += i == 0 ? " " : ", ";
        out += operandText(inst, inst.ops[i]);
    }
    return out;
}

std::string formatTraceLine(const DecodedInst& inst) {
    std::string bytes;
    for (size_t i = 0; i < inst.length; ++i) {
        bytes += strf("%02x ", inst.bytes[i]);
    }
    return strf("%016" PRIx64 ": %-31s %s", inst.address, bytes.c_str(), disassemble(inst).c_str());
}

std::string dumpRegisters(const CpuState& state) {
    std::string out;
    for (size_t i = 0; i < 16; ++i) {
        out += strf("%3s=%016" PRIx64 "%s", kGpr64[i], state.gpr[i], i % 4 == 3 ? "\n" : " ");
    }
    out += strf("rip=%016" PRIx64 " rflags=%08" PRIx64 " [%c%c%c%c%c%c%c] fs=%" PRIx64
                " gs=%" PRIx64,
                state.rip, state.rflags, state.flag(flags::OF) ? 'O' : '-',
                state.flag(flags::DF) ? 'D' : '-', state.flag(flags::SF) ? 'S' : '-',
                state.flag(flags::ZF) ? 'Z' : '-', state.flag(flags::AF) ? 'A' : '-',
                state.flag(flags::PF) ? 'P' : '-', state.flag(flags::CF) ? 'C' : '-', state.fsBase,
                state.gsBase);
    return out;
}

const char* toString(StopReason reason) {
    switch (reason) {
    case StopReason::None: return "none";
    case StopReason::InstructionLimit: return "instruction limit reached";
    case StopReason::StopRequested: return "stop requested";
    case StopReason::HookStopped: return "stopped by handler";
    case StopReason::Blocked: return "waiting in a host call";
    case StopReason::Breakpoint: return "breakpoint";
    case StopReason::SoftwareInterrupt: return "software interrupt";
    case StopReason::Syscall: return "syscall";
    case StopReason::MemoryFault: return "memory fault";
    case StopReason::GeneralProtection: return "general protection fault";
    case StopReason::DivideError: return "divide error";
    case StopReason::InvalidOpcode: return "invalid opcode";
    case StopReason::UnimplementedInstruction: return "unimplemented instruction";
    }
    return "?";
}

} // namespace macx::cpu
