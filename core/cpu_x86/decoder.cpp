#include "cpu_x86/decoder.hpp"

#include "cpu_x86/cpu_state.hpp"

namespace macx::cpu {
namespace {

// Operand specifiers, after the notation of the Intel SDM opcode maps.
enum class Spec : uint8_t {
    None,
    Eb, Ew, Ed, Ev, Ey, // ModRM.rm: register or memory. Ey is 4 bytes, or 8 with REX.W.
    M,                  // ModRM.rm: memory only.
    Gb, Gv,             // ModRM.reg.
    Zb, Zv,             // Register in the low three opcode bits.
    Al, Ax, Cl, One,    // Fixed operands.
    Ib,                 // 8-bit immediate, sign-extended.
    Ub,                 // 8-bit immediate, zero-extended.
    Iw,                 // 16-bit immediate, zero-extended.
    Iz,                 // 16- or 32-bit immediate, sign-extended.
    Iv,                 // Full operand-size immediate (MOV r64, imm64).
    Jb, Jz,             // Relative branch target.
    Ob, Ov,             // Absolute 64-bit memory offset.
    Vx, Vd, Vq,         // ModRM.reg: XMM, accessed as 16, 4 or 8 bytes.
    Wx, Wd, Wq,         // ModRM.rm: XMM or memory.
};

// Opcodes whose operation is selected by ModRM.reg.
enum class Group : uint8_t { None, Alu, Shift, Unary, IncDec, Indirect, PopEv, MovImm };

enum EntryFlags : uint8_t {
    kByte = 1,       // Operand size is 8 bits.
    kStack = 2,      // Operand size defaults to 64 bits; 66h selects 16.
    kBranch = 4,     // Operand size is always 64 bits.
    kInvalid64 = 8,  // Not encodable in 64-bit mode.
};

struct Entry {
    Mnemonic mnemonic = Mnemonic::Invalid;
    Spec a = Spec::None;
    Spec b = Spec::None;
    Spec c = Spec::None;
    uint8_t flags = 0;
    Group group = Group::None;
};
using Table = std::array<Entry, 256>;

using M = Mnemonic;
using S = Spec;

constexpr std::array<Mnemonic, 8> kAluOps = {M::Add, M::Or, M::Adc, M::Sbb,
                                             M::And, M::Sub, M::Xor, M::Cmp};
constexpr std::array<Mnemonic, 8> kShiftOps = {M::Rol, M::Ror, M::Rcl, M::Rcr,
                                               M::Shl, M::Shr, M::Shl, M::Sar};
constexpr std::array<Mnemonic, 8> kUnaryOps = {M::Test, M::Test, M::Not, M::Neg,
                                               M::Mul, M::Imul, M::Div, M::Idiv};

constexpr Table makePrimaryTable() {
    Table t{};
    for (size_t i = 0; i < 8; ++i) {
        const size_t op = i * 8;
        t[op + 0] = {kAluOps[i], S::Eb, S::Gb, S::None, kByte};
        t[op + 1] = {kAluOps[i], S::Ev, S::Gv};
        t[op + 2] = {kAluOps[i], S::Gb, S::Eb, S::None, kByte};
        t[op + 3] = {kAluOps[i], S::Gv, S::Ev};
        t[op + 4] = {kAluOps[i], S::Al, S::Ib, S::None, kByte};
        t[op + 5] = {kAluOps[i], S::Ax, S::Iz};
    }
    for (size_t i = 0; i < 8; ++i) {
        t[0x50 + i] = {M::Push, S::Zv, S::None, S::None, kStack};
        t[0x58 + i] = {M::Pop, S::Zv, S::None, S::None, kStack};
        t[0x90 + i] = {M::Xchg, S::Zv, S::Ax};
        t[0xB0 + i] = {M::Mov, S::Zb, S::Ib, S::None, kByte};
        t[0xB8 + i] = {M::Mov, S::Zv, S::Iv};
    }
    for (size_t i = 0; i < 16; ++i) {
        t[0x70 + i] = {M::Jcc, S::Jb, S::None, S::None, kBranch};
    }
    t[0x63] = {M::Movsxd, S::Gv, S::Ed};
    t[0x68] = {M::Push, S::Iz, S::None, S::None, kStack};
    t[0x69] = {M::Imul, S::Gv, S::Ev, S::Iz};
    t[0x6A] = {M::Push, S::Ib, S::None, S::None, kStack};
    t[0x6B] = {M::Imul, S::Gv, S::Ev, S::Ib};
    t[0x80] = {M::Invalid, S::Eb, S::Ib, S::None, kByte, Group::Alu};
    t[0x81] = {M::Invalid, S::Ev, S::Iz, S::None, 0, Group::Alu};
    t[0x83] = {M::Invalid, S::Ev, S::Ib, S::None, 0, Group::Alu};
    t[0x84] = {M::Test, S::Eb, S::Gb, S::None, kByte};
    t[0x85] = {M::Test, S::Ev, S::Gv};
    t[0x86] = {M::Xchg, S::Eb, S::Gb, S::None, kByte};
    t[0x87] = {M::Xchg, S::Ev, S::Gv};
    t[0x88] = {M::Mov, S::Eb, S::Gb, S::None, kByte};
    t[0x89] = {M::Mov, S::Ev, S::Gv};
    t[0x8A] = {M::Mov, S::Gb, S::Eb, S::None, kByte};
    t[0x8B] = {M::Mov, S::Gv, S::Ev};
    t[0x8D] = {M::Lea, S::Gv, S::M};
    t[0x8F] = {M::Pop, S::Ev, S::None, S::None, kStack, Group::PopEv};
    t[0x98] = {M::Convert};
    t[0x99] = {M::ConvertDx};
    t[0x9C] = {M::Pushf, S::None, S::None, S::None, kStack};
    t[0x9D] = {M::Popf, S::None, S::None, S::None, kStack};
    t[0xA0] = {M::Mov, S::Al, S::Ob, S::None, kByte};
    t[0xA1] = {M::Mov, S::Ax, S::Ov};
    t[0xA2] = {M::Mov, S::Ob, S::Al, S::None, kByte};
    t[0xA3] = {M::Mov, S::Ov, S::Ax};
    t[0xA4] = {M::Movs, S::None, S::None, S::None, kByte};
    t[0xA5] = {M::Movs};
    t[0xA6] = {M::Cmps, S::None, S::None, S::None, kByte};
    t[0xA7] = {M::Cmps};
    t[0xA8] = {M::Test, S::Al, S::Ib, S::None, kByte};
    t[0xA9] = {M::Test, S::Ax, S::Iz};
    t[0xAA] = {M::Stos, S::None, S::None, S::None, kByte};
    t[0xAB] = {M::Stos};
    t[0xAC] = {M::Lods, S::None, S::None, S::None, kByte};
    t[0xAD] = {M::Lods};
    t[0xAE] = {M::Scas, S::None, S::None, S::None, kByte};
    t[0xAF] = {M::Scas};
    t[0xC0] = {M::Invalid, S::Eb, S::Ub, S::None, kByte, Group::Shift};
    t[0xC1] = {M::Invalid, S::Ev, S::Ub, S::None, 0, Group::Shift};
    t[0xC2] = {M::Ret, S::Iw, S::None, S::None, kBranch};
    t[0xC3] = {M::Ret, S::None, S::None, S::None, kBranch};
    t[0xC6] = {M::Mov, S::Eb, S::Ib, S::None, kByte, Group::MovImm};
    t[0xC7] = {M::Mov, S::Ev, S::Iz, S::None, 0, Group::MovImm};
    t[0xC9] = {M::Leave, S::None, S::None, S::None, kStack};
    t[0xCC] = {M::Int3};
    t[0xCD] = {M::Int, S::Ub};
    t[0xD0] = {M::Invalid, S::Eb, S::One, S::None, kByte, Group::Shift};
    t[0xD1] = {M::Invalid, S::Ev, S::One, S::None, 0, Group::Shift};
    t[0xD2] = {M::Invalid, S::Eb, S::Cl, S::None, kByte, Group::Shift};
    t[0xD3] = {M::Invalid, S::Ev, S::Cl, S::None, 0, Group::Shift};
    t[0xE8] = {M::Call, S::Jz, S::None, S::None, kBranch};
    t[0xE9] = {M::Jmp, S::Jz, S::None, S::None, kBranch};
    t[0xEB] = {M::Jmp, S::Jb, S::None, S::None, kBranch};
    t[0xF4] = {M::Hlt};
    t[0xF5] = {M::Cmc};
    t[0xF6] = {M::Invalid, S::Eb, S::None, S::None, kByte, Group::Unary};
    t[0xF7] = {M::Invalid, S::Ev, S::None, S::None, 0, Group::Unary};
    t[0xF8] = {M::Clc};
    t[0xF9] = {M::Stc};
    t[0xFC] = {M::Cld};
    t[0xFD] = {M::Std};
    t[0xFE] = {M::Invalid, S::Eb, S::None, S::None, kByte, Group::IncDec};
    t[0xFF] = {M::Invalid, S::Ev, S::None, S::None, 0, Group::Indirect};
    constexpr uint8_t kRemovedIn64BitMode[] = {0x06, 0x07, 0x0E, 0x16, 0x17, 0x1E, 0x1F,
                                               0x27, 0x2F, 0x37, 0x3F, 0x60, 0x61, 0x82,
                                               0x9A, 0xCE, 0xD4, 0xD5, 0xD6, 0xEA};
    for (const uint8_t op : kRemovedIn64BitMode) {
        t[op] = {M::Invalid, S::None, S::None, S::None, kInvalid64};
    }
    return t;
}

// 0F xx opcodes that do not depend on a mandatory prefix.
constexpr Table makeSecondaryTable() {
    Table t{};
    t[0x05] = {M::Syscall};
    t[0x0B] = {M::Ud2};
    t[0x0D] = {M::Nop, S::Ev}; // PREFETCHW
    for (size_t op = 0x18; op <= 0x1F; ++op) {
        t[op] = {M::Nop, S::Ev}; // Hint space: PREFETCHh, ENDBR64, multi-byte NOP.
    }
    for (size_t i = 0; i < 16; ++i) {
        t[0x40 + i] = {M::Cmovcc, S::Gv, S::Ev};
        t[0x80 + i] = {M::Jcc, S::Jz, S::None, S::None, kBranch};
        t[0x90 + i] = {M::Setcc, S::Eb, S::None, S::None, kByte};
    }
    t[0xAF] = {M::Imul, S::Gv, S::Ev};
    t[0xB0] = {M::Cmpxchg, S::Eb, S::Gb, S::None, kByte};
    t[0xB1] = {M::Cmpxchg, S::Ev, S::Gv};
    t[0xB6] = {M::Movzx, S::Gv, S::Eb};
    t[0xB7] = {M::Movzx, S::Gv, S::Ew};
    t[0xBE] = {M::Movsx, S::Gv, S::Eb};
    t[0xBF] = {M::Movsx, S::Gv, S::Ew};
    t[0xC0] = {M::Xadd, S::Eb, S::Gb, S::None, kByte};
    t[0xC1] = {M::Xadd, S::Ev, S::Gv};
    for (size_t i = 0; i < 8; ++i) {
        t[0xC8 + i] = {M::Bswap, S::Zv};
    }
    return t;
}

constexpr Table kPrimary = makePrimaryTable();
constexpr Table kSecondary = makeSecondaryTable();

// 0F xx opcodes selected by a mandatory prefix (0 for none).
struct SseEntry {
    uint8_t prefix;
    uint8_t opcode;
    Entry entry;
};
constexpr SseEntry kSse[] = {
    {0x00, 0x10, {M::Movups, S::Vx, S::Wx}},    {0x00, 0x11, {M::Movups, S::Wx, S::Vx}},
    {0x66, 0x10, {M::Movupd, S::Vx, S::Wx}},    {0x66, 0x11, {M::Movupd, S::Wx, S::Vx}},
    {0xF3, 0x10, {M::Movss, S::Vd, S::Wd}},     {0xF3, 0x11, {M::Movss, S::Wd, S::Vd}},
    {0xF2, 0x10, {M::Movsd, S::Vq, S::Wq}},     {0xF2, 0x11, {M::Movsd, S::Wq, S::Vq}},
    {0x00, 0x28, {M::Movaps, S::Vx, S::Wx}},    {0x00, 0x29, {M::Movaps, S::Wx, S::Vx}},
    {0x66, 0x28, {M::Movapd, S::Vx, S::Wx}},    {0x66, 0x29, {M::Movapd, S::Wx, S::Vx}},
    {0x00, 0x57, {M::Xorps, S::Vx, S::Wx}},     {0x66, 0x57, {M::Xorpd, S::Vx, S::Wx}},
    {0x66, 0x6E, {M::MovGprXmm, S::Vx, S::Ey}}, {0x66, 0x7E, {M::MovGprXmm, S::Ey, S::Vx}},
    {0x66, 0x6F, {M::Movdqa, S::Vx, S::Wx}},    {0x66, 0x7F, {M::Movdqa, S::Wx, S::Vx}},
    {0xF3, 0x6F, {M::Movdqu, S::Vx, S::Wx}},    {0xF3, 0x7F, {M::Movdqu, S::Wx, S::Vx}},
    {0xF3, 0x7E, {M::MovqXmm, S::Vq, S::Wq}},   {0x66, 0xD6, {M::MovqXmm, S::Wq, S::Vq}},
    {0x66, 0xEF, {M::Pxor, S::Vx, S::Wx}},
};

constexpr bool usesModRm(Spec spec) {
    switch (spec) {
    case S::Eb: case S::Ew: case S::Ed: case S::Ev: case S::Ey: case S::M:
    case S::Gb: case S::Gv:
    case S::Vx: case S::Vd: case S::Vq: case S::Wx: case S::Wd: case S::Wq:
        return true;
    default:
        return false;
    }
}

bool lockable(const DecodedInst& inst) {
    if (inst.ops[0].kind != Operand::Kind::Mem) {
        return false;
    }
    switch (inst.mnemonic) {
    case M::Add: case M::Or: case M::Adc: case M::Sbb: case M::And: case M::Sub: case M::Xor:
    case M::Not: case M::Neg: case M::Inc: case M::Dec:
    case M::Xchg: case M::Xadd: case M::Cmpxchg:
        return true;
    default:
        return false;
    }
}

struct TooLongError {};

class Decoder {
public:
    Decoder(const GuestMemory& memory, uint64_t address, DecodedInst& out)
        : memory_(memory), inst_(out) {
        inst_ = DecodedInst{};
        inst_.address = address;
    }

