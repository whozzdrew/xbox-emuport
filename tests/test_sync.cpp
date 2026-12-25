// Events and waits through the guest ABI, including events that other host threads set.
#include "os_hle/win32_constants.hpp"
#include "tests/check.hpp"
#include "tests/guest_caller.hpp"
#include "tests/image_builder.hpp"

#include <atomic>
#include <chrono>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

using namespace macx;
using namespace macx::os;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

constexpr uint32_t kInfinite = 0xFFFFFFFF;
constexpr uint32_t kTimeout = 0x102;
constexpr uint32_t kFailed = 0xFFFFFFFF;

struct Fixture {
    GuestProcess process;
    test::GuestCaller call{process};

    Fixture() { process.load(PeFile::parse(test::helloImage().build(), "test.exe")); }
    uint32_t kernel(const char* name, std::initializer_list<test::GuestCaller::Arg> args) {
        return call.import("kernel32.dll", name, args);
    }
    uint32_t event(bool manualReset, bool signaled, GuestAddr name = 0) {
        return kernel("CreateEventA", {0, manualReset, signaled, name});
    }
    uint32_t wait(uint32_t handle, uint32_t ms) {
        return kernel("WaitForSingleObject", {handle, ms});
    }
    uint32_t waitMany(const std::vector<uint64_t>& handles, bool all, uint32_t ms) {
        const GuestAddr array = call.reserve(handles.size() * 8);
        for (size_t i = 0; i < handles.size(); ++i) {
            call.memory().write<uint64_t>(array + i * 8, handles[i]);
        }
        return kernel("WaitForMultipleObjects", {handles.size(), array, all, ms});
    }
    uint32_t lastError() { return kernel("GetLastError", {}); }
};

void testSingle() {
    Fixture f;
    const uint32_t automatic = f.event(false, true);
    CHECK(automatic != 0 && f.lastError() == 0);
    CHECK(f.wait(automatic, 0) == 0 && f.wait(automatic, 0) == kTimeout); // Consumed
    CHECK(f.kernel("SetEvent", {automatic}) == 1 && f.wait(automatic, kInfinite) == 0);
    CHECK(f.kernel("SetEvent", {automatic}) == 1 && f.kernel("ResetEvent", {automatic}) == 1);
    CHECK(f.wait(automatic, 0) == kTimeout);

    const uint32_t manual = f.kernel("CreateEventExW", {0, 0, 1 | 2, 0x1F0003});
    CHECK(f.wait(manual, 0) == 0 && f.wait(manual, 0) == 0); // Stays signaled
    CHECK(f.kernel("ResetEvent", {manual}) == 1 && f.wait(manual, 0) == kTimeout);

    const auto start = Clock::now();
    CHECK(f.wait(manual, 35) == kTimeout); // Longer than one retry
    CHECK(Clock::now() - start >= milliseconds(35));
    const auto asleep = Clock::now();
    f.kernel("Sleep", {25});
    CHECK(Clock::now() - asleep >= milliseconds(25));

    CHECK(f.kernel("CloseHandle", {manual}) == 1 && f.kernel("CloseHandle", {manual}) == 0);
    CHECK(f.lastError() == win32::kErrorInvalidHandle);
    CHECK(f.wait(manual, 0) == kFailed && f.kernel("SetEvent", {manual}) == 0);
    CHECK_THROWS(f.wait(automatic, kInfinite), UnimplementedSyscallException); // Deadlock
    CHECK_THROWS(f.kernel("Sleep", {kInfinite}), UnimplementedSyscallException);
}

void testNames() {
    Fixture f;
    const GuestAddr name = f.call.reserve(8);
    f.call.memory().writeBytes(name, "Frame", 6);
    const GuestAddr wide = f.call.reserve(16);
    f.call.memory().writeBytes(wide, u"Frame", 12);
    const uint32_t first = f.event(true, false, name);
    const uint32_t second = f.kernel("CreateEventW", {0, 0, 0, wide});
    CHECK(second != first && f.lastError() == win32::kErrorAlreadyExists);
    CHECK(f.kernel("SetEvent", {second}) == 1 && f.wait(first, 0) == 0);
    CHECK(f.kernel("CloseHandle", {first}) == 1 && f.wait(second, 0) == 0);
    CHECK(f.kernel("CloseHandle", {second}) == 1);
    const uint32_t third = f.event(true, false, name); // A new event: the old one is gone.
    CHECK(f.lastError() == 0 && f.wait(third, 0) == kTimeout);
}

void testMultiple() {
    Fixture f;
    const uint32_t a = f.event(false, false);
    const uint32_t b = f.event(false, true);
    const uint32_t c = f.event(false, true);
    CHECK(f.waitMany({a, b, c}, false, 0) == 1);        // The first signaled
    CHECK(f.waitMany({a, c}, true, 0) == kTimeout);     // Must not consume c
    CHECK(f.waitMany({a, b, c}, false, 0) == 2);
    CHECK(f.kernel("SetEvent", {a}) == 1 && f.kernel("SetEvent", {b}) == 1);
    CHECK(f.waitMany({a, b}, true, kInfinite) == 0);
    CHECK(f.waitMany({a, b}, false, 0) == kTimeout);    // Both consumed
    CHECK(f.waitMany({a, a}, true, 0) == kFailed);
    CHECK(f.lastError() == win32::kErrorInvalidParameter);
    CHECK(f.waitMany({}, false, 0) == kFailed);
    CHECK(f.waitMany(std::vector<uint64_t>(65, a), false, 0) == kFailed);
    CHECK(f.waitMany({a, 0x9999}, false, 0) == kFailed);
    CHECK(f.lastError() == win32::kErrorInvalidHandle);
    CHECK_THROWS(f.waitMany({a, b}, false, kInfinite), UnimplementedSyscallException);
}

// What the GPU does: promises to set an event, and does so from its own thread.
void testHostThreads() {
    Fixture f;
    const uint32_t a = f.event(false, false);
    const uint32_t b = f.event(false, false);
    const auto eventA = f.process.events().find(a);
    const auto eventB = f.process.events().find(b);
    int completed = 0;
    for (int i = 0; i < 300; ++i) {
        eventA->expect();
        std::thread gpu([&] { eventA->fulfil(); });
        completed += f.wait(a, kInfinite) == 0 ? 1 : 0;
        gpu.join();
    }
    CHECK(completed == 300);

    eventA->expect();
    CHECK_THROWS(f.waitMany({a, b}, true, kInfinite), UnimplementedSyscallException); // Not b
    std::thread late([&] {
        std::this_thread::sleep_for(milliseconds(30));
        eventA->fulfil();
    });
    CHECK(f.waitMany({b, a}, false, kInfinite) == 1);
    late.join();

    // Closing the handle does not take the event away from the GPU.
    eventB->expect();
    CHECK(f.kernel("CloseHandle", {b}) == 1);
    eventB->fulfil();
}

} // namespace

int main() {
    testSingle();
    testNames();
    testMultiple();
    testHostThreads();
    return test::testResult();
}
