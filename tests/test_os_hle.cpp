#include "common/log.hpp"
#include "os_hle/guest_process.hpp"
#include "os_hle/xinput_api.hpp"
#include "tests/check.hpp"
#include "tests/image_builder.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace macx;
using namespace macx::os;
using namespace macx::test;

namespace {

PeFile parse(std::vector<uint8_t> bytes) {
    return PeFile::parse(std::move(bytes), "test.exe");
}

void testEndToEnd() {
    GuestProcess process;
    std::string output;
    process.setConsoleSink([&](std::string_view text) { output += text; });
    process.load(parse(helloImage().build()));

    const LoadedImage& image = process.image();
    CHECK(image.base == kImageBase && image.relocationDelta == 0);
    CHECK(image.sections.size() == 4 && image.imports.size() == 2);
    CHECK(image.imports[1].displayName() == "KERNEL32.dll!WriteFile");
    GuestMemory& memory = process.memory();
    CHECK(memory.query(kImageBase) == Prot::Read);
    CHECK(memory.query(kImageBase + kText) == (Prot::Read | Prot::Exec));
    CHECK(memory.query(kImageBase + kRdata) == Prot::Read);
    CHECK(memory.query(kImageBase + kDataRva) == (Prot::Read | Prot::Write));
    CHECK(process.hle().describe(memory.read<uint64_t>(kImageBase + kIat)) ==
          "KERNEL32.dll!GetStdHandle");

    // The TEB and PEB fields CRT startup reads.
    CHECK(memory.read<uint64_t>(process.state().gsBase + 0x30) == process.teb());
    CHECK(memory.read<uint64_t>(process.state().gsBase + 0x60) == process.peb());
    CHECK(memory.read<uint64_t>(process.peb() + 0x10) == kImageBase);
    CHECK(process.state().gpr[cpu::RSP] % 16 == 8);

    CHECK(process.run(1000).reason == cpu::StopReason::HookStopped);
    CHECK(output == "hi!\n");
    CHECK(process.exitCode() == 42u);
}

void testRelocation() {
    GuestMemory memory;
    CHECK(memory.map(kImageBase, 0x1000, Prot::Read, "occupied"));
    HleDispatcher hle(memory);
    const auto resolve = [&](const ImportRef& import) { return hle.resolve(import); };
    const LoadedImage image = PeLoader(memory).load(parse(helloImage().build()), resolve);
    CHECK(image.base != kImageBase);
    CHECK(memory.read<uint64_t>(image.base + kDataRva) == image.base + kMessage);
    CHECK(memory.read<uint64_t>(image.base + ImageBuilder::kOptional + 24) == image.base);

    ImageBuilder fixed = helloImage();
    std::vector<uint8_t> bytes = fixed.build();
    bytes[0x84 + 18] |= pe::kFileRelocsStripped;
    CHECK_THROWS(PeLoader(memory).load(parse(bytes), resolve), PeFormatError);
}

void testUnimplementedBoundary() {
    ImageBuilder b;
    b.module = "xgameruntime.dll";
    b.imports = {"QueryApiImpl", "#7"};
    b.emit({0x48, 0x83, 0xEC, 0x28});       // sub rsp, 0x28
    b.emit({0xB9, 0x11, 0, 0, 0});          // mov ecx, 0x11
    b.emit({0xBA, 0x22, 0, 0, 0});          // mov edx, 0x22
    b.callImport(0);
    GuestProcess process;
    process.load(parse(b.build())); // Binding succeeds; only calling fails.
    CHECK(process.image().imports[1].displayName() == "xgameruntime.dll!#7");
    bool thrown = false;
    try {
        process.run(1000);
    } catch (const UnimplementedSyscallException& e) {
        thrown = true;
        CHECK(e.function() == "xgameruntime.dll!QueryApiImpl");
        CHECK(e.args()[0] == 0x11 && e.args()[1] == 0x22);
        CHECK(e.caller() == kImageBase + kText + b.code.size());
        CHECK(process.hle().describe(process.state().rip) == e.function());
    }
    CHECK(thrown);

    ImageBuilder raw;
    raw.imports = {"ExitProcess"};
    raw.emit({0xB8, 0x55, 0, 0, 0, 0x0F, 0x05}); // mov eax, 0x55; syscall
    GuestProcess syscall;
    syscall.load(parse(raw.build()));
    CHECK_THROWS(syscall.run(1000), UnimplementedSyscallException);
    CHECK(syscall.state().rip == kImageBase + kText + 5);
}

void testMalformedImages() {
    const std::vector<uint8_t> good = helloImage().build();
    const auto rejects = [&](size_t offset, uint32_t value) {
        std::vector<uint8_t> bad = good;
        std::memcpy(bad.data() + offset, &value, sizeof(value));
        CHECK_THROWS(parse(bad), PeFormatError);
    };
    CHECK_THROWS(parse({}), PeFormatError);
    rejects(0, 0);
    rejects(0x3C, 0xFFFFFFF0);                          // e_lfanew
    rejects(0x84, 0x14C | 4 << 16);                     // i386
    rejects(ImageBuilder::kOptional + 32, 0x200);       // SectionAlignment
    rejects(ImageBuilder::kOptional + 56, 0);           // SizeOfImage
    rejects(ImageBuilder::kOptional + 60, 0x10000000);  // SizeOfHeaders
    rejects(ImageBuilder::kSections + 12, 0xFFFFF000);  // .text VirtualAddress
    rejects(ImageBuilder::kSections + 16, 0xFFFFFFFF);  // .text SizeOfRawData

    // Every truncation and a spread of corruptions must fail cleanly or load, never crash.
    GuestMemory memory;
    const auto tryLoad = [&](std::vector<uint8_t> bytes) {
        try {
            const LoadedImage image = PeLoader(memory).load(
                parse(std::move(bytes)), [](const ImportRef&) { return GuestAddr{0x1000}; });
            memory.unmap(image.base);
        } catch (const PeFormatError&) {
        }
    };
    for (size_t size = 0; size < good.size(); size += 7) {
        tryLoad({good.begin(), good.begin() + static_cast<ptrdiff_t>(size)});
    }
    uint32_t seed = 1;
    for (size_t offset = 0; offset < good.size(); ++offset) {
        for (int i = 0; i < 8; ++i) {
            seed = seed * 1664525 + 1013904223;
            std::vector<uint8_t> bad = good;
            bad[offset] = static_cast<uint8_t>(seed >> 24);
            tryLoad(std::move(bad));
        }
    }
    CHECK(!memory.regionAt(kImageBase)); // Failed loads leave nothing mapped.
}

// Calls an HLE function directly with up to four register arguments.
uint64_t callHle(GuestProcess& process, const char* name, uint64_t a = 0, uint64_t b = 0,
                 uint64_t c = 0, uint64_t d = 0) {
    cpu::CpuState& s = process.state();
    s.gpr[cpu::RCX] = a;
    s.gpr[cpu::RDX] = b;
    s.gpr[cpu::R8] = c;
    s.gpr[cpu::R9] = d;
    s.gpr[cpu::RSP] -= 8;
    process.memory().write<uint64_t>(s.gpr[cpu::RSP], 0x1234);
    s.rip = process.hle().resolve("KernelBase", name);
    CHECK(process.step().reason == cpu::StopReason::None);
    CHECK(s.rip == 0x1234);
    return s.gpr[cpu::RAX];
}

void testMemoryApis() {
    GuestProcess process;
    process.load(parse(helloImage().build()));
    GuestMemory& memory = process.memory();

    const uint64_t heap = callHle(process, "GetProcessHeap");
    CHECK(memory.read<uint64_t>(process.peb() + 0x30) == heap);
    const uint64_t a = callHle(process, "HeapAlloc", heap, 0, 100);
    const uint64_t b = callHle(process, "HeapAlloc", heap, 0, 100);
    CHECK(a != 0 && a % 16 == 0 && b >= a + 100);
    CHECK(callHle(process, "HeapSize", heap, 0, a) == 100);
    memory.write<uint64_t>(a, ~uint64_t{0});
    CHECK(callHle(process, "HeapFree", heap, 0, a) == 1);
    CHECK(callHle(process, "HeapFree", heap, 0, a) == 0); // Double free
    CHECK(callHle(process, "GetLastError") == 87);
    CHECK(callHle(process, "HeapAlloc", heap, 8, 50) == a);
    CHECK(memory.read<uint64_t>(a) == 0); // HEAP_ZERO_MEMORY clears recycled blocks.

    const uint64_t reserved = callHle(process, "VirtualAlloc", 0, 0x20000, 0x2000, 0x04);
    CHECK(reserved % 0x10000 == 0 && memory.query(reserved) == Prot::None);
    CHECK(callHle(process, "VirtualAlloc", reserved + 0x1010, 0x10, 0x1000, 0x04) ==
          reserved + 0x1000);
    CHECK(memory.query(reserved + 0x1000) == (Prot::Read | Prot::Write));
    CHECK(memory.query(reserved + 0x2000) == Prot::None);
    CHECK(callHle(process, "VirtualProtect", reserved + 0x1000, 0x1000, 0x20, a) == 1);
    CHECK(memory.read<uint32_t>(a) == 0x04);
    CHECK(memory.query(reserved + 0x1000) == (Prot::Read | Prot::Exec));
    CHECK(callHle(process, "VirtualAlloc", kImageBase, 0x1000, 0x1000, 0x04) == 0);
    CHECK(callHle(process, "VirtualFree", process.teb(), 0, 0x8000) == 0); // Not VirtualAlloc'd
    CHECK(callHle(process, "VirtualFree", reserved, 0, 0x8000) == 1);
    CHECK(!memory.regionAt(reserved));
}

void testXInput() {
    ImageBuilder b;
    b.module = "XINPUT1_4.dll";
    b.imports = {"XInputGetState"};
    b.emit({0x48, 0x83, 0xEC, 0x38});       // sub rsp, 0x38
    b.emit({0xB9, 1, 0, 0, 0});             // mov ecx, 1
    b.emit({0x48, 0x8D, 0x54, 0x24, 0x20}); // lea rdx, [rsp+0x20]
    b.callImport(0);
    b.emit({0x0F, 0xB7, 0x44, 0x24, 0x24}); // movzx eax, word [rsp+0x24]: wButtons
    b.emit({0x48, 0x83, 0xC4, 0x38, 0xC3}); // add rsp, 0x38; ret
    GuestProcess process;
    registerXInput(process.hle(), [](uint32_t user, input::XINPUT_STATE& state) {
        CHECK(user == 1);
        state.Gamepad.wButtons = input::xinput_button::kA;
        return input::kErrorSuccess;
    });
    process.load(parse(b.build()));
    process.run(1000);
    CHECK(process.exitCode() == 0x1000u);
}

} // namespace

int main() {
    setLogSink([](LogChannel, LogLevel, std::string_view) {});
    testEndToEnd();
    testRelocation();
    testUnimplementedBoundary();
    testMalformedImages();
    testMemoryApis();
    testXInput();
    return test::testResult();
}
