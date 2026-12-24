#include "os_hle/pe_loader.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>

namespace macx::os {
namespace {

constexpr uint64_t kPage = GuestMemory::kPageSize;
constexpr uint64_t kMaxImageSize = uint64_t{1} << 31;
constexpr uint32_t kMaxSections = 96; // The Windows loader's limit.

constexpr uint64_t alignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

template <typename T>
T readAt(std::span<const uint8_t> bytes, uint64_t offset, const char* what) {
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) {
        throw PeFormatError(strf("file is truncated: %s at offset 0x%" PRIx64, what, offset));
    }
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

std::string sectionName(const pe::SectionHeader& section) {
    return {section.Name, ::strnlen(section.Name, sizeof(section.Name))};
}

// The size a section occupies in memory. A zero VirtualSize means "use the raw size".
uint64_t virtualExtent(const pe::SectionHeader& section) {
    return alignUp(section.VirtualSize != 0 ? section.VirtualSize : section.SizeOfRawData, kPage);
}

Prot sectionProt(const pe::SectionHeader& section) {
    Prot prot = Prot::None;
    if (section.Characteristics & pe::kSectionRead) {
        prot = prot | Prot::Read;
    }
    if (section.Characteristics & pe::kSectionWrite) {
        prot = prot | Prot::Read | Prot::Write; // x86 has no write-only pages.
    }
    if (section.Characteristics & pe::kSectionExecute) {
        prot = prot | Prot::Exec;
    }
    return prot;
}

std::string protText(Prot prot) {
    std::string out = "---";
    out[0] = any(prot, Prot::Read) ? 'r' : '-';
    out[1] = any(prot, Prot::Write) ? 'w' : '-';
    out[2] = any(prot, Prot::Exec) ? 'x' : '-';
    return out;
}

// Validates that [rva, rva + size) lies in the image and returns its guest address.
GuestAddr rvaToGuest(const LoadedImage& image, uint64_t rva, uint64_t size, const char* what) {
    if (rva > image.size || image.size - rva < size) {
        throw PeFormatError(strf("%s RVA 0x%" PRIx64 " is outside the image", what, rva));
    }
    return image.base + rva;
}

std::string readImageString(const GuestMemory& memory, const LoadedImage& image, uint64_t rva,
                            const char* what) {
    const GuestAddr address = rvaToGuest(image, rva, 1, what);
    try {
        return memory.readCString(address, static_cast<size_t>(std::min<uint64_t>(
                                               image.size - rva, 1024)));
    } catch (const GuestFault&) {
        throw PeFormatError(strf("%s at RVA 0x%" PRIx64 " is not NUL-terminated", what, rva));
    }
}

} // namespace

PeFile PeFile::open(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("cannot open " + path);
    }
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(stream),
                               std::istreambuf_iterator<char>()};
    if (stream.bad()) {
        throw std::runtime_error("cannot read " + path);
    }
    return parse(std::move(bytes), path.substr(path.find_last_of('/') + 1));
}