    DecodeStatus run() {
        uint8_t opcode = readPrefixes();
        Entry entry;
        if (opcode == 0x0F) {
            opcode = fetch<uint8_t>();
            entry = lookupSecondary(opcode);
        } else {
            entry = kPrimary[opcode];
            if (opcode == 0x90 && (rex_ & 1) == 0) {
                entry = {M::Nop}; // Also PAUSE (F3 90). With REX.B it is XCHG r8, rAX.
            }
        }
        opcode_ = opcode;

        if (entry.flags & kInvalid64) {
            return DecodeStatus::Invalid;
        }
        if (entry.mnemonic == M::Invalid && entry.group == Group::None) {
            return DecodeStatus::Unimplemented;
        }
        if (entry.group != Group::None || usesModRm(entry.a) || usesModRm(entry.b)) {
            readModRm();
        }
        if (const DecodeStatus status = resolveGroup(entry); status != DecodeStatus::Ok) {
            return status;
        }

        inst_.mnemonic = entry.mnemonic;
        inst_.condition = opcode & 0x0F;
        inst_.opSize = operandSize(entry.flags);
        const Spec specs[] = {entry.a, entry.b, entry.c};
        for (size_t i = 0; i < 3; ++i) {
            if (specs[i] == S::None) {
                break;
            }
            if (!decodeOperand(specs[i], inst_.ops[i])) {
                return DecodeStatus::Invalid;
            }
        }
        // Branch targets are relative to the end of the instruction.
        if (inst_.ops[0].kind == Operand::Kind::Rel) {
            inst_.ops[0].value += inst_.next();
        }
        if (inst_.lock && !lockable(inst_)) {
            return DecodeStatus::Invalid;
        }
        return DecodeStatus::Ok;
    }

private:
    template <typename T>
    T fetch() {
        if (inst_.length + sizeof(T) > DecodedInst::kMaxLength) {
            throw TooLongError{};
        }
        const T value = memory_.read<T>(inst_.address + inst_.length, Access::Execute);
        std::memcpy(inst_.bytes.data() + inst_.length, &value, sizeof(T));
        inst_.length = static_cast<uint8_t>(inst_.length + sizeof(T));
        return value;
    }
    template <typename T>
    uint64_t fetchSigned() {
        return static_cast<uint64_t>(static_cast<int64_t>(fetch<T>()));
    }

