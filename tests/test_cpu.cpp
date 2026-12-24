#include "cpu_x86/cpu_backend.hpp"
#include "cpu_x86/decoder.hpp"
#include "tests/check.hpp"

#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

using namespace macx;
using namespace macx::cpu;

namespace {

constexpr GuestAddr kCode = 0x140001000;
constexpr GuestAddr kData = 0x200000;
constexpr GuestAddr kStackTop = 0x310000;

struct Machine {
    GuestMemory memory;
    std::unique_ptr<ICpuBackend> cpu = makeInterpreter(memory);
    CpuState state;

    explicit Machine(const std::vector<uint8_t>& code) {
        memory.map(kCode, 0x1000, Prot::Read | Prot::Write | Prot::Exec, "code");
        memory.map(kData, 0x2000, Prot::Read | Prot::Write, "data");
        memory.map(kStackTop - 0x10000, 0x10000, Prot::Read | Prot::Write, "stack");
        memory.writeBytes(kCode, code.data(), code.size());
        state.rip = kCode;
        state.gpr[RSP] = kStackTop;
    }
    StopInfo run(uint64_t limit = 100000) { return cpu->run(state, limit); }
};

std::string decodeText(const std::vector<uint8_t>& code, size_t expectedLength) {
    Machine m(code);
    DecodedInst inst;
    if (decode(m.memory, kCode, inst) != DecodeStatus::Ok) {
        return "(failed)";
    }
    CHECK(inst.length == expectedLength);
    return disassemble(inst);
}

void testDecoder() {
    const auto check = [](std::vector<uint8_t> code, const char* expected) {
        const size_t length = code.size();
        const std::string text = decodeText(code, length);
        if (text != expected) {
            std::fprintf(stderr, "expected \"%s\", got \"%s\"\n", expected, text.c_str());
        }
        CHECK(text == expected);
    };
    check({0x48, 0x89, 0xE5}, "mov rbp, rsp");
    check({0x88, 0xE0}, "mov al, ah");
    check({0x40, 0x88, 0xE0}, "mov al, spl");
    check({0x4C, 0x8B, 0x24, 0x25, 0x10, 0, 0, 0}, "mov r12, qword ptr [0x10]");
    check({0x4A, 0x8B, 0x04, 0xE1}, "mov rax, qword ptr [rcx+r12*8]");
    check({0x49, 0x8B, 0x04, 0x24}, "mov rax, qword ptr [r12]");
    check({0x41, 0x8B, 0x45, 0xF8}, "mov eax, dword ptr [r13-0x8]");
    check({0x48, 0x8D, 0x05, 0x10, 0, 0, 0}, "lea rax, [rip -> 0x140001017]");
    // RIP-relative with a trailing immediate is relative to the end of the whole instruction.
    check({0xC7, 0x05, 0x00, 0, 0, 0, 1, 0, 0, 0}, "mov dword ptr [rip -> 0x14000100a], 0x1");
    check({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0, 0, 0}, "mov rax, qword ptr gs:[0x30]");
    check({0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8}, "mov rax, 0x807060504030201");
    check({0x66, 0x81, 0xC1, 0x34, 0x12}, "add cx, 0x1234");
    check({0x48, 0x83, 0xEC, 0x28}, "sub rsp, 0x28");
    check({0x6A, 0xFF}, "push 0xffffffffffffffff");
    check({0x41, 0x57}, "push r15");
    check({0xFF, 0x15, 0, 0, 0, 0}, "call qword ptr [rip -> 0x140001006]");
    check({0xEB, 0xFE}, "jmp 0x140001000");
    check({0x0F, 0x8F, 0, 0, 0, 0}, "jg 0x140001006");
    check({0xF6, 0xC1, 0x01}, "test cl, 0x1");
    check({0x66, 0x2E, 0x0F, 0x1F, 0x84, 0, 0, 0, 0, 0}, "nop word ptr [rax+rax*1]");
    check({0xF3, 0x0F, 0x1E, 0xFA}, "nop edx"); // ENDBR64
    check({0xF3, 0x48, 0xAB}, "rep stosq");
    check({0xF0, 0x48, 0x0F, 0xB1, 0x11}, "lock cmpxchg qword ptr [rcx], rdx");
    check({0x66, 0x48, 0x0F, 0x6E, 0xC0}, "movq xmm0, rax");
    check({0x44, 0x0F, 0x11, 0x00}, "movups xmmword ptr [rax], xmm8");
    check({0x49, 0x90}, "xchg r8, rax");
    // A REX prefix that is not immediately before the opcode is ignored.
    check({0x48, 0x66, 0x89, 0xC8}, "mov ax, cx");

    const auto status = [](std::vector<uint8_t> code) {
        Machine m(code);
        DecodedInst inst;
        return decode(m.memory, kCode, inst);
    };
    CHECK(status({0x06}) == DecodeStatus::Invalid);
    CHECK(status({0x48, 0x8D, 0xC0}) == DecodeStatus::Invalid);       // LEA with a register source
    CHECK(status({0xF0, 0x01, 0xC8}) == DecodeStatus::Invalid);       // LOCK without memory
    CHECK(status({0xC5, 0xF8, 0x77}) == DecodeStatus::Unimplemented); // VZEROUPPER
    CHECK(status(std::vector<uint8_t>(16, 0x66)) == DecodeStatus::TooLong);
}

void testControlFlow() {
    // mov ecx, 5; xor eax, eax; loop: add eax, ecx; sub ecx, 1; jne loop; int3
    Machine m({0xB9, 5, 0, 0, 0, 0x31, 0xC0, 0x01, 0xC8, 0x83, 0xE9, 1, 0x75, 0xF9, 0xCC});
    StopInfo stop = m.run();
    CHECK(stop.reason == StopReason::Breakpoint);
    CHECK(stop.rip == kCode + 14 && m.state.rip == kCode + 15);
    CHECK(stop.instructions == 2 + 5 * 3 + 1);
    CHECK(m.state.gpr[RAX] == 15);

    // call +1; int3; push rbp; mov rbp, rsp; pop rbp; ret
    Machine call({0xE8, 1, 0, 0, 0, 0xCC, 0x55, 0x48, 0x89, 0xE5, 0x5D, 0xC3});
    CHECK(call.run().reason == StopReason::Breakpoint);
    CHECK(call.state.gpr[RSP] == kStackTop);
    CHECK(call.memory.read<uint64_t>(kStackTop - 8) == kCode + 5);

    // jmp self, stopped by the budget and by request.
    Machine spin({0xEB, 0xFE});
    stop = spin.run(1000);
    CHECK(stop.reason == StopReason::InstructionLimit && stop.instructions == 1000);
    spin.cpu->requestStop();
    CHECK(spin.run().reason == StopReason::StopRequested);
    CHECK(spin.cpu->step(spin.state).reason == StopReason::None);
}

void testStackSemantics() {
    Machine push({0x54, 0xCC}); // push rsp stores the old value
    push.run();
    CHECK(push.memory.read<uint64_t>(kStackTop - 8) == kStackTop);

    Machine pop({0x5C, 0xCC}); // pop rsp: the loaded value wins
    pop.state.gpr[RSP] = kStackTop - 8;
    pop.memory.write<uint64_t>(kStackTop - 8, 0x1234);
    pop.run();
    CHECK(pop.state.gpr[RSP] == 0x1234);

    Machine popMem({0x8F, 0x04, 0x24, 0xCC}); // pop [rsp] addresses with the incremented RSP
    popMem.state.gpr[RSP] = kStackTop - 16;
    popMem.memory.write<uint64_t>(kStackTop - 16, 77);
    popMem.run();
    CHECK(popMem.memory.read<uint64_t>(kStackTop - 8) == 77);

    Machine ret({0xC2, 0x10, 0x00}); // ret 16
    ret.state.gpr[RSP] = kStackTop - 0x20;
    ret.memory.write<uint64_t>(kStackTop - 0x20, 0x9999);
    CHECK(ret.cpu->step(ret.state).reason == StopReason::None);
    CHECK(ret.state.rip == 0x9999 && ret.state.gpr[RSP] == kStackTop - 0x20 + 24);
}

// Runs one instruction that must stop with `reason` and leave the state untouched.
void checkPreciseFault(std::vector<uint8_t> code, StopReason reason,
                       void (*prepare)(CpuState&) = nullptr) {
    Machine m(code);
    if (prepare != nullptr) {
        prepare(m.state);
    }
    const CpuState before = m.state;
    const StopInfo stop = m.cpu->step(m.state);
    CHECK(stop.reason == reason);
    CHECK(stop.instructions == 0);
    CHECK(m.state == before);
}

void testFaults() {
    checkPreciseFault({0x48, 0x8B, 0x00}, StopReason::MemoryFault); // mov rax, [0]
    checkPreciseFault({0x01, 0x00}, StopReason::MemoryFault);       // add [0], eax: flags intact
    checkPreciseFault({0x50}, StopReason::MemoryFault, [](CpuState& s) { s.gpr[RSP] = 8; });
    checkPreciseFault({0x8F, 0x00}, StopReason::MemoryFault,
                      [](CpuState& s) { s.gpr[RSP] = kStackTop - 8; }); // pop [0]: RSP intact
    checkPreciseFault({0xE8, 0, 0, 0, 0}, StopReason::MemoryFault,
                      [](CpuState& s) { s.gpr[RSP] = 8; });
    checkPreciseFault({0xF7, 0xF1}, StopReason::DivideError);
    checkPreciseFault({0x48, 0xF7, 0xF9}, StopReason::DivideError, [](CpuState& s) {
        s.gpr[RDX] = 0x8000000000000000; // Most negative dividend by -1.
        s.gpr[RCX] = ~uint64_t{0};
    });
    checkPreciseFault({0x0F, 0x0B}, StopReason::InvalidOpcode);
    checkPreciseFault({0xF4}, StopReason::GeneralProtection);
    checkPreciseFault({0x0F, 0xA2}, StopReason::UnimplementedInstruction); // cpuid
    checkPreciseFault({0x0F, 0x28, 0x00}, StopReason::GeneralProtection,
                      [](CpuState& s) { s.gpr[RAX] = kData + 8; }); // Misaligned movaps
    checkPreciseFault({0x0F, 0x05}, StopReason::Syscall);

    // A failed CMPXCHG still needs write access, but leaves a register destination alone.
    Machine readOnly({0x0F, 0xB1, 0x0B}); // cmpxchg [rbx], ecx
    readOnly.state.gpr[RBX] = kData;
    readOnly.state.gpr[RAX] = 1;
    readOnly.memory.protect(kData, 0x1000, Prot::Read);
    CHECK(readOnly.run().reason == StopReason::MemoryFault);
    Machine failed({0x0F, 0xB1, 0xCB, 0xCC}); // cmpxchg ebx, ecx
    failed.state.gpr[RBX] = 0x1122334455667788;
    failed.run();
    CHECK(failed.state.gpr[RBX] == 0x1122334455667788);
    CHECK(failed.state.gpr[RAX] == 0x55667788);

    Machine data({0xC3});
    data.memory.protect(kCode, 0x1000, Prot::Read);
    const StopInfo stop = data.run();
    CHECK(stop.reason == StopReason::MemoryFault && stop.faultAddress == kCode);
}

void testRepResumesAfterFault() {
    Machine m({0xF3, 0xAA, 0xCC}); // rep stosb running off the end of the data region
    m.state.gpr[RAX] = 0xAB;
    m.state.gpr[RDI] = kData + 0x1FF0;
    m.state.gpr[RCX] = 0x20;
    const StopInfo stop = m.run();
    CHECK(stop.reason == StopReason::MemoryFault && stop.faultAddress == kData + 0x2000);
    CHECK(m.state.gpr[RCX] == 0x10 && m.state.gpr[RDI] == kData + 0x2000);
    CHECK(m.state.rip == kCode);
    m.memory.map(kData + 0x2000, 0x1000, Prot::Read | Prot::Write, "more");
    CHECK(m.run().reason == StopReason::Breakpoint);
    CHECK(m.memory.read<uint8_t>(kData + 0x200F) == 0xAB);
    CHECK(m.memory.read<uint8_t>(kData + 0x2010) == 0);
}

void testSelfModifyingCode() {
    // mov al, 1; ret -- run, patch the immediate from outside, run again.
    Machine m({0xB0, 1, 0xCC});
    m.run();
    CHECK(m.state.gpr[RAX] == 1);
    m.memory.write<uint8_t>(kCode + 1, 2);
    m.state.rip = kCode;
    m.run();
    CHECK(m.state.gpr[RAX] == 2);
}

void testSegmentsAndStrings() {
    Machine teb({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0, 0, 0, 0xCC}); // mov rax, gs:[0x30]
    teb.state.gsBase = kData;
    teb.memory.write<uint64_t>(kData + 0x30, 0xDEADBEEF);
    teb.run();
    CHECK(teb.state.gpr[RAX] == 0xDEADBEEF);

    Machine scan({0xF2, 0xAE, 0xCC}); // repne scasb, i.e. strlen
    scan.memory.writeBytes(kData, "abcd", 5);
    scan.state.gpr[RDI] = kData;
    scan.state.gpr[RCX] = ~uint64_t{0};
    scan.run();
    CHECK(~scan.state.gpr[RCX] - 1 == 4);

    Machine copy({0xFD, 0xF3, 0xA4, 0xCC}); // std; rep movsb: overlapping backward copy
    copy.memory.writeBytes(kData, "12345", 5);
    copy.state.gpr[RSI] = kData + 4;
    copy.state.gpr[RDI] = kData + 5;
    copy.state.gpr[RCX] = 5;
    copy.run();
    CHECK(copy.memory.readCString(kData) == "112345");
}

void testSse() {
    // movups xmm1, [rax]; movaps [rax+16], xmm1; xorps xmm1, xmm1; movsd xmm2, [rax]; int3
    Machine m({0x0F, 0x10, 0x08, 0x0F, 0x29, 0x48, 0x10, 0x0F, 0x57, 0xC9, 0xF2, 0x0F, 0x10, 0x10,
               0xCC});
    m.state.gpr[RAX] = kData;
    m.state.xmm[2] = {5, 6};
    m.memory.write<uint64_t>(kData, 11);
    m.memory.write<uint64_t>(kData + 8, 22);
    CHECK(m.run().reason == StopReason::Breakpoint);
    CHECK(m.memory.read<uint64_t>(kData + 16) == 11 && m.memory.read<uint64_t>(kData + 24) == 22);
    CHECK((m.state.xmm[1] == Xmm{0, 0}));
    CHECK((m.state.xmm[2] == Xmm{11, 0})); // Loads clear the upper half.
}

void testHooks() {
    Machine m({0x90, 0x0F, 0x05, 0xCC}); // nop; syscall; int3
    std::string trace;
    m.cpu->setTraceHook([&](const CpuState& state, const DecodedInst& inst) {
        CHECK(state.rip == inst.address);
        trace += disassemble(inst) + ";";
    });
    m.cpu->setSyscallHandler([](CpuState& state) {
        CHECK(state.gpr[RCX] == kCode + 3);
        CHECK(state.gpr[R11] == state.rflags);
        state.gpr[RAX] = 99;
        return HookAction::Continue;
    });
    CHECK(m.run().reason == StopReason::Breakpoint);
    CHECK(m.state.gpr[RAX] == 99);
    CHECK(trace == "nop;syscall;int3;");

    // An exception from a handler propagates with the state rolled back.
    Machine thrower({0x0F, 0x05});
    thrower.cpu->setSyscallHandler([](CpuState&) -> HookAction { throw std::runtime_error("x"); });
    const CpuState before = thrower.state;
    CHECK_THROWS(thrower.run(), std::runtime_error);
    CHECK(thrower.state == before);

    Machine host({0xFF, 0xD0, 0xCC}); // call rax into the host range
    host.state.gpr[RAX] = 0x7FF000000010;
    host.cpu->setHostCallRange(0x7FF000000000, 0x100, [&](CpuState& state) {
        CHECK(state.rip == 0x7FF000000010);
        state.rip = host.memory.read<uint64_t>(state.gpr[RSP]);
        state.gpr[RSP] += 8;
        state.gpr[RAX] = 7;
        return HookAction::Continue;
    });
    CHECK(host.run().reason == StopReason::Breakpoint);
    CHECK(host.state.gpr[RAX] == 7 && host.state.gpr[RSP] == kStackTop);
}

} // namespace

int main() {
    testDecoder();
    testControlFlow();
    testStackSemantics();
    testFaults();
    testRepResumesAfterFault();
    testSelfModifyingCode();
    testSegmentsAndStrings();
    testSse();
    testHooks();
    return test::testResult();
}
