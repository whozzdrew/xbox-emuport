// Interpreter backend: decode (with a generation-checked cache), trace, execute.
//
// Handlers perform every guest memory access that can fault before committing registers, flags or
// RIP, which is what gives ICpuBackend its precise-fault guarantee.
#include "common/log.hpp"
#include "cpu_x86/cpu_backend.hpp"
#include "cpu_x86/decoder.hpp"

#include <atomic>
#include <bit>
#include <cinttypes>
#include <utility>
#include <vector>

namespace macx::cpu {
namespace {

__extension__ typedef unsigned __int128 u128;
__extension__ typedef __int128 i128;

constexpr uint64_t maskFor(uint8_t size) {
    return size >= 8 ? ~uint64_t{0} : (uint64_t{1} << (size * 8)) - 1;
}
constexpr uint64_t signBit(uint8_t size) {
    return uint64_t{1} << (size * 8 - 1);
}
constexpr uint64_t signExtend(uint64_t value, uint8_t size) {
    const uint64_t sign = signBit(size);
    return ((value & maskFor(size)) ^ sign) - sign;
}
constexpr uint64_t resultFlags(uint64_t result, uint8_t size) {
    uint64_t out = 0;
    out |= (result & maskFor(size)) == 0 ? flags::ZF : 0;
    out |= (result & signBit(size)) != 0 ? flags::SF : 0;
    out |= std::popcount(static_cast<uint8_t>(result)) % 2 == 0 ? flags::PF : 0;
    return out;
}

struct AluResult {
    uint64_t value;
    uint64_t flags;
};

constexpr AluResult addWithCarry(uint64_t a, uint64_t b, bool carry, uint8_t size) {
    const uint64_t mask = maskFor(size);
    a &= mask;
    b &= mask;
    const uint64_t r = (a + b + (carry ? 1 : 0)) & mask;
    uint64_t f = resultFlags(r, size);
    f |= (r < a || (carry && r == a)) ? flags::CF : 0;
    f |= ((a ^ r) & (b ^ r) & signBit(size)) != 0 ? flags::OF : 0;
    f |= (a ^ b ^ r) & flags::AF;
    return {r, f};
}

constexpr AluResult subWithBorrow(uint64_t a, uint64_t b, bool borrow, uint8_t size) {
    const uint64_t mask = maskFor(size);
    a &= mask;
    b &= mask;
    const uint64_t r = (a - b - (borrow ? 1 : 0)) & mask;
    uint64_t f = resultFlags(r, size);
    f |= (a < b || (borrow && a == b)) ? flags::CF : 0;
    f |= ((a ^ b) & (a ^ r) & signBit(size)) != 0 ? flags::OF : 0;
    f |= (a ^ b ^ r) & flags::AF;
    return {r, f};
}

constexpr AluResult logic(uint64_t r, uint8_t size) {
    return {r & maskFor(size), resultFlags(r, size)}; // CF = OF = 0; AF is undefined, cleared here.
}

// Processor exceptions other than #PF, which arrives as GuestFault.
struct Trap {
    StopReason reason;
    const char* detail;
};

class Interpreter final : public ICpuBackend {
public:
    explicit Interpreter(GuestMemory& memory) : memory_(memory), cache_(kCacheSize) {}

    const char* name() const override { return "interpreter"; }

    StopInfo run(CpuState& state, uint64_t maxInstructions) override {
        uint64_t executed = 0;
        for (; executed < maxInstructions; ++executed) {
            StopInfo stop = stepOnce(state);
            if (stop.reason != StopReason::None) [[unlikely]] {
                stop.instructions = executed + (retired(stop.reason) ? 1 : 0);
                return stop;
            }
        }
        StopInfo stop;
        stop.reason = StopReason::InstructionLimit;
        stop.rip = state.rip;
        stop.instructions = executed;
        return stop;
    }

    StopInfo step(CpuState& state) override {
        StopInfo stop = stepOnce(state);
        stop.instructions = retired(stop.reason) ? 1 : 0;
        return stop;
    }

    void requestStop() override { stopRequested_.store(true, std::memory_order_relaxed); }

    void setTraceHook(TraceHook hook) override { trace_ = std::move(hook); }
    void setSyscallHandler(SyscallHandler handler) override { syscall_ = std::move(handler); }
    void setHostCallRange(GuestAddr base, uint64_t size, HostCallHandler handler) override {
        hostCallBase_ = base;
        hostCallSize_ = handler ? size : 0;
        hostCall_ = std::move(handler);
    }

private:
    static constexpr size_t kCacheSize = 8192;
    struct CacheEntry {
        DecodedInst inst;
        uint64_t generation = ~uint64_t{0};
    };