    // Consumes the prefixes and returns the first opcode byte.
    uint8_t readPrefixes() {
        for (;;) {
            const uint8_t byte = fetch<uint8_t>();
            if ((byte & 0xF0) == 0x40) {
                rex_ = byte;
                continue;
            }
            switch (byte) {
            case 0x66: size16_ = true; break;
            case 0x67: inst_.addr32 = true; break;
            case 0xF0: inst_.lock = true; break;
            case 0xF2: inst_.repne = true; inst_.rep = false; break;
            case 0xF3: inst_.rep = true; inst_.repne = false; break;
            case 0x64: inst_.segment = Segment::Fs; break;
            case 0x65: inst_.segment = Segment::Gs; break;
            case 0x26: case 0x2E: case 0x36: case 0x3E: break; // Ignored in 64-bit mode.
            default: return byte;
            }
            rex_ = 0; // REX only counts immediately before the opcode.
        }
    }

    Entry lookupSecondary(uint8_t opcode) const {
        const uint8_t prefix = inst_.repne ? 0xF2 : inst_.rep ? 0xF3 : size16_ ? 0x66 : 0x00;
        for (const SseEntry& sse : kSse) {
            if (sse.opcode == opcode && sse.prefix == prefix) {
                return sse.entry;
            }
        }
        return kSecondary[opcode];
    }

