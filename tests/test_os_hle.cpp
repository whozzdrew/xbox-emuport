#include "common/log.hpp"
#include "os_hle/guest_process.hpp"
#include "tests/check.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace macx;
using namespace macx::os;

namespace {

constexpr uint64_t kImageBase = 0x140000000;
constexpr uint32_t kText = 0x1000;
constexpr uint32_t kRdata = 0x2000;
constexpr uint32_t kDataRva = 0x3000;
constexpr uint32_t kReloc = 0x4000;
constexpr uint32_t kIat = kRdata + 0x100;
constexpr uint32_t kMessage = kRdata + 0x300;

// Builds a PE32+ image in memory: .text, .rdata (imports and a string), .data (one relocated
// pointer) and .reloc.
struct ImageBuilder {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x1400);
    std::vector<uint8_t> code;
    std::vector<std::string> imports;
    std::string module = "KERNEL32.dll";

    template <typename T>
    void put(size_t offset, const T& value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(T));
    }

    static constexpr size_t kOptional = 0x80 + 4 + sizeof(pe::FileHeader);
    static constexpr size_t kDirectories = kOptional + sizeof(pe::OptionalHeader64);
    static constexpr size_t kSections = kDirectories + 16 * sizeof(pe::DataDirectory);

    std::vector<uint8_t> build() {
        pe::DosHeader dos{};
        dos.e_magic = pe::kDosMagic;
        dos.e_lfanew = 0x80;
        put(0, dos);
        put(0x80, pe::kNtSignature);
        pe::FileHeader header{};
        header.Machine = pe::kMachineAmd64;
        header.NumberOfSections = 4;
        header.SizeOfOptionalHeader =
            sizeof(pe::OptionalHeader64) + 16 * sizeof(pe::DataDirectory);
        header.Characteristics = pe::kFileExecutableImage | 0x20;
        put(0x84, header);
        pe::OptionalHeader64 optional{};
        optional.Magic = pe::kOptionalMagic64;
        optional.AddressOfEntryPoint = kText;
        optional.ImageBase = kImageBase;
        optional.SectionAlignment = 0x1000;
        optional.FileAlignment = 0x200;
        optional.SizeOfImage = 0x5000;
        optional.SizeOfHeaders = 0x400;
        optional.Subsystem = 3;
        optional.SizeOfStackReserve = 0x100000;
        optional.NumberOfRvaAndSizes = 16;
        put(kOptional, optional);
        put(kDirectories + pe::kDirImport * 8, pe::DataDirectory{kRdata, 40});
        put(kDirectories + pe::kDirBaseReloc * 8, pe::DataDirectory{kReloc, 12});

        const auto section = [&](size_t index, const char* name, uint32_t rva, uint32_t rawSize,
                                 uint32_t raw, uint32_t characteristics) {
            pe::SectionHeader s{};
            std::memcpy(s.Name, name, std::strlen(name));
            s.VirtualSize = rva == kDataRva ? 0x1000 : rawSize;
            s.VirtualAddress = rva;
            s.SizeOfRawData = rawSize;
            s.PointerToRawData = raw;
            s.Characteristics = characteristics;
            put(kSections + index * sizeof(s), s);
        };
        section(0, ".text", kText, 0x200, 0x400, pe::kSectionRead | pe::kSectionExecute);
        section(1, ".rdata", kRdata, 0x800, 0x600, pe::kSectionRead);
        section(2, ".data", kDataRva, 0x200, 0xE00, pe::kSectionRead | pe::kSectionWrite);
        section(3, ".reloc", kReloc, 0x200, 0x1000, pe::kSectionRead);

        std::memcpy(bytes.data() + 0x400, code.data(), code.size());

        // .rdata: descriptors at 0, lookup table at 0x80, IAT at 0x100, names from 0x180.
        constexpr size_t kRaw = 0x600;
        put(kRaw, pe::ImportDescriptor{kRdata + 0x80, 0, 0, kRdata + 0x180, kIat});
        std::memcpy(bytes.data() + kRaw + 0x180, module.c_str(), module.size() + 1);
        uint32_t name = 0x1A0;
        for (size_t i = 0; i < imports.size(); ++i) {
            const uint64_t entry = imports[i][0] == '#'
                                       ? pe::kOrdinalFlag64 | std::stoul(imports[i].substr(1))
                                       : kRdata + name;
            put(kRaw + 0x80 + i * 8, entry);
            put(kRaw + 0x100 + i * 8, entry);
            std::memcpy(bytes.data() + kRaw + name + 2, imports[i].c_str(), imports[i].size() + 1);
            name += 0x20;
        }
        std::memcpy(bytes.data() + kRaw + 0x300, "hi!\n", 5);

        put(0xE00, kImageBase + kMessage); // .data: absolute pointer to the message.
        put(0x1000, pe::BaseRelocationBlock{kDataRva, 12});
        put(0x1008, static_cast<uint16_t>(pe::kRelDir64 << 12));
        put(0x100A, uint16_t{0});
        return bytes;
    }

    // Emits call [rip -> IAT slot].
    void callImport(uint32_t slot) {
        code.insert(code.end(), {0xFF, 0x15});
        rel32(kIat + slot * 8);
    }
    void rel32(uint32_t targetRva) {
        const uint32_t next = kText + static_cast<uint32_t>(code.size()) + 4;
        const uint32_t displacement = targetRva - next;
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<uint8_t>(displacement >> (i * 8)));
        }
    }
    void emit(std::initializer_list<uint8_t> data) { code.insert(code.end(), data); }
};

// GetStdHandle(-11); WriteFile(handle, message, 4, &written, NULL); return 42.
ImageBuilder helloImage() {
    ImageBuilder b;
    b.imports = {"GetStdHandle", "WriteFile"};
    b.emit({0x48, 0x83, 0xEC, 0x38});             // sub rsp, 0x38
    b.emit({0xB9, 0xF5, 0xFF, 0xFF, 0xFF});       // mov ecx, -11
    b.callImport(0);
    b.emit({0x48, 0x89, 0xC1});                   // mov rcx, rax
    b.emit({0x48, 0x8B, 0x15});                   // mov rdx, [message pointer]
    b.rel32(kDataRva);
    b.emit({0x41, 0xB8, 4, 0, 0, 0});             // mov r8d, 4
    b.emit({0x4C, 0x8D, 0x4C, 0x24, 0x30});       // lea r9, [rsp+0x30]
    b.emit({0x48, 0xC7, 0x44, 0x24, 0x20, 0, 0, 0, 0}); // mov qword [rsp+0x20], 0
    b.callImport(1);
    b.emit({0xB8, 42, 0, 0, 0});                  // mov eax, 42
    b.emit({0x48, 0x83, 0xC4, 0x38, 0xC3});       // add rsp, 0x38; ret
    return b;
}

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

} // namespace

int main() {
    setLogSink([](LogChannel, LogLevel, std::string_view) {});
    testEndToEnd();
    testRelocation();
    testUnimplementedBoundary();
    testMalformedImages();
    testMemoryApis();
    return test::testResult();
}
