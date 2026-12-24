#include "os_hle/guest_heap.hpp"

#include <algorithm>
#include <new>
#include <vector>

namespace macx::os {

GuestAddr GuestHeap::allocate(uint64_t size, bool zero) {
    if (size > GuestMemory::kHighestAddress) {
        return 0;
    }
    const uint64_t reserved = std::max<uint64_t>((size + 15) & ~uint64_t{15}, 16);
    auto run = std::find_if(free_.begin(), free_.end(),
                            [&](const auto& entry) { return entry.second >= reserved; });
    if (run == free_.end()) {
        const uint64_t segment = std::max(reserved, kSegmentSize);
        try {
            const GuestAddr base = memory_.allocate(segment, Prot::Read | Prot::Write, "heap");
            run = free_.emplace(base, segment).first;
        } catch (const std::bad_alloc&) {
            return 0;
        }
    }
    const GuestAddr address = run->first;
    const uint64_t remaining = run->second - reserved;
    free_.erase(run);
    if (remaining != 0) {
        free_.emplace(address + reserved, remaining);
    }
    live_.emplace(address, Block{size, reserved});
    if (zero) {
        const std::vector<uint8_t> zeros(static_cast<size_t>(std::min<uint64_t>(reserved, 65536)));
        for (uint64_t done = 0; done < reserved;) {
            const uint64_t chunk = std::min<uint64_t>(reserved - done, zeros.size());
            memory_.writeBytes(address + done, zeros.data(), static_cast<size_t>(chunk));
            done += chunk;
        }
    }
    return address;
}

bool GuestHeap::release(GuestAddr address) {
    const auto block = live_.find(address);
    if (block == live_.end()) {
        return false;
    }
    auto run = free_.emplace(address, block->second.reserved).first;
    live_.erase(block);
    if (const auto next = std::next(run);
        next != free_.end() && run->first + run->second == next->first) {
        run->second += next->second;
        free_.erase(next);
    }
    if (run != free_.begin()) {
        const auto previous = std::prev(run);
        if (previous->first + previous->second == run->first) {
            previous->second += run->second;
            free_.erase(run);
        }
    }
    return true;
}

std::optional<uint64_t> GuestHeap::sizeOf(GuestAddr address) const {
    const auto block = live_.find(address);
    return block == live_.end() ? std::nullopt : std::optional(block->second.requested);
}

} // namespace macx::os