    uint8_t operandSize(uint8_t flags) const {
        if (flags & kByte) {
            return 1;
        }
        // Intel processors ignore 66h on near branches; AMD ones truncate RIP to 16 bits, which
        // no 64-bit code can use.
        if ((flags & kBranch) || (rex_ & 8)) {
            return 8;
        }
        if (size16_) {
            return 2;
        }
        return (flags & kStack) ? 8 : 4;
    }

    void readModRm() {
        const uint8_t modrm = fetch<uint8_t>();
        const uint8_t mod = modrm >> 6;
        const uint8_t rm = modrm & 7;
        modrmReg_ = (modrm >> 3) & 7;
        if (mod == 3) {
            rmIsRegister_ = true;
            rmRegister_ = static_cast<uint8_t>(rm | (rex_ & 1) << 3);
            return;
        }

        rmMemory_.kind = Operand::Kind::Mem;
        bool disp32 = mod == 2;
        if (rm == 4) {
            const uint8_t sib = fetch<uint8_t>();
            const auto index = static_cast<uint8_t>(((sib >> 3) & 7) | (rex_ & 2) << 2);
            if (index != 4) { // RSP cannot be an index; R12 can.
                rmMemory_.index = index;
                rmMemory_.scale = static_cast<uint8_t>(1 << (sib >> 6));
            }
            if ((sib & 7) == 5 && mod == 0) {
                disp32 = true;
            } else {
                rmMemory_.base = static_cast<uint8_t>((sib & 7) | (rex_ & 1) << 3);
            }
        } else if (rm == 5 && mod == 0) {
            rmMemory_.ripRelative = true;
            disp32 = true;
        } else {
            rmMemory_.base = static_cast<uint8_t>(rm | (rex_ & 1) << 3);
        }
        if (disp32) {
            rmMemory_.value = fetchSigned<int32_t>();
        } else if (mod == 1) {
            rmMemory_.value = fetchSigned<int8_t>();
        }
    }

