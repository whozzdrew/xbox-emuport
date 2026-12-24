// First-fit heap behind the Win32 Heap* functions. All bookkeeping lives on the host, so guest
// overruns cannot corrupt it.
#pragma once

#include "common/guest_memory.hpp"

#include <cstdint>
#include <map>
#include <optional>

namespace macx::os {

class GuestHeap {
public:
    explicit GuestHeap(GuestMemory& memory) : memory_(memory) {}

    // Returns a 16-byte-aligned block, or 0 when out of memory.
    GuestAddr allocate(uint64_t size, bool zero);
    // Returns false if `address` is not a live block.
    bool release(GuestAddr address);
    std::optional<uint64_t> sizeOf(GuestAddr address) const;

private:
    struct Block {
        uint64_t requested;
        uint64_t reserved;
    };
    static constexpr uint64_t kSegmentSize = 1 << 20;

    GuestMemory& memory_;
    std::map<GuestAddr, uint64_t> free_; // Address to size. Adjacent runs are merged.
    std::map<GuestAddr, Block> live_;
};

} // namespace macx::os
