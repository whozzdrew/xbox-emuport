#include "common/guest_memory.hpp"
#include "tests/check.hpp"

#include <new>

using namespace macx;

int main() {
    constexpr Prot kRw = Prot::Read | Prot::Write;
    constexpr GuestAddr kBase = 0x140000000;
    GuestMemory memory;

    CHECK(memory.map(kBase, 0x3000, kRw, "a"));
    CHECK(!memory.map(kBase + 0x2000, 0x1000, kRw, "overlap"));
    CHECK(!memory.map(kBase - 0x1000, 0x2000, kRw, "overlap"));
    CHECK(!memory.map(0, 0x1000, kRw, "null page"));
    CHECK(!memory.map(kBase + 0x4800, 0x1000, kRw, "misaligned"));
    CHECK(!memory.map(GuestMemory::kHighestAddress & ~uint64_t{0xFFF}, 0x2000, kRw, "too high"));

    // Accesses that straddle a page, with a protection change at 4 KiB granularity.
    memory.write<uint64_t>(kBase + 0xFFC, 0x1122334455667788);
    CHECK(memory.read<uint64_t>(kBase + 0xFFC) == 0x1122334455667788);
    CHECK(memory.protect(kBase + 0x1000, 0x1000, Prot::Read));
    CHECK_THROWS(memory.write<uint64_t>(kBase + 0xFFC, 0), GuestFault);
    CHECK(memory.read<uint64_t>(kBase + 0xFFC) == 0x1122334455667788); // Nothing was written.
    try {
        memory.write<uint64_t>(kBase + 0xFFC, 0);
    } catch (const GuestFault& fault) {
        CHECK(fault.address() == kBase + 0x1000);
        CHECK(fault.access() == Access::Write);
        CHECK(fault.mapped());
    }
    CHECK_THROWS(memory.read<uint8_t>(kBase, Access::Execute), GuestFault);
    CHECK_THROWS(memory.read<uint8_t>(kBase + 0x3000), GuestFault);
    CHECK_THROWS(memory.read<uint8_t>(0), GuestFault);
    CHECK(!memory.protect(kBase + 0x2000, 0x2000, Prot::None)); // Partly unmapped.
    CHECK(memory.query(kBase + 0x2000) == kRw);

    // Protection spanning adjacent regions.
    CHECK(memory.map(kBase + 0x3000, 0x1000, kRw, "b"));
    CHECK(memory.protect(kBase + 0x2000, 0x2000, Prot::Read));
    CHECK(memory.query(kBase + 0x2000) == Prot::Read);
    CHECK(memory.query(kBase + 0x3000) == Prot::Read);

    // Only writes to executable pages, and mapping changes, invalidate decoded code.
    CHECK(memory.map(0x500000, 0x2000, kRw | Prot::Exec, "code"));
    uint64_t generation = memory.codeGeneration();
    memory.write<uint8_t>(kBase, 1);
    CHECK(memory.codeGeneration() == generation);
    memory.write<uint8_t>(0x500000, 1);
    CHECK(memory.codeGeneration() != generation);

    // Allocation skips occupied ranges; a stale TLB entry must not survive unmap.
    const GuestAddr first = memory.allocate(0x1000, kRw, "x", kBase);
    CHECK(first == kBase + 0x10000);
    memory.write<uint32_t>(first, 42);
    CHECK(memory.unmap(first));
    CHECK(!memory.unmap(first));
    CHECK_THROWS(memory.read<uint32_t>(first), GuestFault);
    CHECK(memory.allocate(0x1000, kRw, "y", kBase) == first);
    CHECK(memory.read<uint32_t>(first) == 0);
    CHECK_THROWS(memory.allocate(~uint64_t{0}, kRw, "huge"), std::bad_alloc);

    memory.writeBytes(first, "hello", 6);
    CHECK(memory.readCString(first) == "hello");
    CHECK_THROWS(memory.readCString(first, 3), GuestFault);

    // An alias shares host memory both ways, and unmapping it leaves that memory alone.
    alignas(8) static uint8_t shared[2 * GuestMemory::kPageSize];
    const GuestAddr alias = memory.allocateAlias(shared, sizeof(shared), kRw, "alias");
    memory.write<uint32_t>(alias + GuestMemory::kPageSize - 2, 0x44332211); // Crosses a page.
    CHECK(shared[GuestMemory::kPageSize - 2] == 0x11 && shared[GuestMemory::kPageSize + 1] == 0x44);
    shared[5] = 99;
    CHECK(memory.read<uint8_t>(alias + 5) == 99);
    CHECK_THROWS(memory.read<uint8_t>(alias + sizeof(shared)), GuestFault);
    CHECK(memory.unmap(alias));
    CHECK_THROWS(memory.read<uint8_t>(alias), GuestFault);
    CHECK(shared[5] == 99);
    return test::testResult();
}