    DecodeStatus resolveGroup(Entry& entry) const {
        switch (entry.group) {
        case Group::None:
            break;
        case Group::Alu:
            entry.mnemonic = kAluOps[modrmReg_];
            break;
        case Group::Shift:
            entry.mnemonic = kShiftOps[modrmReg_];
            break;
        case Group::Unary:
            entry.mnemonic = kUnaryOps[modrmReg_];
            if (modrmReg_ < 2) {
                entry.b = (entry.flags & kByte) ? S::Ib : S::Iz;
            }
            break;
        case Group::IncDec:
            if (modrmReg_ > 1) {
                return DecodeStatus::Invalid;
            }
            entry.mnemonic = modrmReg_ == 0 ? M::Inc : M::Dec;
            break;
        case Group::Indirect:
            switch (modrmReg_) {
            case 0: entry.mnemonic = M::Inc; break;
            case 1: entry.mnemonic = M::Dec; break;
            case 2: entry.mnemonic = M::Call; entry.flags = kBranch; break;
            case 4: entry.mnemonic = M::Jmp; entry.flags = kBranch; break;
            case 6: entry.mnemonic = M::Push; entry.flags = kStack; break;
            case 7: return DecodeStatus::Invalid;
            default: return DecodeStatus::Unimplemented; // Far CALL and JMP.
            }
            break;
        case Group::PopEv:
        case Group::MovImm:
            if (modrmReg_ != 0) {
                return DecodeStatus::Invalid;
            }
            break;
        }
        return DecodeStatus::Ok;
    }

