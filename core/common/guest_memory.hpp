// Guest virtual address space: a software MMU over mmap-backed host regions.
//
// Guest addresses are never host addresses. On Apple Silicon an identity mapping is not viable:
//   * __PAGEZERO reserves the low 4 GiB of every arm64 process, where non-ASLR images live;
//   * the hardware page is 16 KiB, but PE sections are protected at 4 KiB granularity;
//   * mmap(PROT_WRITE | PROT_EXEC) is refused without MAP_JIT.
// Permissions are therefore enforced here, per 4 KiB guest page. Exec is a guest-side attribute
// checked on instruction fetch; host mappings are only ever PROT_READ | PROT_WRITE because guest
// x86 bytes are data to the host CPU.
//
// Not thread-safe: one guest thread runs at a time, and debuggers inspect it while it is stopped.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace macx {

using GuestAddr = uint64_t;

enum class Prot : uint8_t { None = 0, Read = 1, Write = 2, Exec = 4 };

constexpr Prot operator|(Prot a, Prot b) {
    return static_cast<Prot>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
constexpr bool any(Prot value, Prot bits) {
    return (static_cast<uint8_t>(value) & static_cast<uint8_t>(bits)) != 0;
}

enum class Access : uint8_t { Read, Write, Execute };
const char* toString(Access access);

// Raised when a guest access hits an unmapped or insufficiently privileged page.
class GuestFault : public std::exception {
public:
    GuestFault(GuestAddr address, Access access, bool mapped);
    const char* what() const noexcept override { return message_.c_str(); }
    GuestAddr address() const { return address_; }
    Access access() const { return access_; }
    bool mapped() const { return mapped_; }

private:
    GuestAddr address_;
    Access access_;
    bool mapped_;
    std::string message_;
};

class GuestMemory {
public:
    static constexpr uint64_t kPageSize = 4096;
    static constexpr uint64_t kAllocationGranularity = 0x10000;
    static constexpr GuestAddr kLowestAddress = 0x10000;
    static constexpr GuestAddr kHighestAddress = 0x7FFF'FFFE'FFFF; // Last user-mode address on x64 NT.
    static constexpr GuestAddr kDefaultSearchBase = 0x10'0000'0000;
    static constexpr uint64_t kMaxRegionSize = uint64_t{1} << 38; // Bounds the per-page metadata.

    struct RegionInfo {
        GuestAddr base;
        uint64_t size;
        std::string name;
    };

    GuestMemory() = default;
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    // Maps zeroed pages at exactly `base`. Returns false if the range is occupied, too large or
    // out of bounds; throws std::bad_alloc if the host is out of memory. `base` must be page aligned.
    bool map(GuestAddr base, uint64_t size, Prot prot, std::string name);

    // Maps zeroed pages at the first free 64 KiB-aligned gap at or above `searchBase`.
    GuestAddr allocate(uint64_t size, Prot prot, std::string name,
                       GuestAddr searchBase = kDefaultSearchBase);

    // Like allocate(), but the guest sees `host` itself, for example a GPU buffer. `size` must be a
    // multiple of kPageSize, all of it valid until the region is unmapped, which does not free it.
    GuestAddr allocateAlias(void* host, uint64_t size, Prot prot, std::string name);

    // Releases the region that starts at `base`. Returns false if none does.
    bool unmap(GuestAddr base);

    // Sets the permissions of every page touched by the range. Returns false, changing nothing,
    // if any page is unmapped.
    bool protect(GuestAddr base, uint64_t size, Prot prot);

    std::optional<Prot> query(GuestAddr address) const;
    std::optional<RegionInfo> regionAt(GuestAddr address) const;

    template <typename T>
    T read(GuestAddr address, Access access = Access::Read) const {
        static_assert(std::is_trivially_copyable_v<T>);
        T value;
        if ((address & (kPageSize - 1)) + sizeof(T) <= kPageSize) [[likely]] {
            std::memcpy(&value, lookup(address, access).host + (address & (kPageSize - 1)),
                        sizeof(T));
        } else {
            readBytes(address, &value, sizeof(T), access);
        }
        return value;
    }

    template <typename T>
    void write(GuestAddr address, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        if ((address & (kPageSize - 1)) + sizeof(T) <= kPageSize) [[likely]] {
            const TlbEntry& entry = lookup(address, Access::Write);
            std::memcpy(entry.host + (address & (kPageSize - 1)), &value, sizeof(T));
            if (any(entry.prot, Prot::Exec)) {
                ++codeGeneration_;
            }
        } else {
            writeBytes(address, &value, sizeof(T));
        }
    }

    // Bulk accessors. Every page is checked first, so a faulting write modifies nothing.
    void readBytes(GuestAddr address, void* out, size_t size, Access access = Access::Read) const;
    void writeBytes(GuestAddr address, const void* data, size_t size);

    // Reads a NUL-terminated string; throws GuestFault if it is longer than maxLength.
    std::string readCString(GuestAddr address, size_t maxLength = 4096) const;

    // Changes whenever previously decoded instructions may be stale: a write to an executable
    // page, or any change to the mappings.
    uint64_t codeGeneration() const { return codeGeneration_; }

private:
    struct Region {
        uint64_t size = 0;
        uint8_t* host = nullptr;
        size_t hostSize = 0; // 0 if the memory belongs to someone else.
        std::vector<Prot> pages;
        std::string name;
    };
    struct TlbEntry {
        uint64_t page = ~uint64_t{0};
        uint8_t* host = nullptr;
        Prot prot = Prot::None;
    };
    static constexpr size_t kTlbSize = 512;

    static constexpr bool permits(Prot prot, Access access) {
        switch (access) {
        // As on x86 hardware, any accessible page is readable: there is no write-only page.
        case Access::Read: return prot != Prot::None;
        case Access::Write: return any(prot, Prot::Write);
        case Access::Execute: return any(prot, Prot::Exec);
        }
        return false;
    }

    const TlbEntry& lookup(GuestAddr address, Access access) const {
        const uint64_t page = address / kPageSize;
        const TlbEntry& entry = tlb_[page % kTlbSize];
        if (entry.page == page && permits(entry.prot, access)) [[likely]] {
            return entry;
        }
        return lookupSlow(address, access);
    }
    const TlbEntry& lookupSlow(GuestAddr address, Access access) const;
    std::map<GuestAddr, Region>::const_iterator findRegion(GuestAddr address) const;
    bool isFree(GuestAddr base, uint64_t size) const;
    GuestAddr findFree(uint64_t size, GuestAddr searchBase) const;
    void mappingsChanged();

    std::map<GuestAddr, Region> regions_;
    mutable std::array<TlbEntry, kTlbSize> tlb_{};
    uint64_t codeGeneration_ = 0;
};

} // namespace macx