PeFile PeFile::parse(std::vector<uint8_t> bytes, std::string name) {
    PeFile file;
    file.name_ = std::move(name);
    file.bytes_ = std::move(bytes);
    const std::span<const uint8_t> data = file.bytes_;

    const auto dos = readAt<pe::DosHeader>(data, 0, "DOS header");
    if (dos.e_magic != pe::kDosMagic) {
        throw PeFormatError("not a PE file: missing MZ signature");
    }
    uint64_t offset = dos.e_lfanew;
    if (readAt<uint32_t>(data, offset, "PE signature") != pe::kNtSignature) {
        throw PeFormatError("not a PE file: missing PE signature");
    }
    offset += sizeof(uint32_t);

    file.fileHeader_ = readAt<pe::FileHeader>(data, offset, "file header");
    const pe::FileHeader& header = file.fileHeader_;
    offset += sizeof(pe::FileHeader);
    if (header.Machine != pe::kMachineAmd64) {
        throw PeFormatError(strf("unsupported machine 0x%04x: only x86-64 is accepted",
                                 header.Machine));
    }
    if ((header.Characteristics & pe::kFileExecutableImage) == 0) {
        throw PeFormatError("not an executable image");
    }
    if (header.NumberOfSections == 0 || header.NumberOfSections > kMaxSections) {
        throw PeFormatError(strf("bad section count %u", header.NumberOfSections));
    }

    if (header.SizeOfOptionalHeader < sizeof(pe::OptionalHeader64)) {
        throw PeFormatError("optional header is too small for PE32+");
    }
    file.optionalHeaderOffset_ = static_cast<uint32_t>(offset);
    file.optionalHeader_ = readAt<pe::OptionalHeader64>(data, offset, "optional header");
    const pe::OptionalHeader64& optional = file.optionalHeader_;
    if (optional.Magic != pe::kOptionalMagic64) {
        throw PeFormatError(strf("optional header magic 0x%x is not PE32+", optional.Magic));
    }
    if (!std::has_single_bit(optional.SectionAlignment) || optional.SectionAlignment < kPage) {
        throw PeFormatError(strf("unsupported section alignment 0x%x", optional.SectionAlignment));
    }
    if (!std::has_single_bit(optional.FileAlignment) ||
        optional.FileAlignment > optional.SectionAlignment) {
        throw PeFormatError(strf("bad file alignment 0x%x", optional.FileAlignment));
    }
    if (optional.ImageBase % GuestMemory::kAllocationGranularity != 0) {
        throw PeFormatError("image base is not a multiple of 64 KiB");
    }
    if (optional.SizeOfImage == 0 || optional.SizeOfImage > kMaxImageSize) {
        throw PeFormatError(strf("bad image size 0x%x", optional.SizeOfImage));
    }
    if (optional.SizeOfHeaders == 0 || optional.SizeOfHeaders > data.size() ||
        optional.SizeOfHeaders > optional.SizeOfImage) {
        throw PeFormatError(strf("bad header size 0x%x", optional.SizeOfHeaders));
    }
    if (optional.AddressOfEntryPoint >= optional.SizeOfImage) {
        throw PeFormatError("entry point is outside the image");
    }

    const uint32_t directoryCount =
        std::min<uint32_t>(optional.NumberOfRvaAndSizes, pe::kDirectoryCount);
    if (header.SizeOfOptionalHeader <
        sizeof(pe::OptionalHeader64) + directoryCount * sizeof(pe::DataDirectory)) {
        throw PeFormatError("data directories overrun the optional header");
    }
    for (uint32_t i = 0; i < directoryCount; ++i) {
        file.directories_[i] = readAt<pe::DataDirectory>(
            data, offset + sizeof(pe::OptionalHeader64) + i * sizeof(pe::DataDirectory),
            "data directory");
    }
    if (file.directory(pe::kDirClr).Size != 0) {
        throw PeFormatError(".NET images are not supported");
    }

    offset += header.SizeOfOptionalHeader;
    uint64_t previousEnd = alignUp(optional.SizeOfHeaders, kPage);
    for (uint32_t i = 0; i < header.NumberOfSections; ++i) {
        const auto section = readAt<pe::SectionHeader>(
            data, offset + i * sizeof(pe::SectionHeader), "section header");
        const std::string label = sectionName(section);
        if (section.VirtualAddress % kPage != 0 || section.VirtualAddress < previousEnd) {
            throw PeFormatError(strf("section %s is misaligned or overlaps", label.c_str()));
        }
        const uint64_t end = section.VirtualAddress + virtualExtent(section);
        if (end > alignUp(optional.SizeOfImage, kPage)) {
            throw PeFormatError(strf("section %s is outside the image", label.c_str()));
        }
        if (section.PointerToRawData != 0 &&
            uint64_t{section.PointerToRawData} + section.SizeOfRawData > data.size()) {
            throw PeFormatError(strf("section %s: raw data is truncated", label.c_str()));
        }
        previousEnd = end;
        file.sections_.push_back(section);
    }
    return file;
}

std::string ImportRef::displayName() const {
    return ordinal ? strf("%s!#%u", module.c_str(), *ordinal) : module + "!" + name;
}

