// The COM runtime, as guest code sees it.
#include "common/log.hpp"
#include "os_hle/com.hpp"
#include "tests/check.hpp"
#include "tests/guest_caller.hpp"

using namespace macx;
using namespace macx::os;

namespace {

constexpr Guid kIidUnknown = makeGuid(0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46});
constexpr Guid kIidCounter = makeGuid(0x01020304, 0x0506, 0x0708, {9, 10, 11, 12, 13, 14, 15, 16});
static_assert(kIidCounter.bytes ==
              std::array<uint8_t, 16>{4, 3, 2, 1, 6, 5, 8, 7, 9, 10, 11, 12, 13, 14, 15, 16});

struct Counter final : ComObject {
    explicit Counter(int& r) : releases(r) {}
    int& releases;
    uint64_t total = 0;
    void released() override { ++releases; }
};
struct Other final : ComObject {};

struct Fixture {
    GuestProcess process;
    test::GuestCaller guest{process};
    ComRuntime com{process, "test.dll"};
    int releases = 0;

    Fixture() {
        com.define({"ICounter",
                    {kIidCounter},
                    {{"Add",
                      [this](HleCall& call) {
                          auto& self = com.self<Counter>(call);
                          self.total += call.arg(1) + static_cast<uint64_t>(call.argFloat(2)) +
                                        static_cast<uint64_t>(call.argFloat(4));
                          call.setReturn(self.total);
                      }},
                     {"Missing", {}}}});
        com.define({"IOther", {}, {}});
        com.define({"INoUnknown", {}, {{"First", [](HleCall& call) { call.setReturn(7); }}},
                    false});
    }
    GuestAddr counter(GuestAddr parent = 0) {
        return com.create("ICounter", std::make_unique<Counter>(releases), parent);
    }
};

void testMethods() {
    Fixture f;
    const GuestAddr a = f.counter();
    const GuestAddr b = f.counter();
    CHECK(f.guest.method(3, {a, 5, 2.0f, 0, 3.0f}) == 10); // XMM2 and the stack
    CHECK(f.guest.method(3, {a, 1, 0.0f, 0, 0.0f}) == 11);
    CHECK(f.guest.method(3, {b, 1, 0.0f, 0, 0.0f}) == 1);
    const auto vtable = f.guest.memory().read<GuestAddr>(a);
    CHECK(vtable == f.guest.memory().read<GuestAddr>(b));
    CHECK(f.guest.memory().query(vtable) == Prot::Read);

    bool thrown = false;
    try {
        f.guest.method(4, {a, 0x55});
    } catch (const UnimplementedSyscallException& e) {
        thrown = e.function().find("ICounter::Missing") != std::string::npos &&
                 e.args()[1] == 0x55;
    }
    CHECK(thrown);

    const GuestAddr plain = f.com.create("INoUnknown", std::make_unique<Other>());
    CHECK(f.guest.method(0, {plain}) == 7);
}

void testReferences() {
    Fixture f;
    GuestMemory& memory = f.guest.memory();
    const GuestAddr a = f.counter();
    const GuestAddr out = f.guest.put<uint64_t>(1);
    CHECK(f.guest.hresult(0, {a, f.guest.put(kIidCounter), out}) == hresult::kOk);
    CHECK(memory.read<uint64_t>(out) == a);
    CHECK(f.guest.hresult(0, {a, f.guest.put(kIidUnknown), out}) == hresult::kOk);
    CHECK(f.guest.hresult(1, {a}) == 4);
    CHECK(f.guest.hresult(0, {a, f.guest.put(Guid{}), out}) == hresult::kNoInterface);
    CHECK(memory.read<uint64_t>(out) == 0);
    CHECK(f.guest.hresult(0, {a, f.guest.put(kIidCounter), 0}) == hresult::kPointer);
    CHECK(f.guest.release(a) == 3 && f.guest.release(a) == 2 && f.guest.release(a) == 1);
    CHECK(f.releases == 0);
    CHECK(f.guest.release(a) == 0 && f.releases == 1);

    // A child keeps its parent alive.
    const GuestAddr parent = f.counter();
    const GuestAddr child = f.counter(parent);
    CHECK(f.guest.release(parent) == 1 && f.releases == 1);
    CHECK(f.com.parentOf(child) == parent);
    CHECK(f.guest.release(child) == 0 && f.releases == 3);

    // A failed hand-over leaves nothing behind.
    CHECK(f.com.handOver(f.counter(), f.guest.put(Guid{}), out) == hresult::kNoInterface);
    CHECK_THROWS(f.com.handOver(f.counter(), f.guest.put(kIidCounter), 0x10), GuestFault);
    CHECK(f.releases == 5);
}

void testBadPointers() {
    Fixture f;
    const GuestAddr a = f.counter();
    const GuestAddr other = f.com.create("IOther", std::make_unique<Other>());
    const GuestAddr add = f.guest.memory().read<GuestAddr>(f.guest.memory().read<GuestAddr>(a) + 24);
    CHECK_THROWS(f.guest.call(add, {0}), std::runtime_error);
    CHECK_THROWS(f.guest.call(add, {other}), std::runtime_error); // The wrong type
    CHECK(f.guest.release(a) == 0);
    CHECK_THROWS(f.guest.call(add, {a}), std::runtime_error); // Use after free
}

} // namespace

int main() {
    testMethods();
    testReferences();
    testBadPointers();
    return test::testResult();
}