    void setGpr(Operand& op, uint8_t reg, uint8_t size) const {
        op.kind = Operand::Kind::Reg;
        op.size = size;
        op.reg = reg;
        // Without REX, byte registers 4-7 are AH, CH, DH and BH rather than SPL..DIL.
        if (size == 1 && rex_ == 0 && reg >= 4) {
            op.reg = static_cast<uint8_t>(reg - 4);
            op.highByte = true;
        }
    }
    void setRm(Operand& op, uint8_t size) const {
        if (rmIsRegister_) {
            setGpr(op, rmRegister_, size);
        } else {
            op = rmMemory_;
            op.size = size;
        }
    }
    void setXmmReg(Operand& op, uint8_t size) const {
        op.kind = Operand::Kind::Xmm;
        op.size = size;
        op.reg = regField();
    }
    void setXmmRm(Operand& op, uint8_t size) const {
        if (rmIsRegister_) {
            op.kind = Operand::Kind::Xmm;
            op.size = size;
            op.reg = rmRegister_;
        } else {
            op = rmMemory_;
            op.size = size;
        }
    }
    static void setImm(Operand& op, uint8_t size, uint64_t value) {
        op.kind = Operand::Kind::Imm;
        op.size = size;
        op.value = value;
    }
    static void setRel(Operand& op, uint64_t displacement) {
        op.kind = Operand::Kind::Rel;
        op.size = 8;
        op.value = displacement;
    }
    uint8_t regField() const { return static_cast<uint8_t>(modrmReg_ | (rex_ & 4) << 1); }
    uint8_t opcodeReg() const { return static_cast<uint8_t>((opcode_ & 7) | (rex_ & 1) << 3); }

    bool decodeOperand(Spec spec, Operand& op) {
        const uint8_t size = inst_.opSize;
        switch (spec) {
        case S::None: break;
        case S::Eb: setRm(op, 1); break;
        case S::Ew: setRm(op, 2); break;
        case S::Ed: setRm(op, 4); break;
        case S::Ev: setRm(op, size); break;
        case S::Ey: setRm(op, (rex_ & 8) ? 8 : 4); break;
        case S::M:
            if (rmIsRegister_) {
                return false;
            }
            setRm(op, size);
            break;
        case S::Gb: setGpr(op, regField(), 1); break;
        case S::Gv: setGpr(op, regField(), size); break;
        case S::Zb: setGpr(op, opcodeReg(), 1); break;
        case S::Zv: setGpr(op, opcodeReg(), size); break;
        case S::Al: setGpr(op, RAX, 1); break;
        case S::Ax: setGpr(op, RAX, size); break;
        case S::Cl: setGpr(op, RCX, 1); break;
        case S::One: setImm(op, 1, 1); break;
        case S::Ib: setImm(op, size, fetchSigned<int8_t>()); break;
        case S::Ub: setImm(op, 1, fetch<uint8_t>()); break;
        case S::Iw: setImm(op, 2, fetch<uint16_t>()); break;
        case S::Iz:
            setImm(op, size, size == 2 ? fetchSigned<int16_t>() : fetchSigned<int32_t>());
            break;
        case S::Iv:
            setImm(op, size, size == 8   ? fetch<uint64_t>()
                             : size == 2 ? fetchSigned<int16_t>()
                                         : fetchSigned<int32_t>());
            break;
        case S::Jb: setRel(op, fetchSigned<int8_t>()); break;
        case S::Jz: setRel(op, fetchSigned<int32_t>()); break;
        case S::Ob:
        case S::Ov:
            op.kind = Operand::Kind::Mem;
            op.size = spec == S::Ob ? 1 : size;
            op.value = inst_.addr32 ? fetch<uint32_t>() : fetch<uint64_t>();
            break;
        case S::Vx: setXmmReg(op, 16); break;
        case S::Vd: setXmmReg(op, 4); break;
        case S::Vq: setXmmReg(op, 8); break;
        case S::Wx: setXmmRm(op, 16); break;
        case S::Wd: setXmmRm(op, 4); break;
        case S::Wq: setXmmRm(op, 8); break;
        }
        return true;
    }

    const GuestMemory& memory_;
    DecodedInst& inst_;
    uint8_t rex_ = 0;
    uint8_t opcode_ = 0;
    bool size16_ = false;
    uint8_t modrmReg_ = 0;
    bool rmIsRegister_ = false;
    uint8_t rmRegister_ = 0;
    Operand rmMemory_{};
};

} // namespace

DecodeStatus decode(const GuestMemory& memory, uint64_t address, DecodedInst& out) {
    try {
        return Decoder(memory, address, out).run();
    } catch (const TooLongError&) {
        return DecodeStatus::TooLong;
    }
}

} // namespace macx::cpu