    static bool retired(StopReason reason) {
        return reason == StopReason::None || reason == StopReason::HookStopped ||
               reason == StopReason::Breakpoint || reason == StopReason::SoftwareInterrupt;
    }

    StopInfo stepOnce(CpuState& state) {
        StopInfo stop;
        stop.rip = state.rip;
        if (stopRequested_.load(std::memory_order_relaxed)) [[unlikely]] {
            stopRequested_.store(false, std::memory_order_relaxed);
            stop.reason = StopReason::StopRequested;
            return stop;
        }
        try {
            if (state.rip - hostCallBase_ < hostCallSize_) [[unlikely]] {
                const HookAction action = callHandler(hostCall_, state);
                stop.reason = action == HookAction::Stop    ? StopReason::HookStopped
                              : action == HookAction::Block ? StopReason::Blocked
                                                            : StopReason::None;
                return stop;
            }
            const DecodedInst* inst = fetch(state.rip, stop);
            if (inst == nullptr) {
                return stop;
            }
            if (trace_) {
                trace_(state, *inst);
            }
            stop.reason = execute(state, *inst);
            if (stop.reason == StopReason::SoftwareInterrupt) {
                stop.vector = static_cast<uint8_t>(inst->ops[0].value);
                stop.detail = strf("int 0x%02x", stop.vector);
            }
        } catch (const GuestFault& fault) {
            stop.reason = StopReason::MemoryFault;
            stop.faultAddress = fault.address();
            stop.detail = fault.what();
        } catch (const Trap& trap) {
            stop.reason = trap.reason;
            stop.detail = trap.detail;
        }
        return stop;
    }

    // Runs a handler, restoring the state if it throws.
    template <typename Handler>
    static HookAction callHandler(const Handler& handler, CpuState& state) {
        const CpuState saved = state;
        try {
            return handler(state);
        } catch (...) {
            state = saved;
            throw;
        }
    }

    // Returns the decoded instruction, or null with `stop` filled in.
    const DecodedInst* fetch(uint64_t rip, StopInfo& stop) {
        CacheEntry& entry = cache_[rip % kCacheSize];
        const uint64_t generation = memory_.codeGeneration();
        if (entry.generation == generation && entry.inst.address == rip) [[likely]] {
            return &entry.inst;
        }
        entry.generation = ~uint64_t{0};
        const DecodeStatus status = decode(memory_, rip, entry.inst);
        if (status == DecodeStatus::Ok) {
            entry.generation = generation;
            return &entry.inst;
        }
        stop.reason = status == DecodeStatus::Invalid   ? StopReason::InvalidOpcode
                      : status == DecodeStatus::TooLong ? StopReason::GeneralProtection
                                                        : StopReason::UnimplementedInstruction;
        stop.detail = "bytes:";
        for (size_t i = 0; i < entry.inst.length; ++i) {
            stop.detail += strf(" %02x", entry.inst.bytes[i]);
        }
        return nullptr;
    }

    // --- Operand access ---------------------------------------------------------------------

    static uint64_t offsetOf(const CpuState& s, const DecodedInst& inst, const Operand& op) {
        uint64_t address = op.value;
        if (op.ripRelative) {
            address += inst.next();
        }
        if (op.base != Operand::kNoReg) {
            address += s.gpr[op.base];
        }
        if (op.index != Operand::kNoReg) {
            address += s.gpr[op.index] * op.scale;
        }
        return inst.addr32 ? address & 0xFFFF'FFFF : address;
    }
    static uint64_t segmentBase(const CpuState& s, const DecodedInst& inst) {
        switch (inst.segment) {
        case Segment::None: return 0;
        case Segment::Fs: return s.fsBase;
        case Segment::Gs: return s.gsBase;
        }
        return 0;
    }
    static GuestAddr linear(const CpuState& s, const DecodedInst& inst, const Operand& op) {
        return segmentBase(s, inst) + offsetOf(s, inst, op);
    }