LoadedImage PeLoader::load(const PeFile& file, const ImportResolver& resolve) {
    const pe::OptionalHeader64& optional = file.optionalHeader();
    LoadedImage image;
    image.name = file.name();
    image.size = alignUp(optional.SizeOfImage, kPage);
    image.stackReserve = optional.SizeOfStackReserve;

    // Writable while loading; protectSections() applies the final permissions.
    constexpr Prot kLoading = Prot::Read | Prot::Write;
    if (memory_.map(optional.ImageBase, image.size, kLoading, image.name)) {
        image.base = optional.ImageBase;
    } else {
        if ((file.fileHeader().Characteristics & pe::kFileRelocsStripped) != 0 ||
            file.directory(pe::kDirBaseReloc).Size == 0) {
            throw PeFormatError(strf("preferred base 0x%" PRIx64
                                     " is unavailable and the image has no relocations",
                                     optional.ImageBase));
        }
        image.base = memory_.allocate(image.size, kLoading, image.name);
    }
    image.relocationDelta = static_cast<int64_t>(image.base - optional.ImageBase);

    try {
        mapSections(file, image);
        applyRelocations(file, image);
        bindImports(file, image, resolve);

        if (optional.AddressOfEntryPoint != 0) {
            image.entryPoint = image.base + optional.AddressOfEntryPoint;
        }
        if (const auto dir = file.directory(pe::kDirException); dir.Size != 0) {
            image.exceptionTable = rvaToGuest(image, dir.VirtualAddress, dir.Size, "exception");
            image.exceptionTableSize = dir.Size;
        }
        if (const auto dir = file.directory(pe::kDirTls); dir.Size != 0) {
            // Read from memory rather than the file: its addresses have been relocated.
            image.tls = memory_.read<pe::TlsDirectory64>(
                rvaToGuest(image, dir.VirtualAddress, sizeof(pe::TlsDirectory64), "TLS"));
        }
        protectSections(file, image);
    } catch (...) {
        memory_.unmap(image.base);
        throw;
    }

    log(LogChannel::Loader, LogLevel::Info,
        strf("%s: base 0x%" PRIx64 " (delta 0x%" PRIx64 "), size 0x%" PRIx64
             ", entry 0x%" PRIx64 ", %zu imports",
             image.name.c_str(), image.base, static_cast<uint64_t>(image.relocationDelta),
             image.size, image.entryPoint, image.imports.size()));
    for (const LoadedSection& section : image.sections) {
        log(LogChannel::Loader, LogLevel::Info,
            strf("  %-8s 0x%" PRIx64 "-0x%" PRIx64 " %s", section.name.c_str(), section.base,
                 section.base + section.size, protText(section.prot).c_str()));
    }
    return image;
}

void PeLoader::mapSections(const PeFile& file, LoadedImage& image) {
    const pe::OptionalHeader64& optional = file.optionalHeader();
    memory_.writeBytes(image.base, file.bytes().data(), optional.SizeOfHeaders);
    // As Windows does, record the actual base in the mapped headers. A malformed file can claim
    // headers that end before the optional header does.
    const uint64_t imageBaseField =
        file.optionalHeaderOffset() + offsetof(pe::OptionalHeader64, ImageBase);
    if (imageBaseField + sizeof(uint64_t) > optional.SizeOfHeaders) {
        throw PeFormatError("optional header is outside the mapped headers");
    }
    memory_.write<uint64_t>(image.base + imageBaseField, image.base);

    for (const pe::SectionHeader& section : file.sections()) {
        const uint64_t extent = virtualExtent(section);
        if (extent == 0) {
            continue;
        }
        const GuestAddr base = image.base + section.VirtualAddress;
        if (section.PointerToRawData != 0) {
            const uint64_t size = std::min<uint64_t>(section.SizeOfRawData, extent);
            memory_.writeBytes(base, file.bytes().data() + section.PointerToRawData,
                               static_cast<size_t>(size));
        }
        image.sections.push_back({sectionName(section), base, extent, sectionProt(section)});
    }
}

