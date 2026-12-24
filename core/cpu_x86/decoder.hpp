// Table-driven x86-64 instruction decoder, shared by the interpreter and the disassembler.
#pragma once

#include "common/guest_memory.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace macx::cpu {

// clang-format off
#define MACX_X86_MNEMONICS(X)                                                                   \
    X(Invalid, "(bad)")                                                                         \
    X(Add, "add") X(Or, "or") X(Adc, "adc") X(Sbb, "sbb")                                       \
    X(And, "and") X(Sub, "sub") X(Xor, "xor") X(Cmp, "cmp")                                     \
    X(Rol, "rol") X(Ror, "ror") X(Rcl, "rcl") X(Rcr, "rcr")                                     \
    X(Shl, "shl") X(Shr, "shr") X(Sar, "sar")                                                   \
    X(Test, "test") X(Not, "not") X(Neg, "neg")                                                 \
    X(Mul, "mul") X(Imul, "imul") X(Div, "div") X(Idiv, "idiv")                                 \
    X(Inc, "inc") X(Dec, "dec")                                                                 \
    X(Mov, "mov") X(Movzx, "movzx") X(Movsx, "movsx") X(Movsxd, "movsxd") X(Lea, "lea")         \
    X(Xchg, "xchg") X(Xadd, "xadd") X(Cmpxchg, "cmpxchg") X(Bswap, "bswap")                     \
    X(Push, "push") X(Pop, "pop") X(Pushf, "pushfq") X(Popf, "popfq") X(Leave, "leave")         \
    X(Call, "call") X(Ret, "ret") X(Jmp, "jmp") X(Jcc, "j")                                     \
    X(Setcc, "set") X(Cmovcc, "cmov")                                                           \
    X(Convert, "cdqe") X(ConvertDx, "cqo")                                                      \
    X(Movs, "movs") X(Stos, "stos") X(Lods, "lods") X(Cmps, "cmps") X(Scas, "scas")             \
    X(Clc, "clc") X(Stc, "stc") X(Cmc, "cmc") X(Cld, "cld") X(Std, "std")                       \
    X(Nop, "nop") X(Int3, "int3") X(Int, "int") X(Syscall, "syscall")                           \
    X(Ud2, "ud2") X(Hlt, "hlt")                                                                 \
    X(Movups, "movups") X(Movupd, "movupd") X(Movdqu, "movdqu")                                 \
    X(Movaps, "movaps") X(Movapd, "movapd") X(Movdqa, "movdqa")                                 \
    X(Movss, "movss") X(Movsd, "movsd") X(MovGprXmm, "movd") X(MovqXmm, "movq")                 \
    X(Xorps, "xorps") X(Xorpd, "xorpd") X(Pxor, "pxor")
// clang-format on

enum class Mnemonic : uint8_t {
#define MACX_ENUM(id, text) id,
    MACX_X86_MNEMONICS(MACX_ENUM)
#undef MACX_ENUM
};

enum class Segment : uint8_t { None, Fs, Gs }; // CS, DS, ES and SS have base 0 in 64-bit mode.

struct Operand {
    enum class Kind : uint8_t { None, Reg, Mem, Imm, Rel, Xmm };
    static constexpr uint8_t kNoReg = 0xFF;

    Kind kind = Kind::None;
    uint8_t size = 0;      // Access size in bytes.
    uint8_t reg = 0;       // Reg, Xmm: register number.
    bool highByte = false; // Reg: AH, CH, DH or BH (reg holds RAX..RBX).
    uint8_t base = kNoReg; // Mem
    uint8_t index = kNoReg;
    uint8_t scale = 1;
    bool ripRelative = false;
    uint64_t value = 0; // Imm: sign-extended to 64 bits. Mem: displacement. Rel: target address.
};

struct DecodedInst {
    static constexpr size_t kMaxLength = 15;

    uint64_t address = 0;
    std::array<uint8_t, kMaxLength> bytes{};
    uint8_t length = 0;
    Mnemonic mnemonic = Mnemonic::Invalid;
    uint8_t condition = 0; // Jcc, SETcc, CMOVcc: low opcode nibble.
    uint8_t opSize = 4;    // Effective operand size in bytes.
    std::array<Operand, 3> ops{};
    Segment segment = Segment::None;
    bool addr32 = false;
    bool lock = false;
    bool rep = false;   // F3
    bool repne = false; // F2

    uint64_t next() const { return address + length; }
};

enum class DecodeStatus {
    Ok,
    Invalid,       // #UD on hardware.
    Unimplemented, // Not in the decoder tables.
    TooLong,       // Over 15 bytes: #GP on hardware.
};

// Decodes the instruction at `address`, fetching only the bytes it needs. On failure `out.bytes`
// and `out.length` cover what was fetched. Throws GuestFault if a fetch faults.
DecodeStatus decode(const GuestMemory& memory, uint64_t address, DecodedInst& out);

// Intel-syntax text for a decoded instruction.
std::string disassemble(const DecodedInst& inst);

// "address: bytes  text", as written to the CPU trace.
std::string formatTraceLine(const DecodedInst& inst);

} // namespace macx::cpu