    uint64_t load(GuestAddr address, uint8_t size) const {
        switch (size) {
        case 1: return memory_.read<uint8_t>(address);
        case 2: return memory_.read<uint16_t>(address);
        case 4: return memory_.read<uint32_t>(address);
        default: return memory_.read<uint64_t>(address);
        }
    }
    void store(GuestAddr address, uint8_t size, uint64_t value) {
        switch (size) {
        case 1: memory_.write(address, static_cast<uint8_t>(value)); break;
        case 2: memory_.write(address, static_cast<uint16_t>(value)); break;
        case 4: memory_.write(address, static_cast<uint32_t>(value)); break;
        default: memory_.write(address, value); break;
        }
    }

    static uint64_t readGpr(const CpuState& s, uint8_t reg, uint8_t size, bool highByte = false) {
        return (s.gpr[reg] >> (highByte ? 8 : 0)) & maskFor(size);
    }
    static void writeGpr(CpuState& s, uint8_t reg, uint8_t size, uint64_t value,
                         bool highByte = false) {
        uint64_t& target = s.gpr[reg];
        if (size >= 4) {
            target = value & maskFor(size); // 32-bit writes zero the upper half.
            return;
        }
        const int shift = highByte ? 8 : 0;
        const uint64_t mask = maskFor(size) << shift;
        target = (target & ~mask) | ((value << shift) & mask);
    }

    // The operand's value, zero-extended from its size (immediates are masked likewise).
    uint64_t read(const CpuState& s, const DecodedInst& inst, const Operand& op) const {
        switch (op.kind) {
        case Operand::Kind::Reg: return readGpr(s, op.reg, op.size, op.highByte);
        case Operand::Kind::Mem: return load(linear(s, inst, op), op.size);
        case Operand::Kind::Imm: return op.value & maskFor(op.size);
        case Operand::Kind::Rel: return op.value;
        default: throw Trap{StopReason::UnimplementedInstruction, "unexpected operand kind"};
        }
    }
    void write(CpuState& s, const DecodedInst& inst, const Operand& op, uint64_t value) {
        if (op.kind == Operand::Kind::Reg) {
            writeGpr(s, op.reg, op.size, value, op.highByte);
        } else {
            store(linear(s, inst, op), op.size, value);
        }
    }

    // Reads a 16-byte operand; `aligned` enforces the #GP of MOVAPS and legacy SSE arithmetic.
    Xmm readXmm(const CpuState& s, const DecodedInst& inst, const Operand& op, bool aligned) const {
        if (op.kind == Operand::Kind::Xmm) {
            return s.xmm[op.reg];
        }
        const GuestAddr address = linear(s, inst, op);
        checkAlignment(address, aligned);
        return memory_.read<Xmm>(address);
    }
    static void checkAlignment(GuestAddr address, bool aligned) {
        if (aligned && address % 16 != 0) {
            throw Trap{StopReason::GeneralProtection, "misaligned 16-byte SSE memory operand"};
        }
    }

    static void setArithmetic(CpuState& s, uint64_t newFlags) {
        s.rflags = (s.rflags & ~flags::kArithmetic) | newFlags;
    }

    static bool condition(const CpuState& s, uint8_t code) {
        const bool cf = s.flag(flags::CF);
        const bool zf = s.flag(flags::ZF);
        const bool sf = s.flag(flags::SF);
        const bool of = s.flag(flags::OF);
        bool result = false;
        switch (code >> 1) {
        case 0: result = of; break;
        case 1: result = cf; break;
        case 2: result = zf; break;
        case 3: result = cf || zf; break;
        case 4: result = sf; break;
        case 5: result = s.flag(flags::PF); break;
        case 6: result = sf != of; break;
        case 7: result = zf || sf != of; break;
        }
        return result != ((code & 1) != 0);
    }

    // --- Instruction groups -----------------------------------------------------------------

    void push(CpuState& s, uint8_t size, uint64_t value) {
        const uint64_t rsp = s.gpr[RSP] - size;
        store(rsp, size, value);
        s.gpr[RSP] = rsp;
    }

