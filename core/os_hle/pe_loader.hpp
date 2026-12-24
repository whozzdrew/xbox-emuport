// PE32+ (x86-64) parser, section mapper, base relocator and import binder.
#pragma once

#include "common/guest_memory.hpp"
#include "os_hle/pe_format.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace macx::os {

// The file is not a PE32+ image this loader accepts; what() says why.
class PeFormatError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A validated PE32+ file. Header fields and section extents are bounds-checked by parse();
// directory contents are checked as they are used.
class PeFile {
public:
    static PeFile parse(std::vector<uint8_t> bytes, std::string name);
    static PeFile open(const std::string& path);

    const std::string& name() const { return name_; }
    std::span<const uint8_t> bytes() const { return bytes_; }
    const pe::FileHeader& fileHeader() const { return fileHeader_; }
    const pe::OptionalHeader64& optionalHeader() const { return optionalHeader_; }
    uint32_t optionalHeaderOffset() const { return optionalHeaderOffset_; }
    const std::vector<pe::SectionHeader>& sections() const { return sections_; }
    pe::DataDirectory directory(pe::DirectoryIndex index) const { return directories_[index]; }
    bool isDll() const { return (fileHeader_.Characteristics & pe::kFileDll) != 0; }

private:
    PeFile() = default;

    std::string name_;
    std::vector<uint8_t> bytes_;
    uint32_t optionalHeaderOffset_ = 0;
    pe::FileHeader fileHeader_{};
    pe::OptionalHeader64 optionalHeader_{};
    std::array<pe::DataDirectory, pe::kDirectoryCount> directories_{};
    std::vector<pe::SectionHeader> sections_;
};

struct ImportRef {
    std::string module;             // As spelled in the image, e.g. "KERNEL32.dll".
    std::string name;               // Empty when imported by ordinal.
    std::optional<uint16_t> ordinal;
    GuestAddr iatSlot = 0;          // The 8-byte slot that receives the resolved address.

    std::string displayName() const; // "KERNEL32.dll!WriteFile" or "foo.dll!#12"
};

// Returns the guest address to store in the import's IAT slot.
using ImportResolver = std::function<GuestAddr(const ImportRef&)>;

struct LoadedSection {
    std::string name;
    GuestAddr base = 0;
    uint64_t size = 0;
    Prot prot = Prot::None;
};

struct LoadedImage {
    std::string name;
    GuestAddr base = 0;
    uint64_t size = 0;
    int64_t relocationDelta = 0; // base - preferred ImageBase.
    GuestAddr entryPoint = 0;    // 0 if the image has none.
    uint64_t stackReserve = 0;
    std::vector<LoadedSection> sections;
    std::vector<ImportRef> imports;
    GuestAddr exceptionTable = 0; // .pdata RUNTIME_FUNCTION array, for the future unwinder.
    uint32_t exceptionTableSize = 0;
    std::optional<pe::TlsDirectory64> tls;
};

class PeLoader {
public:
    explicit PeLoader(GuestMemory& memory) : memory_(memory) {}

    // Maps the image at its preferred base, or relocates it if that range is taken; binds every
    // import through `resolve`; then applies section permissions. If this throws, nothing stays
    // mapped.
    LoadedImage load(const PeFile& file, const ImportResolver& resolve);

private:
    void mapSections(const PeFile& file, LoadedImage& image);
    void applyRelocations(const PeFile& file, const LoadedImage& image);
    void bindImports(const PeFile& file, LoadedImage& image, const ImportResolver& resolve);
    void protectSections(const PeFile& file, const LoadedImage& image);

    GuestMemory& memory_;
};

} // namespace macx::os
