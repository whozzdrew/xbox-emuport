// On-disk PE32+ structures, written from the public "PE Format" specification.
// Field names follow the specification so the two can be read side by side.
#pragma once

#include <cstddef>
#include <cstdint>

namespace macx::os::pe {

inline constexpr uint16_t kDosMagic = 0x5A4D;     // "MZ"
inline constexpr uint32_t kNtSignature = 0x4550;  // "PE\0\0"
inline constexpr uint16_t kMachineAmd64 = 0x8664;
inline constexpr uint16_t kOptionalMagic64 = 0x20B;

inline constexpr uint16_t kFileRelocsStripped = 0x0001;
inline constexpr uint16_t kFileExecutableImage = 0x0002;
inline constexpr uint16_t kFileDll = 0x2000;

inline constexpr uint32_t kSectionExecute = 0x20000000;
inline constexpr uint32_t kSectionRead = 0x40000000;
inline constexpr uint32_t kSectionWrite = 0x80000000;

inline constexpr uint64_t kOrdinalFlag64 = 0x8000'0000'0000'0000;

enum DirectoryIndex : size_t {
    kDirExport = 0,
    kDirImport = 1,
    kDirResource = 2,
    kDirException = 3, // .pdata
    kDirBaseReloc = 5,
    kDirTls = 9,
    kDirLoadConfig = 10,
    kDirIat = 12,
    kDirDelayImport = 13,
    kDirClr = 14,
    kDirectoryCount = 16,
};

enum RelocType : uint8_t {
    kRelAbsolute = 0, // Padding.
    kRelHigh = 1,
    kRelLow = 2,
    kRelHighLow = 3,
    kRelDir64 = 10,
};

struct DosHeader {
    uint16_t e_magic;
    uint16_t e_unused[29];
    uint32_t e_lfanew;
};
static_assert(sizeof(DosHeader) == 64);
static_assert(offsetof(DosHeader, e_lfanew) == 0x3C);

struct FileHeader {
    uint16_t Machine;
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
};
static_assert(sizeof(FileHeader) == 20);

struct DataDirectory {
    uint32_t VirtualAddress;
    uint32_t Size;
};
static_assert(sizeof(DataDirectory) == 8);

// Everything before the data directories, whose count is variable.
struct OptionalHeader64 {
    uint16_t Magic;
    uint8_t MajorLinkerVersion;
    uint8_t MinorLinkerVersion;
    uint32_t SizeOfCode;
    uint32_t SizeOfInitializedData;
    uint32_t SizeOfUninitializedData;
    uint32_t AddressOfEntryPoint;
    uint32_t BaseOfCode;
    uint64_t ImageBase;
    uint32_t SectionAlignment;
    uint32_t FileAlignment;
    uint16_t MajorOperatingSystemVersion;
    uint16_t MinorOperatingSystemVersion;
    uint16_t MajorImageVersion;
    uint16_t MinorImageVersion;
    uint16_t MajorSubsystemVersion;
    uint16_t MinorSubsystemVersion;
    uint32_t Win32VersionValue;
    uint32_t SizeOfImage;
    uint32_t SizeOfHeaders;
    uint32_t CheckSum;
    uint16_t Subsystem;
    uint16_t DllCharacteristics;
    uint64_t SizeOfStackReserve;
    uint64_t SizeOfStackCommit;
    uint64_t SizeOfHeapReserve;
    uint64_t SizeOfHeapCommit;
    uint32_t LoaderFlags;
    uint32_t NumberOfRvaAndSizes;
};
static_assert(sizeof(OptionalHeader64) == 112);
static_assert(offsetof(OptionalHeader64, ImageBase) == 24);

struct SectionHeader {
    char Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
};
static_assert(sizeof(SectionHeader) == 40);

struct ImportDescriptor {
    uint32_t OriginalFirstThunk; // RVA of the import lookup table; 0 with some old linkers.
    uint32_t TimeDateStamp;
    uint32_t ForwarderChain;
    uint32_t Name;
    uint32_t FirstThunk; // RVA of the import address table.
};
static_assert(sizeof(ImportDescriptor) == 20);

struct BaseRelocationBlock {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
};
static_assert(sizeof(BaseRelocationBlock) == 8);

struct TlsDirectory64 { // All fields are virtual addresses, not RVAs.
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
};
static_assert(sizeof(TlsDirectory64) == 40);

} // namespace macx::os::pe