    void alu(CpuState& s, const DecodedInst& inst) {
        const Operand& dst = inst.ops[0];
        const uint8_t size = dst.size;
        const uint64_t a = read(s, inst, dst);
        const uint64_t b = read(s, inst, inst.ops[1]);
        AluResult r{};
        bool writeBack = true;
        switch (inst.mnemonic) {
        case Mnemonic::Add: r = addWithCarry(a, b, false, size); break;
        case Mnemonic::Adc: r = addWithCarry(a, b, s.flag(flags::CF), size); break;
        case Mnemonic::Sub: r = subWithBorrow(a, b, false, size); break;
        case Mnemonic::Sbb: r = subWithBorrow(a, b, s.flag(flags::CF), size); break;
        case Mnemonic::And: r = logic(a & b, size); break;
        case Mnemonic::Or: r = logic(a | b, size); break;
        case Mnemonic::Xor: r = logic(a ^ b, size); break;
        case Mnemonic::Test: r = logic(a & b, size); writeBack = false; break;
        default: r = subWithBorrow(a, b, false, size); writeBack = false; break; // CMP
        }
        if (writeBack) {
            write(s, inst, dst, r.value);
        }
        setArithmetic(s, r.flags);
    }

    void shift(CpuState& s, const DecodedInst& inst) {
        const Operand& dst = inst.ops[0];
        const uint8_t size = dst.size;
        const unsigned bits = size * 8u;
        const uint64_t a = read(s, inst, dst);
        const auto count =
            static_cast<unsigned>(read(s, inst, inst.ops[1]) & (size == 8 ? 0x3F : 0x1F));
        if (count == 0) {
            write(s, inst, dst, a); // Flags are unchanged, but a 32-bit register is zero-extended.
            return;
        }

        uint64_t r = a;
        bool cf = s.flag(flags::CF);
        bool of = false; // Architecturally defined for count 1 only; the same formula is used here.
        bool isShift = true;
        const auto msb = [&](uint64_t v) { return (v & signBit(size)) != 0; };
        switch (inst.mnemonic) {
        case Mnemonic::Shl:
            if (count > bits) { // Only for 8- and 16-bit operands.
                r = 0;
                cf = false;
            } else {
                cf = ((a >> (bits - count)) & 1) != 0;
                r = count == 64 ? 0 : a << count;
            }
            of = msb(r) != cf;
            break;
        case Mnemonic::Shr:
            cf = ((a >> (count - 1)) & 1) != 0;
            r = a >> count;
            of = msb(a);
            break;
        case Mnemonic::Sar: {
            const auto wide = static_cast<int64_t>(signExtend(a, size));
            cf = ((wide >> (count - 1)) & 1) != 0;
            r = static_cast<uint64_t>(wide >> count);
            break;
        }
        case Mnemonic::Rol:
        case Mnemonic::Ror: {
            isShift = false;
            const bool left = inst.mnemonic == Mnemonic::Rol;
            const unsigned n = count % bits;
            if (n != 0) {
                r = left ? (a << n | a >> (bits - n)) : (a >> n | a << (bits - n));
                r &= maskFor(size);
            }
            cf = left ? (r & 1) != 0 : msb(r);
            of = left ? msb(r) != cf : msb(r) != ((r & (signBit(size) >> 1)) != 0);
            break;
        }
        default: { // RCL and RCR rotate through CF, a (bits + 1)-bit rotation.
            isShift = false;
            const bool left = inst.mnemonic == Mnemonic::Rcl;
            for (unsigned i = 0; i < count % (bits + 1); ++i) {
                const bool out = left ? msb(r) : (r & 1) != 0;
                r = left ? (r << 1 | (cf ? 1 : 0)) : (r >> 1 | (cf ? signBit(size) : 0));
                r &= maskFor(size);
                cf = out;
            }
            of = left ? msb(r) != cf : msb(r) != ((r & (signBit(size) >> 1)) != 0);
            break;
        }
        }
        write(s, inst, dst, r);
        if (isShift) {
            s.rflags &= ~(flags::ZF | flags::SF | flags::PF);
            s.rflags |= resultFlags(r, size);
        }
        s.setFlag(flags::CF, cf);
        s.setFlag(flags::OF, of);
    }

    void multiplyWide(CpuState& s, const DecodedInst& inst) {
        const Operand& src = inst.ops[0];
        const uint8_t size = src.size;
        const uint64_t a = readGpr(s, RAX, size);
        const uint64_t b = read(s, inst, src);
        uint64_t lo = 0;
        uint64_t hi = 0;
        bool overflow = false;
        if (inst.mnemonic == Mnemonic::Mul) {
            const u128 product = static_cast<u128>(a) * b;
            lo = static_cast<uint64_t>(product) & maskFor(size);
            hi = static_cast<uint64_t>(product >> (size * 8)) & maskFor(size);
            overflow = hi != 0;
        } else {
            const i128 product = static_cast<i128>(static_cast<int64_t>(signExtend(a, size))) *
                                 static_cast<int64_t>(signExtend(b, size));
            lo = static_cast<uint64_t>(product) & maskFor(size);
            hi = static_cast<uint64_t>(product >> (size * 8)) & maskFor(size);
            overflow = product != static_cast<int64_t>(signExtend(lo, size));
        }
        if (size == 1) {
            writeGpr(s, RAX, 2, hi << 8 | lo);
        } else {
            writeGpr(s, RAX, size, lo);
            writeGpr(s, RDX, size, hi);
        }
        s.setFlag(flags::CF, overflow);
        s.setFlag(flags::OF, overflow);
    }

