#include "common/guest_memory.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <cinttypes>
#include <new>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

namespace macx {
namespace {

constexpr uint64_t alignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void release(uint8_t* host, size_t ownedSize) {
    if (ownedSize != 0) {
        ::munmap(host, ownedSize);
    }
}

} // namespace

const char* toString(Access access) {
    switch (access) {
    case Access::Read: return "read";
    case Access::Write: return "write";
    case Access::Execute: return "execute";
    }
    return "?";
}

GuestFault::GuestFault(GuestAddr address, Access access, bool mapped)
    : address_(address), access_(access), mapped_(mapped),
      message_(strf("guest %s fault at 0x%016" PRIx64 " (%s)", toString(access), address,
                    mapped ? "protection violation" : "unmapped page")) {}

GuestMemory::~GuestMemory() {
    for (auto& [base, region] : regions_) {
        release(region.host, region.hostSize);
    }
}

bool GuestMemory::isFree(GuestAddr base, uint64_t size) const {
    if (base < kLowestAddress || base > kHighestAddress || size == 0 ||
        size - 1 > kHighestAddress - base) {
        return false;
    }
    const auto next = regions_.lower_bound(base);
    if (next != regions_.end() && next->first - base < size) {
        return false;
    }
    if (next == regions_.begin()) {
        return true;
    }
    const auto previous = std::prev(next);
    return previous->first + previous->second.size <= base;
}

bool GuestMemory::map(GuestAddr base, uint64_t size, Prot prot, std::string name) {
    if (base % kPageSize != 0 || size > kMaxRegionSize) {
        return false;
    }
    size = alignUp(size, kPageSize);
    if (!isFree(base, size)) {
        return false;
    }

    Region region;
    region.size = size;
    region.pages.assign(static_cast<size_t>(size / kPageSize), prot);
    region.name = std::move(name);
    region.hostSize =
        static_cast<size_t>(alignUp(size, static_cast<uint64_t>(::sysconf(_SC_PAGESIZE))));
    void* host = ::mmap(nullptr, region.hostSize, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (host == MAP_FAILED) {
        throw std::bad_alloc();
    }
    region.host = static_cast<uint8_t*>(host);
    regions_.emplace(base, std::move(region));
    mappingsChanged();
    return true;
}

GuestAddr GuestMemory::allocate(uint64_t size, Prot prot, std::string name, GuestAddr searchBase) {
    const GuestAddr base = findFree(size, searchBase);
    if (!map(base, size, prot, std::move(name))) {
        throw std::bad_alloc();
    }
    return base;
}

GuestAddr GuestMemory::allocateAlias(void* host, uint64_t size, Prot prot, std::string name) {
    if (size % kPageSize != 0) {
        throw std::invalid_argument("aliased memory must be whole guest pages");
    }
    const GuestAddr base = findFree(size, kDefaultSearchBase);
    Region region;
    region.size = size;
    region.host = static_cast<uint8_t*>(host);
    region.pages.assign(static_cast<size_t>(size / kPageSize), prot);
    region.name = std::move(name);
    regions_.emplace(base, std::move(region));
    mappingsChanged();
    return base;
}

GuestAddr GuestMemory::findFree(uint64_t size, GuestAddr searchBase) const {
    if (size == 0 || size > kMaxRegionSize) {
        throw std::bad_alloc();
    }
    GuestAddr candidate = alignUp(std::max(searchBase, kLowestAddress), kAllocationGranularity);
    const uint64_t rounded = alignUp(size, kPageSize);
    while (candidate <= kHighestAddress) {
        if (isFree(candidate, rounded)) {
            return candidate;
        }
        // Skip past the first region that ends above the candidate.
        auto blocker = regions_.upper_bound(candidate);
        if (blocker != regions_.begin()) {
            const auto previous = std::prev(blocker);
            if (previous->first + previous->second.size > candidate) {
                blocker = previous;
            }
        }
        if (blocker == regions_.end()) {
            break;
        }
        candidate = alignUp(blocker->first + blocker->second.size, kAllocationGranularity);
    }
    throw std::bad_alloc();
}

bool GuestMemory::unmap(GuestAddr base) {
    const auto it = regions_.find(base);
    if (it == regions_.end()) {
        return false;
    }
    release(it->second.host, it->second.hostSize);
    regions_.erase(it);
    mappingsChanged();
    return true;
}

bool GuestMemory::protect(GuestAddr base, uint64_t size, Prot prot) {
    if (size == 0 || base > kHighestAddress || size - 1 > kHighestAddress - base) {
        return false;
    }
    const GuestAddr first = base & ~(kPageSize - 1);
    const GuestAddr end = alignUp(base + size, kPageSize);
    for (GuestAddr cursor = first; cursor < end;) {
        const auto it = findRegion(cursor);
        if (it == regions_.end()) {
            return false;
        }
        cursor = it->first + it->second.size;
    }
    for (GuestAddr cursor = first; cursor < end;) {
        const GuestAddr regionBase = findRegion(cursor)->first;
        Region& region = regions_.at(regionBase);
        const GuestAddr stop = std::min(end, regionBase + region.size);
        std::fill(region.pages.begin() + static_cast<ptrdiff_t>((cursor - regionBase) / kPageSize),
                  region.pages.begin() + static_cast<ptrdiff_t>((stop - regionBase) / kPageSize),
                  prot);
        cursor = stop;
    }
    mappingsChanged();
    return true;
}

std::map<GuestAddr, GuestMemory::Region>::const_iterator
GuestMemory::findRegion(GuestAddr address) const {
    auto it = regions_.upper_bound(address);
    if (it == regions_.begin()) {
        return regions_.end();
    }
    --it;
    return address - it->first < it->second.size ? it : regions_.end();
}

std::optional<Prot> GuestMemory::query(GuestAddr address) const {
    const auto it = findRegion(address);
    if (it == regions_.end()) {
        return std::nullopt;
    }
    return it->second.pages[static_cast<size_t>((address - it->first) / kPageSize)];
}

std::optional<GuestMemory::RegionInfo> GuestMemory::regionAt(GuestAddr address) const {
    const auto it = findRegion(address);
    if (it == regions_.end()) {
        return std::nullopt;
    }
    return RegionInfo{it->first, it->second.size, it->second.name};
}

const GuestMemory::TlbEntry& GuestMemory::lookupSlow(GuestAddr address, Access access) const {
    const auto it = findRegion(address);
    if (it == regions_.end()) {
        throw GuestFault(address, access, false);
    }
    const uint64_t index = (address - it->first) / kPageSize;
    const Prot prot = it->second.pages[static_cast<size_t>(index)];
    if (!permits(prot, access)) {
        throw GuestFault(address, access, true);
    }
    const uint64_t page = address / kPageSize;
    TlbEntry& entry = tlb_[page % kTlbSize];
    entry = TlbEntry{page, it->second.host + index * kPageSize, prot};
    return entry;
}

void GuestMemory::readBytes(GuestAddr address, void* out, size_t size, Access access) const {
    auto* destination = static_cast<uint8_t*>(out);
    while (size > 0) {
        const uint64_t offset = address % kPageSize;
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(size, kPageSize - offset));
        std::memcpy(destination, lookup(address, access).host + offset, chunk);
        destination += chunk;
        address += chunk;
        size -= chunk;
    }
}

void GuestMemory::writeBytes(GuestAddr address, const void* data, size_t size) {
    if (size == 0) {
        return;
    }
    // The fault address is the first inaccessible byte, as reported by the hardware.
    lookup(address, Access::Write);
    for (uint64_t offset = kPageSize - address % kPageSize; offset < size; offset += kPageSize) {
        lookup(address + offset, Access::Write);
    }
    const auto* source = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const uint64_t offset = address % kPageSize;
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(size, kPageSize - offset));
        const TlbEntry& entry = lookup(address, Access::Write);
        std::memcpy(entry.host + offset, source, chunk);
        if (any(entry.prot, Prot::Exec)) {
            ++codeGeneration_;
        }
        source += chunk;
        address += chunk;
        size -= chunk;
    }
}

std::string GuestMemory::readCString(GuestAddr address, size_t maxLength) const {
    std::string out;
    for (size_t i = 0; i < maxLength; ++i) {
        const char c = read<char>(address + i);
        if (c == '\0') {
            return out;
        }
        out.push_back(c);
    }
    throw GuestFault(address + maxLength, Access::Read, true);
}

void GuestMemory::mappingsChanged() {
    tlb_.fill(TlbEntry{});
    ++codeGeneration_;
}

} // namespace macx