void PeLoader::applyRelocations(const PeFile& file, const LoadedImage& image) {
    const pe::DataDirectory dir = file.directory(pe::kDirBaseReloc);
    if (image.relocationDelta == 0 || dir.Size == 0) {
        return;
    }
    const auto delta = static_cast<uint64_t>(image.relocationDelta);
    const GuestAddr table = rvaToGuest(image, dir.VirtualAddress, dir.Size, "relocation table");

    size_t applied = 0;
    for (uint64_t offset = 0; offset + sizeof(pe::BaseRelocationBlock) <= dir.Size;) {
        const auto block = memory_.read<pe::BaseRelocationBlock>(table + offset);
        if (block.SizeOfBlock == 0) {
            break; // Some linkers pad the directory with zeros.
        }
        if (block.SizeOfBlock < sizeof(block) || block.SizeOfBlock > dir.Size - offset) {
            throw PeFormatError("corrupt relocation block");
        }
        for (uint64_t at = sizeof(block); at + 2 <= block.SizeOfBlock; at += 2) {
            const auto entry = memory_.read<uint16_t>(table + offset + at);
            const uint64_t rva = uint64_t{block.VirtualAddress} + (entry & 0xFFF);
            const auto patch = [&]<typename T>(T addend) {
                const GuestAddr target = rvaToGuest(image, rva, sizeof(T), "relocation target");
                memory_.write<T>(target, static_cast<T>(memory_.read<T>(target) + addend));
                ++applied;
            };
            switch (entry >> 12) {
            case pe::kRelAbsolute: break;
            case pe::kRelHigh: patch(static_cast<uint16_t>(delta >> 16)); break;
            case pe::kRelLow: patch(static_cast<uint16_t>(delta)); break;
            case pe::kRelHighLow: patch(static_cast<uint32_t>(delta)); break;
            case pe::kRelDir64: patch(delta); break;
            default:
                throw PeFormatError(strf("unsupported relocation type %d", entry >> 12));
            }
        }
        offset += block.SizeOfBlock;
    }
    log(LogChannel::Loader, LogLevel::Info,
        strf("%s: applied %zu relocations", image.name.c_str(), applied));
}

void PeLoader::bindImports(const PeFile& file, LoadedImage& image, const ImportResolver& resolve) {
    const pe::DataDirectory dir = file.directory(pe::kDirImport);
    if (dir.Size == 0) {
        return;
    }
    // The table ends at an all-zero descriptor; the directory size is not reliable.
    for (uint64_t rva = dir.VirtualAddress;; rva += sizeof(pe::ImportDescriptor)) {
        const auto descriptor = memory_.read<pe::ImportDescriptor>(
            rvaToGuest(image, rva, sizeof(pe::ImportDescriptor), "import descriptor"));
        if (descriptor.Name == 0 || descriptor.FirstThunk == 0) {
            break;
        }
        const std::string module =
            readImageString(memory_, image, descriptor.Name, "import module name");
        const uint64_t lookup =
            descriptor.OriginalFirstThunk != 0 ? descriptor.OriginalFirstThunk
                                               : descriptor.FirstThunk;
        for (uint64_t index = 0;; ++index) {
            const uint64_t thunk = memory_.read<uint64_t>(
                rvaToGuest(image, lookup + index * 8, 8, "import lookup entry"));
            if (thunk == 0) {
                break;
            }
            ImportRef import;
            import.module = module;
            import.iatSlot =
                rvaToGuest(image, descriptor.FirstThunk + index * 8, 8, "import address slot");
            if ((thunk & pe::kOrdinalFlag64) != 0) {
                import.ordinal = static_cast<uint16_t>(thunk);
            } else {
                // IMAGE_IMPORT_BY_NAME: a 16-bit hint, then the name.
                import.name =
                    readImageString(memory_, image, (thunk & 0x7FFF'FFFF) + 2, "import name");
            }
            memory_.write<uint64_t>(import.iatSlot, resolve(import));
            image.imports.push_back(std::move(import));
        }
    }
}

void PeLoader::protectSections(const PeFile& file, const LoadedImage& image) {
    // Alignment gaps between sections are inaccessible, as under Windows.
    memory_.protect(image.base, image.size, Prot::None);
    memory_.protect(image.base, file.optionalHeader().SizeOfHeaders, Prot::Read);
    for (const LoadedSection& section : image.sections) {
        memory_.protect(section.base, section.size, section.prot);
    }
}

} // namespace macx::os