    void multiply(CpuState& s, const DecodedInst& inst) {
        const Operand& dst = inst.ops[0];
        const bool threeOperand = inst.ops[2].kind != Operand::Kind::None;
        const uint64_t a = read(s, inst, threeOperand ? inst.ops[1] : dst);
        const uint64_t b = read(s, inst, threeOperand ? inst.ops[2] : inst.ops[1]);
        const i128 product = static_cast<i128>(static_cast<int64_t>(signExtend(a, dst.size))) *
                             static_cast<int64_t>(signExtend(b, dst.size));
        const auto lo = static_cast<uint64_t>(product);
        const bool overflow = product != static_cast<int64_t>(signExtend(lo, dst.size));
        write(s, inst, dst, lo);
        s.setFlag(flags::CF, overflow);
        s.setFlag(flags::OF, overflow);
    }

    void divide(CpuState& s, const DecodedInst& inst) {
        const Operand& src = inst.ops[0];
        const uint8_t size = src.size;
        const unsigned bits = size * 8u;
        const uint64_t divisor = read(s, inst, src);
        const Trap divideError{StopReason::DivideError, "division by zero or quotient overflow"};
        if (divisor == 0) {
            throw divideError;
        }
        const uint64_t lo = size == 1 ? readGpr(s, RAX, 1) : readGpr(s, RAX, size);
        const uint64_t hi = size == 1 ? readGpr(s, RAX, 1, true) : readGpr(s, RDX, size);
        const u128 dividend = static_cast<u128>(hi) << bits | lo;
        uint64_t quotient = 0;
        uint64_t remainder = 0;
        if (inst.mnemonic == Mnemonic::Div) {
            const u128 q = dividend / divisor;
            if (q > maskFor(size)) {
                throw divideError;
            }
            quotient = static_cast<uint64_t>(q);
            remainder = static_cast<uint64_t>(dividend % divisor);
        } else {
            const unsigned unused = 128 - bits * 2;
            const i128 n = static_cast<i128>(dividend << unused) >> unused;
            const i128 d = static_cast<int64_t>(signExtend(divisor, size));
            constexpr u128 kMinimum = static_cast<u128>(1) << 127;
            if (static_cast<u128>(n) == kMinimum && d == -1) {
                throw divideError; // Would overflow i128 itself.
            }
            const i128 q = n / d;
            if (q != static_cast<int64_t>(signExtend(static_cast<uint64_t>(q), size))) {
                throw divideError;
            }
            quotient = static_cast<uint64_t>(q);
            remainder = static_cast<uint64_t>(n % d);
        }
        if (size == 1) {
            writeGpr(s, RAX, 2, (remainder & 0xFF) << 8 | (quotient & 0xFF));
        } else {
            writeGpr(s, RAX, size, quotient);
            writeGpr(s, RDX, size, remainder);
        }
    }

