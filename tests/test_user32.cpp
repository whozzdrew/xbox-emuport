// Windows and messages, and the guest callbacks that they need.
#include "os_hle/user32_api.hpp"
#include "os_hle/win32_constants.hpp"
#include "tests/check.hpp"
#include "tests/guest_caller.hpp"
#include "tests/image_builder.hpp"

#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace macx;
using namespace macx::os;

namespace {

constexpr uint32_t kUseDefault = 0x80000000;
constexpr uint32_t kOverlapped = 0x00CF0000;
constexpr uint32_t kVisible = 0x10000000;

struct Received {
    uint64_t window;
    uint32_t message;
    uint64_t wParam;
    uint64_t lParam;
};

// Windows whose procedure is a host function, called through the interpreter like guest code.
struct Fixture {
    GuestProcess process;
    std::shared_ptr<InputQueue> input;
    std::shared_ptr<WindowManager> windows = registerUser32(process, input);
    test::GuestCaller call{process};
    std::vector<Received> received;
    // Handles a message. False passes it on to DefWindowProcA.
    std::function<bool(HleCall&, const Received&)> handler;
    GuestAddr message = call.reserve(48);
    GuestAddr className = 0;

    explicit Fixture(std::shared_ptr<InputQueue> source = nullptr) : input(std::move(source)) {
        process.load(PeFile::parse(test::helloImage().build(), "test.exe")); // For GetLastError.
        process.hle().add("test.dll", "procedure", [this](HleCall& c) {
            const Received r{c.arg(0), c.arg32(1), c.arg(2), c.arg(3)};
            CHECK(c.cpu().gpr[cpu::RSP] % 16 == 8);
            // Home space belongs to the callee, which may overwrite it.
            for (uint64_t i = 1; i <= 4; ++i) {
                memory().write<uint64_t>(c.cpu().gpr[cpu::RSP] + i * 8, ~uint64_t{0});
            }
            received.push_back(r);
            if (handler && handler(c, r)) {
                return;
            }
            c.callGuest(process.hle().resolve("user32.dll", "DefWindowProcA"),
                        {r.window, r.message, r.wParam, r.lParam},
                        [](HleCall& resumed, uint64_t result) { resumed.setReturn(result); });
        });
        className = text("MacXTest");
        CHECK(registerClass(className) >= 0xC000);
    }
    GuestMemory& memory() { return process.memory(); }
    GuestAddr text(const std::string& value) {
        const GuestAddr address = call.reserve(value.size() + 1);
        memory().writeBytes(address, value.c_str(), value.size() + 1);
        return address;
    }
    GuestAddr procedure() { return process.hle().resolve("test.dll", "procedure"); }
    uint32_t registerClass(GuestAddr name, uint32_t style = 0) {
        const GuestAddr desc = call.reserve(80);
        memory().write<uint32_t>(desc, 80);
        memory().write<uint32_t>(desc + 4, style);
        memory().write<uint64_t>(desc + 8, procedure());
        memory().write<uint64_t>(desc + 64, name);
        return user("RegisterClassExA", {desc});
    }
    uint32_t user(const char* name, std::initializer_list<test::GuestCaller::Arg> args) {
        return call.import("user32.dll", name, args);
    }
    uint32_t create(uint32_t style, GuestAddr name, GuestAddr parameter = 0) {
        return user("CreateWindowExA", {0, name, text("Title"), style, kUseDefault, 0, 640, 360, 0,
                                        0, 0x140000000, parameter});
    }
    uint32_t lastError() { return call.import("kernel32.dll", "GetLastError", {}); }
    std::vector<uint32_t> takeMessages() {
        std::vector<uint32_t> out;
        for (const Received& r : std::exchange(received, {})) {
            out.push_back(r.message);
        }
        return out;
    }
};
using Messages = std::vector<uint32_t>;

void testCreation() {
    Fixture f;
    CHECK(f.registerClass(f.text("MACXTEST")) == 0); // Names ignore case.
    CHECK(f.lastError() == win32::kErrorClassAlreadyExists);
    CHECK(f.create(kOverlapped, f.text("Other")) == 0);
    CHECK(f.lastError() == win32::kErrorCannotFindWindowClass);

    f.handler = [&](HleCall&, const Received& r) {
        if (r.message == 0x81 || r.message == 1) { // CREATESTRUCT
            CHECK(f.memory().read<uint64_t>(r.lParam) == 0x1234);
            CHECK(f.memory().read<uint64_t>(r.lParam + 8) == 0x140000000);
            CHECK(f.memory().read<int32_t>(r.lParam + 32) == 360);
            CHECK(f.memory().read<int32_t>(r.lParam + 36) == 640);
            CHECK(f.memory().readCString(f.memory().read<uint64_t>(r.lParam + 56)) == "Title");
            CHECK(f.windows->find(r.window) != nullptr);
        }
        return false;
    };
    const uint32_t window = f.create(kOverlapped, f.className, 0x1234);
    CHECK(window != 0 && f.takeMessages() == (Messages{0x81, 1}));
    CHECK(f.user("IsWindow", {window}) == 1 && f.user("IsWindowVisible", {window}) == 0);
    const GuestAddr rect = f.call.reserve(16);
    CHECK(f.user("GetClientRect", {window, rect}) == 1);
    CHECK(f.memory().read<int32_t>(rect + 8) == 640 && f.memory().read<int32_t>(rect + 12) == 360);

    CHECK(f.user("ShowWindow", {window, 10}) == 0);
    CHECK(f.received.back().message == 3);
    CHECK(f.received.at(f.received.size() - 2).lParam == (360u << 16 | 640));
    CHECK(f.takeMessages() == (Messages{0x18, 0x1C, 6, 7, 5, 3}));
    CHECK(f.user("ShowWindow", {window, 5}) == 1 && f.received.empty());
    CHECK(f.user("ShowWindow", {window, 0}) == 1);
    CHECK(f.user("ShowWindow", {window, 4}) == 0); // WM_SIZE only comes the first time.
    CHECK(f.takeMessages() == (Messages{0x18, 0x18}));
    CHECK_THROWS(f.user("ShowWindow", {window, 3}), UnimplementedSyscallException);

    CHECK(f.user("DestroyWindow", {window}) == 1);
    CHECK(f.takeMessages() == (Messages{2, 0x82}));
    CHECK(f.windows->find(window) == nullptr && f.user("DestroyWindow", {window}) == 0);
    CHECK(f.lastError() == win32::kErrorInvalidWindowHandle);

    CHECK(f.create(kOverlapped | kVisible, f.className, 0x1234) != 0);
    CHECK(f.takeMessages() == (Messages{0x81, 1, 0x18, 0x1C, 6, 7, 5, 3}));
}

void testRefusedCreation() {
    Fixture f;
    f.handler = [](HleCall& c, const Received& r) {
        c.setReturn(0);
        return r.message == 0x81;
    };
    CHECK(f.create(kOverlapped, f.className) == 0);
    CHECK(f.takeMessages() == (Messages{0x81, 0x82}));
    f.handler = [](HleCall& c, const Received& r) {
        c.setReturn(~uint64_t{0});
        return r.message == 1;
    };
    CHECK(f.create(kOverlapped | kVisible, f.className) == 0);
    CHECK(f.takeMessages() == (Messages{0x81, 1, 2, 0x82}));
}

void testMessages() {
    Fixture f;
    const uint32_t window = f.create(kOverlapped | kVisible, f.className);
    f.received.clear();
    const auto field = [&](uint64_t offset) { return f.memory().read<uint32_t>(f.message + offset); };

    CHECK(f.user("PostMessageA", {window, 0x8001, 5, 6}) == 1);
    CHECK(f.user("PeekMessageA", {f.message, 0, 0x8002, 0x8003, 1}) == 0); // Filtered out
    CHECK(f.user("PeekMessageA", {f.message, 0, 0, 0, 0}) == 1 && field(8) == 0x8001);
    CHECK(f.user("GetMessageA", {f.message, 0, 0, 0}) == 1);
    CHECK(field(0) == window && field(8) == 0x8001 && field(16) == 5 && field(24) == 6);
    f.handler = [](HleCall& c, const Received& r) {
        c.setReturn(77);
        return r.message == 0x8001;
    };
    CHECK(f.user("TranslateMessage", {f.message}) == 0);
    CHECK(f.user("DispatchMessageA", {f.message}) == 77);
    CHECK(f.received.back().wParam == 5 && f.received.back().lParam == 6);
    CHECK(f.user("SendMessageA", {window, 0x8001, 1, 2}) == 77 && f.received.back().wParam == 1);

    // WM_PAINT keeps coming until something paints.
    CHECK(f.user("GetMessageA", {f.message, 0, 0, 0}) == 1 && field(8) == 0xF);
    CHECK(f.user("PeekMessageA", {f.message, window, 0, 0, 1}) == 1 && field(8) == 0xF);
    CHECK(f.user("DispatchMessageA", {f.message}) == 0);
    CHECK(f.user("PeekMessageA", {f.message, 0, 0, 0, 1}) == 0);
    CHECK_THROWS(f.user("GetMessageA", {f.message, 0, 0, 0}), UnimplementedSyscallException);
    CHECK(f.user("InvalidateRect", {window, 0, 0}) == 1);
    const GuestAddr paint = f.call.reserve(72);
    CHECK(f.user("BeginPaint", {window, paint}) != 0);
    CHECK(f.memory().read<int32_t>(paint + 20) == 640);
    CHECK(f.user("PeekMessageA", {f.message, 0, 0, 0, 1}) == 0);

    // Subclassing, as frameworks do, and per-window data.
    CHECK(f.user("SetWindowLongPtrA", {window, -21, 0x55}) == 0);
    CHECK(f.user("GetWindowLongPtrA", {window, -21}) == 0x55);
    CHECK(f.call.call(f.process.hle().resolve("user32.dll", "GetWindowLongPtrA"), {window, -4}) ==
          f.procedure());

    // The default WM_CLOSE destroys the window. Its handler may ask to quit.
    f.received.clear();
    f.handler = [&](HleCall& c, const Received& r) {
        if (r.message != 2) {
            return false;
        }
        c.callGuest(f.process.hle().resolve("user32.dll", "PostQuitMessage"), {9, 0, 0, 0},
                    [](HleCall& resumed, uint64_t) { resumed.setReturn(0); });
        return true;
    };
    CHECK(f.user("PostMessageA", {window, 0x10, 0, 0}) == 1);
    CHECK(f.user("GetMessageA", {f.message, 0, 0, 0}) == 1);
    CHECK(f.user("DispatchMessageA", {f.message}) == 0);
    CHECK(f.takeMessages() == (Messages{0x10, 2, 0x82}));
    CHECK(f.windows->find(window) == nullptr);
    CHECK(f.user("GetMessageA", {f.message, 0, 0, 0}) == 0);
    CHECK(field(8) == 0x12 && field(16) == 9);
}

// Takes the next message, which must be there.
struct Taken {
    uint64_t window;
    uint32_t message;
    uint64_t wParam, lParam;
    int32_t x, y;
};
Taken take(Fixture& f) {
    if (f.user("PeekMessageA", {f.message, 0, 0, 0, 1}) == 0) {
        return {};
    }
    GuestMemory& m = f.memory();
    return {m.read<uint64_t>(f.message), m.read<uint32_t>(f.message + 8),
            m.read<uint64_t>(f.message + 16), m.read<uint64_t>(f.message + 24),
            m.read<int32_t>(f.message + 36), m.read<int32_t>(f.message + 40)};
}
bool is(const Taken& t, uint32_t message, uint64_t wParam, uint64_t lParam) {
    return t.message == message && t.wParam == wParam && t.lParam == lParam;
}
uint64_t at(uint32_t x, uint32_t y) { return (y & 0xFFFF) << 16 | (x & 0xFFFF); }

constexpr KeyIdentity kW{'W', 0x11};
constexpr KeyIdentity kLeftShift{0xA0, 0x2A};
constexpr KeyIdentity kRightAlt{0xA5, 0x38, true};
constexpr KeyIdentity kF4{0x73, 0x3E};
constexpr KeyIdentity kCapsLock{0x14, 0x3A};

void testKeyboard() {
    Fixture f(std::make_shared<InputQueue>());
    InputQueue& input = *f.input;
    input.keyDown(kW, u'w'); // No window yet: lost.
    CHECK(take(f).message == 0);
    input.keyUp(kW);
    const uint32_t window = f.create(kOverlapped | kVisible, f.className);
    CHECK(f.user("ValidateRect", {window, 0}) == 1);
    CHECK(take(f).message == 0x101); // Released with the window there, as on Windows.
    const auto held = [&](uint32_t key) { return f.user("GetKeyState", {key}) >> 15 == 0x1FFFF; };

    input.keyDown(kW, u'w');
    input.keyDown(kW, u'w');
    input.keyUp(kW);
    input.keyUp(kW); // Ignored: it is up.
    CHECK(!held('W')); // Not until the guest takes the message.
    CHECK(f.user("PeekMessageA", {f.message, 0, 0, 0, 0}) == 1 && !held('W'));
    CHECK(is(take(f), 0x100, 'W', 0x00110001) && held('W'));
    // TranslateMessage posts the character ahead of the repeat, once.
    CHECK(f.user("TranslateMessage", {f.message}) == 1);
    CHECK(f.user("TranslateMessage", {f.message}) == 1);
    CHECK(is(take(f), 0x102, 'w', 0x00110001));
    CHECK(f.user("TranslateMessage", {f.message}) == 0);
    CHECK(is(take(f), 0x100, 'W', 0x40110001));
    const Taken up = take(f);
    CHECK(is(up, 0x101, 'W', 0xC0110001) && up.window == window && !held('W'));
    CHECK(take(f).message == 0);

    // Messages name the general modifier. GetKeyState also knows the side.
    input.keyDown(kLeftShift);
    CHECK(is(take(f), 0x100, 0x10, 0x002A0001));
    CHECK(held(0x10) && held(0xA0) && !held(0xA1) && !held(0x11));
    input.releaseAll();
    CHECK(is(take(f), 0x101, 0x10, 0xC02A0001) && !held(0x10));
    input.keyDown(kCapsLock);
    input.keyUp(kCapsLock);
    CHECK(take(f).message == 0x100 && take(f).message == 0x101);
    CHECK(f.user("GetKeyState", {0x14}) == 1);

    // With Alt, keys become system keys. Alt-F4 closes the window by default.
    input.keyDown(kRightAlt);
    input.keyDown(kF4);
    input.keyUp(kRightAlt);
    input.keyUp(kF4);
    CHECK(is(take(f), 0x104, 0x12, 0x21380001));
    CHECK(is(take(f), 0x104, 0x73, 0x203E0001));
    f.received.clear();
    CHECK(f.user("DispatchMessageA", {f.message}) == 0);
    CHECK(f.takeMessages() == (Messages{0x104, 0x112, 0x10, 2, 0x82}));
    CHECK(f.windows->find(window) == nullptr && take(f).message == 0);
    CHECK_THROWS(f.user("GetKeyState", {1}), UnimplementedSyscallException);
}

void testMouse() {
    Fixture f(std::make_shared<InputQueue>());
    InputQueue& input = *f.input;
    const GuestAddr name = f.text("DoubleClicks");
    CHECK(f.registerClass(name, 8) != 0);
    const uint32_t window = f.create(kOverlapped | kVisible, name);
    f.windows->find(window)->x = 100;
    f.windows->find(window)->y = 50;
    CHECK(f.user("ValidateRect", {window, 0}) == 1);

    input.mouseMove({0.1, 0.1});
    input.mouseMove({0.5, 0.5}); // Replaces the first.
    const Taken moved = take(f);
    CHECK(is(moved, 0x200, 0, at(320, 180)) && moved.x == 420 && moved.y == 230);
    CHECK(take(f).message == 0);

    input.buttonDown(MouseButton::Right, {0, 0});
    input.keyDown(kLeftShift);
    input.mouseMove({-0.5, 1.5}); // Outside, while the button is held
    input.releaseAll();
    CHECK(is(take(f), 0x204, 0x02, 0) && take(f).message == 0x100);
    CHECK(is(take(f), 0x200, 0x06, at(static_cast<uint32_t>(-320), 540)));
    CHECK(take(f).message == 0x101);
    CHECK(is(take(f), 0x205, 0, at(static_cast<uint32_t>(-320), 540)));

    input.buttonDown(MouseButton::X2, {0, 0});
    input.buttonUp(MouseButton::X2, {0, 0});
    CHECK(is(take(f), 0x20B, 0x2'0040, 0) && is(take(f), 0x20C, 0x2'0000, 0));
    input.wheel(-120, false, {0.5, 0.5});
    input.wheel(30, true, {0.5, 0.5});
    CHECK(is(take(f), 0x20A, 0xFF88'0000, at(420, 230))); // On the screen, not in the window
    CHECK(is(take(f), 0x20E, 0x001E'0000, at(420, 230)));

    // The second press of a double-click is special, the third is not.
    Messages messages;
    for (int i = 0; i < 3; ++i) {
        input.buttonDown(MouseButton::Left, {0.5, 0.5});
        input.buttonUp(MouseButton::Left, {0.5, 0.5});
        messages.push_back(take(f).message);
        messages.push_back(take(f).message);
    }
    input.buttonDown(MouseButton::Left, {0.9, 0.5}); // Too far from the third
    messages.push_back(take(f).message);
    CHECK(messages == (Messages{0x201, 0x202, 0x203, 0x202, 0x201, 0x202, 0x201}));

    // Filters leave other messages in the queue. Posted messages come first.
    input.keyDown(kW);
    input.mouseMove({0, 0});
    CHECK(f.user("PostMessageA", {window, 0x8001, 0, 0}) == 1);
    CHECK(f.user("PeekMessageA", {f.message, 0, 0x200, 0x20E, 1}) == 1);
    CHECK(f.memory().read<uint32_t>(f.message + 8) == 0x200);
    CHECK(take(f).message == 0x8001 && take(f).message == 0x100 && take(f).message == 0);

    // A window with a swap chain is the one in the viewport.
    const uint32_t second = f.create(kOverlapped | kVisible, f.className);
    CHECK(f.user("ValidateRect", {second, 0}) == 1);
    input.wheel(120, false, {0, 0});
    CHECK(take(f).window == second);
    f.windows->find(window)->hasSwapChain = true;
    input.wheel(120, false, {0, 0});
    CHECK(take(f).window == window);
}

void testWaitingForInput() {
    Fixture f(std::make_shared<InputQueue>());
    CHECK_THROWS(f.user("GetMessageA", {f.message, 0, 0, 0}), UnimplementedSyscallException);
    const uint32_t window = f.create(kOverlapped | kVisible, f.className);
    CHECK(f.user("ValidateRect", {window, 0}) == 1);
    std::thread host([&] {
        for (int i = 0; i < 200; ++i) {
            f.input->keyDown(kW);
            f.input->keyUp(kW);
        }
    });
    int balance = 0;
    for (int i = 0; i < 400; ++i) {
        CHECK(f.user("GetMessageA", {f.message, 0, 0, 0}) == 1);
        balance += f.memory().read<uint32_t>(f.message + 8) == 0x100 ? 1 : -1;
    }
    host.join();
    CHECK(balance == 0 && take(f).message == 0);
}

void testFullQueue() {
    InputQueue input;
    input.keyDown(kLeftShift);
    for (size_t i = 0; i < 2 * InputQueue::kCapacity; ++i) {
        input.keyDown(kW);
    }
    input.buttonDown(MouseButton::Left, {}); // Lost, and so is its release.
    input.buttonUp(MouseButton::Left, {});
    input.releaseAll();
    size_t presses = 0;
    std::vector<uint8_t> released;
    while (const auto event = input.take()) {
        if (event->kind == InputEvent::Kind::KeyDown) {
            ++presses;
        } else {
            CHECK(event->kind == InputEvent::Kind::KeyUp);
            released.push_back(event->key.virtualKey);
        }
    }
    CHECK(presses == InputQueue::kCapacity);
    CHECK(released == (std::vector<uint8_t>{'W', 0xA0}));
}

// Guest code may leave a callback with longjmp. Outer callbacks must still return properly.
void testAbandonedCallback() {
    GuestProcess process;
    test::GuestCaller call(process);
    HleDispatcher& hle = process.hle();
    uint64_t outerRsp = 0;
    GuestAddr outerReturn = 0;
    hle.add("test.dll", "inner", [&](HleCall& c) { // Returns for "middle", skipping "jumper".
        c.cpu().gpr[cpu::RSP] = outerRsp;
        c.stop();
    });
    hle.add("test.dll", "middle", [&](HleCall& c) {
        outerRsp = c.cpu().gpr[cpu::RSP];
        outerReturn = c.memory().read<uint64_t>(outerRsp);
        c.callGuest(hle.resolve("test.dll", "inner"), {}, [](HleCall&, uint64_t) { CHECK(false); });
    });
    int resumed = 0;
    hle.add("test.dll", "outer", [&](HleCall& c) {
        c.callGuest(hle.resolve("test.dll", "middle"), {}, [&](HleCall& last, uint64_t result) {
            ++resumed;
            last.setReturn(result + 1);
        });
    });
    call.call(hle.resolve("test.dll", "outer"), {}); // Stops inside "inner".
    cpu::CpuState& state = process.state();
    state.rip = outerReturn;
    state.gpr[cpu::RSP] = outerRsp + 8;
    state.gpr[cpu::RAX] = 41;
    CHECK(process.run(16).reason == cpu::StopReason::HookStopped);
    CHECK(resumed == 1 && state.gpr[cpu::RAX] == 42);

    state.rip = outerReturn; // Nothing is waiting any more.
    CHECK_THROWS(process.run(1), UnimplementedSyscallException);
}

} // namespace

int main() {
    testCreation();
    testRefusedCreation();
    testMessages();
    testKeyboard();
    testMouse();
    testWaitingForInput();
    testFullQueue();
    testAbandonedCallback();
    return test::testResult();
}
