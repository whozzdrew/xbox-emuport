// Builds small PE32+ images in memory for tests.
#pragma once

#include "os_hle/pe_format.hpp"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace macx::test {

namespace pe = macx::os::pe;

inline constexpr uint64_t kImageBase = 0x140000000;
inline constexpr uint32_t kText = 0x1000;
inline constexpr uint32_t kRdata = 0x2000;
inline constexpr uint32_t kDataRva = 0x3000;
inline constexpr uint32_t kReloc = 0x4000;
inline constexpr uint32_t kIat = kRdata + 0x100;
inline constexpr uint32_t kMessage = kRdata + 0x300;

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
inline ImageBuilder helloImage() {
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

} // namespace macx::test