    // Returns false if a stop request interrupted a REP sequence, leaving RIP at the instruction.
    bool stringOp(CpuState& s, const DecodedInst& inst) {
        if (inst.addr32) {
            throw Trap{StopReason::UnimplementedInstruction, "string operation with 67h prefix"};
        }
        const uint8_t size = inst.opSize;
        const uint64_t delta = s.flag(flags::DF) ? uint64_t{0} - size : size;
        const uint64_t sourceBase = segmentBase(s, inst); // Never applies to ES:[RDI].
        const bool repeated = inst.rep || inst.repne;
        const bool compares = inst.mnemonic == Mnemonic::Cmps || inst.mnemonic == Mnemonic::Scas;

        while (!repeated || s.gpr[RCX] != 0) {
            switch (inst.mnemonic) {
            case Mnemonic::Movs:
                store(s.gpr[RDI], size, load(sourceBase + s.gpr[RSI], size));
                s.gpr[RSI] += delta;
                s.gpr[RDI] += delta;
                break;
            case Mnemonic::Stos:
                store(s.gpr[RDI], size, s.gpr[RAX]);
                s.gpr[RDI] += delta;
                break;
            case Mnemonic::Lods:
                writeGpr(s, RAX, size, load(sourceBase + s.gpr[RSI], size));
                s.gpr[RSI] += delta;
                break;
            case Mnemonic::Cmps: {
                const uint64_t a = load(sourceBase + s.gpr[RSI], size);
                const uint64_t b = load(s.gpr[RDI], size);
                setArithmetic(s, subWithBorrow(a, b, false, size).flags);
                s.gpr[RSI] += delta;
                s.gpr[RDI] += delta;
                break;
            }
            default: { // SCAS
                const uint64_t b = load(s.gpr[RDI], size);
                setArithmetic(s, subWithBorrow(s.gpr[RAX], b, false, size).flags);
                s.gpr[RDI] += delta;
                break;
            }
            }
            if (!repeated) {
                break;
            }
            --s.gpr[RCX];
            if (compares && s.flag(flags::ZF) != inst.rep) {
                break;
            }
            if (s.gpr[RCX] != 0 && stopRequested_.load(std::memory_order_relaxed)) {
                return false;
            }
        }
        return true;
    }

    void moveXmm(CpuState& s, const DecodedInst& inst, bool aligned) {
        const Operand& dst = inst.ops[0];
        const Xmm value = readXmm(s, inst, inst.ops[1], aligned);
        if (dst.kind == Operand::Kind::Xmm) {
            s.xmm[dst.reg] = value;
        } else {
            const GuestAddr address = linear(s, inst, dst);
            checkAlignment(address, aligned);
            memory_.write(address, value);
        }
    }

    // MOVSS and MOVSD: loads zero the rest of the register, register moves preserve it.
    void moveScalar(CpuState& s, const DecodedInst& inst) {
        const Operand& dst = inst.ops[0];
        const Operand& src = inst.ops[1];
        const uint64_t mask = maskFor(dst.size);
        if (dst.kind == Operand::Kind::Mem) {
            store(linear(s, inst, dst), dst.size, s.xmm[src.reg].lo);
        } else if (src.kind == Operand::Kind::Mem) {
            s.xmm[dst.reg] = Xmm{load(linear(s, inst, src), src.size), 0};
        } else {
            Xmm& target = s.xmm[dst.reg];
            target.lo = (target.lo & ~mask) | (s.xmm[src.reg].lo & mask);
        }
    }

    StopReason execute(CpuState& s, const DecodedInst& inst) {
        const Operand& dst = inst.ops[0];
        const Operand& src = inst.ops[1];
        uint64_t next = inst.next();
        StopReason stop = StopReason::None;

        switch (inst.mnemonic) {
        case Mnemonic::Add: case Mnemonic::Or: case Mnemonic::Adc: case Mnemonic::Sbb:
        case Mnemonic::And: case Mnemonic::Sub: case Mnemonic::Xor: case Mnemonic::Cmp:
        case Mnemonic::Test:
            alu(s, inst);
            break;
        case Mnemonic::Rol: case Mnemonic::Ror: case Mnemonic::Rcl: case Mnemonic::Rcr:
        case Mnemonic::Shl: case Mnemonic::Shr: case Mnemonic::Sar:
            shift(s, inst);
            break;
        case Mnemonic::Not:
            write(s, inst, dst, ~read(s, inst, dst));
            break;
        case Mnemonic::Neg: {
            const AluResult r = subWithBorrow(0, read(s, inst, dst), false, dst.size);
            write(s, inst, dst, r.value);
            setArithmetic(s, r.flags);
            break;
        }
        case Mnemonic::Inc:
        case Mnemonic::Dec: { // CF is preserved.
            const uint64_t a = read(s, inst, dst);
            const AluResult r = inst.mnemonic == Mnemonic::Inc
                                    ? addWithCarry(a, 1, false, dst.size)
                                    : subWithBorrow(a, 1, false, dst.size);
            write(s, inst, dst, r.value);
            setArithmetic(s, (r.flags & ~flags::CF) | (s.rflags & flags::CF));
            break;
        }
        case Mnemonic::Mul:
            multiplyWide(s, inst);
            break;
        case Mnemonic::Imul:
            if (src.kind == Operand::Kind::None) {
                multiplyWide(s, inst);
            } else {
                multiply(s, inst);
            }
            break;
        case Mnemonic::Div:
        case Mnemonic::Idiv:
            divide(s, inst);
            break;

        case Mnemonic::Mov:
        case Mnemonic::Movzx:
            write(s, inst, dst, read(s, inst, src));
            break;
        case Mnemonic::Movsx:
        case Mnemonic::Movsxd:
            write(s, inst, dst, signExtend(read(s, inst, src), src.size));
            break;
        case Mnemonic::Lea:
            write(s, inst, dst, offsetOf(s, inst, src));
            break;
        case Mnemonic::Bswap:
            if (dst.size == 2) {
                throw Trap{StopReason::UnimplementedInstruction, "bswap r16 is undefined"};
            }
            write(s, inst, dst, __builtin_bswap64(s.gpr[dst.reg]) >> (dst.size == 4 ? 32 : 0));
            break;
        case Mnemonic::Xchg: { // ops[0] is the only possible memory operand: write it first.
            const uint64_t a = read(s, inst, dst);
            const uint64_t b = read(s, inst, src);
            write(s, inst, dst, b);
            write(s, inst, src, a);
            break;
        }
        case Mnemonic::Xadd: {
            const uint64_t a = read(s, inst, dst);
            const AluResult r = addWithCarry(a, read(s, inst, src), false, dst.size);
            if (dst.kind == Operand::Kind::Mem) {
                write(s, inst, dst, r.value);
                write(s, inst, src, a);
            } else {
                write(s, inst, src, a);
                write(s, inst, dst, r.value); // Last, so XADD reg, same-reg yields the sum.
            }
            setArithmetic(s, r.flags);
            break;
        }
        case Mnemonic::Cmpxchg: {
            const uint64_t current = read(s, inst, dst);
            const AluResult r = subWithBorrow(readGpr(s, RAX, dst.size), current, false, dst.size);
            const bool equal = (r.flags & flags::ZF) != 0;
            if (equal) {
                write(s, inst, dst, read(s, inst, src));
            } else if (dst.kind == Operand::Kind::Mem) {
                // Memory is written back even on failure, so a read-only page always faults. A
                // register is not: its upper half survives a failed 32-bit compare.
                write(s, inst, dst, current);
            }
            if (!equal) {
                writeGpr(s, RAX, dst.size, current);
            }
            setArithmetic(s, r.flags);
            break;
        }

        case Mnemonic::Push:
            push(s, inst.opSize, read(s, inst, dst));
            break;
        case Mnemonic::Pop: {
            const uint64_t value = load(s.gpr[RSP], inst.opSize);
            const uint64_t oldRsp = s.gpr[RSP];
            // RSP is incremented before a memory destination's address is computed.
            s.gpr[RSP] += inst.opSize;
            try {
                write(s, inst, dst, value);
            } catch (const GuestFault&) {
                s.gpr[RSP] = oldRsp;
                throw;
            }
            break;
        }
        case Mnemonic::Pushf:
            push(s, inst.opSize, s.rflags);
            break;
        case Mnemonic::Popf: {
            constexpr uint64_t kWritable = flags::kArithmetic | flags::DF | flags::NT | flags::AC |
                                           flags::ID;
            const uint64_t value = load(s.gpr[RSP], inst.opSize);
            if (value & flags::TF) {
                throw Trap{StopReason::UnimplementedInstruction, "popf setting TF (single-step)"};
            }
            const uint64_t writable = kWritable & maskFor(inst.opSize);
            s.rflags = (s.rflags & ~writable) | (value & writable);
            s.gpr[RSP] += inst.opSize;
            break;
        }
        case Mnemonic::Leave: {
            const uint64_t frame = s.gpr[RBP];
            const uint64_t value = load(frame, inst.opSize);
            s.gpr[RSP] = frame + inst.opSize;
            writeGpr(s, RBP, inst.opSize, value);
            break;
        }

        case Mnemonic::Call: {
            const uint64_t target = read(s, inst, dst);
            push(s, 8, next);
            next = target;
            break;
        }
        case Mnemonic::Ret: {
            const uint64_t target = load(s.gpr[RSP], 8);
            s.gpr[RSP] += 8 + (dst.kind == Operand::Kind::Imm ? dst.value : 0);
            next = target;
            break;
        }
        case Mnemonic::Jmp:
            next = read(s, inst, dst);
            break;
        case Mnemonic::Jcc:
            if (condition(s, inst.condition)) {
                next = dst.value;
            }
            break;
        case Mnemonic::Setcc:
            write(s, inst, dst, condition(s, inst.condition) ? 1 : 0);
            break;
        case Mnemonic::Cmovcc: { // The source is read, and a 32-bit result zero-extended, always.
            const uint64_t value = read(s, inst, src);
            write(s, inst, dst, condition(s, inst.condition) ? value : read(s, inst, dst));
            break;
        }

        case Mnemonic::Convert: {
            const auto half = static_cast<uint8_t>(inst.opSize / 2);
            writeGpr(s, RAX, inst.opSize, signExtend(readGpr(s, RAX, half), half));
            break;
        }
        case Mnemonic::ConvertDx:
            writeGpr(s, RDX, inst.opSize,
                     (s.gpr[RAX] & signBit(inst.opSize)) != 0 ? ~uint64_t{0} : 0);
            break;

        case Mnemonic::Movs: case Mnemonic::Stos: case Mnemonic::Lods:
        case Mnemonic::Cmps: case Mnemonic::Scas:
            if (!stringOp(s, inst)) {
                return StopReason::None; // The run loop sees the stop request next.
            }
            break;

        case Mnemonic::Clc: s.setFlag(flags::CF, false); break;
        case Mnemonic::Stc: s.setFlag(flags::CF, true); break;
        case Mnemonic::Cmc: s.rflags ^= flags::CF; break;
        case Mnemonic::Cld: s.setFlag(flags::DF, false); break;
        case Mnemonic::Std: s.setFlag(flags::DF, true); break;
        case Mnemonic::Nop: break;

        case Mnemonic::Int3:
            stop = StopReason::Breakpoint;
            break;
        case Mnemonic::Int:
            stop = StopReason::SoftwareInterrupt;
            break;
        case Mnemonic::Syscall: {
            if (!syscall_) {
                return StopReason::Syscall;
            }
            const auto enter = [&](CpuState& state) {
                state.gpr[RCX] = next;
                state.gpr[R11] = state.rflags;
                state.rip = next;
                return syscall_(state);
            };
            return callHandler(enter, s) == HookAction::Stop ? StopReason::HookStopped
                                                             : StopReason::None;
        }
        case Mnemonic::Ud2:
        case Mnemonic::Invalid:
            throw Trap{StopReason::InvalidOpcode, "ud2"};
        case Mnemonic::Hlt:
            throw Trap{StopReason::GeneralProtection, "privileged instruction: hlt"};

        case Mnemonic::Movups: case Mnemonic::Movupd: case Mnemonic::Movdqu:
            moveXmm(s, inst, false);
            break;
        case Mnemonic::Movaps: case Mnemonic::Movapd: case Mnemonic::Movdqa:
            moveXmm(s, inst, true);
            break;
        case Mnemonic::Movss:
        case Mnemonic::Movsd:
            moveScalar(s, inst);
            break;
        case Mnemonic::MovGprXmm:
            if (dst.kind == Operand::Kind::Xmm) {
                s.xmm[dst.reg] = Xmm{read(s, inst, src), 0};
            } else {
                write(s, inst, dst, s.xmm[src.reg].lo);
            }
            break;
        case Mnemonic::MovqXmm:
            if (dst.kind == Operand::Kind::Mem) {
                store(linear(s, inst, dst), 8, s.xmm[src.reg].lo);
            } else {
                const uint64_t lo = src.kind == Operand::Kind::Mem
                                        ? load(linear(s, inst, src), 8)
                                        : s.xmm[src.reg].lo;
                s.xmm[dst.reg] = Xmm{lo, 0};
            }
            break;
        case Mnemonic::Xorps: case Mnemonic::Xorpd: case Mnemonic::Pxor: {
            const Xmm value = readXmm(s, inst, src, true);
            s.xmm[dst.reg].lo ^= value.lo;
            s.xmm[dst.reg].hi ^= value.hi;
            break;
        }
        }
        s.rip = next;
        return stop;
    }

    GuestMemory& memory_;
    std::vector<CacheEntry> cache_;
    std::atomic<bool> stopRequested_{false};
    TraceHook trace_;
    SyscallHandler syscall_;
    HostCallHandler hostCall_;
    GuestAddr hostCallBase_ = 0;
    uint64_t hostCallSize_ = 0;
};

} // namespace

std::unique_ptr<ICpuBackend> makeInterpreter(GuestMemory& memory) {
    return std::make_unique<Interpreter>(memory);
}

} // namespace macx::cpu
