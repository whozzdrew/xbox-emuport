#include "os_hle/user32_api.hpp"

#include "common/log.hpp"
#include "os_hle/win32_constants.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace macx::os {
namespace {

using namespace win32;

namespace wm { // Window messages
constexpr uint32_t kCreate = 0x01;
constexpr uint32_t kDestroy = 0x02;
constexpr uint32_t kMove = 0x03;
constexpr uint32_t kSize = 0x05;
constexpr uint32_t kActivate = 0x06;
constexpr uint32_t kSetFocus = 0x07;
constexpr uint32_t kSetText = 0x0C;
constexpr uint32_t kGetText = 0x0D;
constexpr uint32_t kGetTextLength = 0x0E;
constexpr uint32_t kPaint = 0x0F;
constexpr uint32_t kClose = 0x10;
constexpr uint32_t kQuit = 0x12;
constexpr uint32_t kShowWindow = 0x18;
constexpr uint32_t kActivateApp = 0x1C;
constexpr uint32_t kNcCreate = 0x81;
constexpr uint32_t kNcDestroy = 0x82;
constexpr uint32_t kSysCommand = 0x112;
} // namespace wm

constexpr uint32_t kStyleVisible = 0x1000'0000;
constexpr uint32_t kStyleChild = 0x4000'0000;
constexpr int32_t kUseDefault = std::numeric_limits<int32_t>::min();

// Structures as x64 guests lay them out.
struct GuestRect {
    int32_t left, top, right, bottom;
};
struct GuestMessage { // MSG
    uint64_t window;
    uint32_t message, padding;
    uint64_t wParam, lParam;
    uint32_t time;
    int32_t x, y;
    uint32_t padding2;
};
struct WindowClassDesc { // WNDCLASS, and WNDCLASSEX up to its small icon.
    uint32_t styleOrSize, paddingOrStyle;
    GuestAddr procedure;
    int32_t classExtra, windowExtra;
    GuestAddr instance, icon, cursor, background, menuName, className;
};
struct CreateStruct {
    GuestAddr parameter, instance;
    uint64_t menu, parent;
    int32_t height, width, y, x;
    uint32_t style, padding;
    GuestAddr name, className;
    uint32_t extendedStyle, padding2;
};
struct PaintStruct {
    uint64_t deviceContext;
    uint32_t erase;
    GuestRect area;
    uint32_t restore, update;
    std::array<uint8_t, 32> reserved;
    uint32_t padding;
};
static_assert(sizeof(GuestMessage) == 48 && offsetof(GuestMessage, x) == 36);
static_assert(sizeof(WindowClassDesc) == 72 && offsetof(WindowClassDesc, className) == 64);
static_assert(sizeof(CreateStruct) == 80 && offsetof(CreateStruct, name) == 56 &&
              offsetof(CreateStruct, extendedStyle) == 72);
static_assert(sizeof(PaintStruct) == 72 && offsetof(PaintStruct, area) == 12);

struct Message {
    uint32_t message;
    uint64_t wParam;
    uint64_t lParam;
};

uint64_t pack(int32_t low, int32_t high) { // MAKELPARAM
    return static_cast<uint32_t>(static_cast<uint16_t>(low)) |
           static_cast<uint32_t>(static_cast<uint16_t>(high)) << 16;
}

void require(bool supported, const char* feature) {
    if (!supported) {
        throw UnimplementedSyscallException(feature);
    }
}

class User32 final : public WindowManager, public std::enable_shared_from_this<User32> {
public:
    explicit User32(GuestProcess& process) : process_(process), memory_(process.memory()) {}

    Window* find(uint64_t handle) override {
        const auto it = windows_.find(handle);
        return it != windows_.end() ? &it->second : nullptr;
    }

    void registerFunctions();

private:
    using Method = void (User32::*)(HleCall&);
    using Done = std::function<void(HleCall&)>;

    void fail(HleCall& call, uint32_t error) {
        process_.setLastError(error);
        call.setReturn(0);
    }
    // The window in argument 0. Without one, fails the call and returns null.
    Window* target(HleCall& call) {
        Window* window = find(call.arg(0));
        if (window == nullptr) {
            fail(call, kErrorInvalidWindowHandle);
        }
        return window;
    }

    std::string readString(GuestAddr address, bool wide) const {
        if (address == 0) {
            return {};
        }
        if (!wide) {
            return memory_.readCString(address);
        }
        constexpr size_t kLongest = 4096;
        std::string text; // Only compared and logged, so ASCII is enough.
        for (size_t i = 0; i < kLongest; ++i) {
            const auto c = memory_.read<uint16_t>(address + i * 2);
            if (c == 0) {
                break;
            }
            text += c < 0x80 ? static_cast<char>(c) : '?';
        }
        return text;
    }
    // A class is named by a string, in any case, or by the atom from RegisterClass.
    std::string classKey(GuestAddr name, bool wide) const {
        if (name < 0x10000) {
            const auto atom = atoms_.find(static_cast<uint16_t>(name));
            return atom != atoms_.end() ? atom->second : std::string();
        }
        std::string key = readString(name, wide);
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    }

    // Sends messages to a window one after the other, then calls `done`. Stops early if a handler
    // destroys the window.
    void send(HleCall& call, uint64_t handle, std::vector<Message> messages, Done done,
              size_t next = 0) {
        const Window* window = find(handle);
        if (window == nullptr || next == messages.size()) {
            done(call);
            return;
        }
        const Message m = messages[next];
        call.callGuest(window->procedure, {handle, m.message, m.wParam, m.lParam},
                       [self = shared_from_this(), handle, messages = std::move(messages),
                        done = std::move(done), next](HleCall& resumed, uint64_t) {
                           self->send(resumed, handle, messages, done, next + 1);
                       });
    }

    // --- Classes and creation

    void registerClass(HleCall& call, bool extended, bool wide) {
        constexpr uint32_t kExtendedSize = 80;
        if (extended && memory_.read<uint32_t>(call.arg(0)) != kExtendedSize) {
            return fail(call, kErrorInvalidParameter);
        }
        const auto desc = memory_.read<WindowClassDesc>(call.arg(0));
        require(desc.menuName == 0, "window menus");
        const std::string key = classKey(desc.className, wide);
        if (key.empty() || desc.procedure == 0) {
            return fail(call, kErrorInvalidParameter);
        }
        if (classes_.contains(key)) {
            return fail(call, kErrorClassAlreadyExists);
        }
        const auto atom = static_cast<uint16_t>(0xC000 + atoms_.size());
        classes_[key] = {desc.procedure, desc.instance};
        atoms_[atom] = key;
        call.setReturn(atom);
    }

    void unregisterClass(HleCall& call, bool wide) {
        const std::string key = classKey(call.arg(0), wide);
        if (classes_.erase(key) == 0) {
            return fail(call, kErrorCannotFindWindowClass);
        }
        call.setReturn(1);
    }

    // (exStyle, class, name, style, x, y, width, height, parent, menu, instance, parameter)
    void createWindow(HleCall& call, bool wide) {
        constexpr int32_t kDefaultWidth = 1280;
        constexpr int32_t kDefaultHeight = 720;
        const auto found = classes_.find(classKey(call.arg(1), wide));
        if (found == classes_.end()) {
            return fail(call, kErrorCannotFindWindowClass);
        }
        const auto integer = [&](size_t i) { return static_cast<int32_t>(call.arg32(i)); };
        Window window;
        window.handle = nextHandle_;
        window.procedure = found->second.procedure;
        window.instance = call.arg(10);
        window.extendedStyle = call.arg32(0);
        window.style = call.arg32(3) & ~kStyleVisible;
        require((window.style & kStyleChild) == 0 && call.arg(8) == 0, "child and owned windows");
        require(call.arg(9) == 0, "window menus");
        window.x = integer(4) == kUseDefault ? 0 : integer(4);
        window.y = integer(4) == kUseDefault || integer(5) == kUseDefault ? 0 : integer(5);
        const bool defaultSize = integer(6) == kUseDefault;
        window.width = defaultSize ? kDefaultWidth : std::max(integer(6), 0);
        window.height = defaultSize ? kDefaultHeight : std::max(integer(7), 0);
        window.title = readString(call.arg(2), wide);
        nextHandle_ += 4;

        const GuestAddr block = process_.heap().allocate(sizeof(CreateStruct), true);
        if (block == 0) {
            return fail(call, kErrorNotEnoughMemory);
        }
        memory_.write(block, CreateStruct{call.arg(11), window.instance, 0, 0, window.height,
                                          window.width, window.y, window.x, call.arg32(3), 0,
                                          call.arg(2), call.arg(1), window.extendedStyle, 0});
        const uint64_t handle = window.handle;
        const GuestAddr procedure = window.procedure;
        const bool show = (call.arg32(3) & kStyleVisible) != 0;
        windows_[handle] = std::move(window);

        const auto self = shared_from_this();
        const auto finish = [self, block, handle, show](HleCall& resumed, uint64_t created) {
            self->process_.heap().release(block);
            const Done returnHandle = [self, handle](HleCall& last) {
                last.setReturn(self->find(handle) != nullptr ? handle : 0);
            };
            if (created == ~uint64_t{0} || static_cast<uint32_t>(created) == ~uint32_t{0}) {
                self->destroy(resumed, handle, returnHandle); // WM_CREATE refused.
            } else if (show) {
                self->show(resumed, handle, true, returnHandle);
            } else {
                returnHandle(resumed);
            }
        };
        call.callGuest(procedure, {handle, wm::kNcCreate, 0, block},
                       [self, block, handle, finish](HleCall& resumed, uint64_t accepted) {
                           const Window* created = self->find(handle);
                           if (static_cast<uint32_t>(accepted) == 0 || created == nullptr) {
                               self->process_.heap().release(block);
                               self->send(resumed, handle, {{wm::kNcDestroy, 0, 0}},
                                          [self, handle](HleCall& last) {
                                              self->windows_.erase(handle);
                                              last.setReturn(0);
                                          });
                               return;
                           }
                           resumed.callGuest(created->procedure, {handle, wm::kCreate, 0, block},
                                             finish);
                       });
    }

    void destroy(HleCall& call, uint64_t handle, Done done) {
        Window* window = find(handle);
        if (window == nullptr) {
            done(call);
            return;
        }
        window->destroying = true;
        window->visible = false;
        send(call, handle, {{wm::kDestroy, 0, 0}, {wm::kNcDestroy, 0, 0}},
             [self = shared_from_this(), handle, done = std::move(done)](HleCall& last) {
                 self->windows_.erase(handle);
                 std::erase_if(self->queue_, [&](const auto& m) { return m.window == handle; });
                 done(last);
             });
    }

    void destroyWindow(HleCall& call) {
        const Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        if (window->destroying) {
            return fail(call, kErrorInvalidWindowHandle);
        }
        destroy(call, window->handle, [](HleCall& last) { last.setReturn(1); });
    }

    // --- Showing and painting

    void show(HleCall& call, uint64_t handle, bool activate, Done done) {
        Window& window = *find(handle);
        std::vector<Message> messages = {{wm::kShowWindow, 1, 0}};
        if (activate) {
            messages.push_back({wm::kActivateApp, 1, GuestProcess::kThreadId});
            messages.push_back({wm::kActivate, 1, 0});
            messages.push_back({wm::kSetFocus, 0, 0});
        }
        if (!window.shown) {
            messages.push_back({wm::kSize, 0, pack(window.width, window.height)});
            messages.push_back({wm::kMove, 0, pack(window.x, window.y)});
        }
        window.visible = true;
        window.shown = true;
        window.needsPaint = true;
        send(call, handle, std::move(messages), std::move(done));
    }

    void showWindow(HleCall& call) { // (window, command)
        constexpr uint32_t kHide = 0;
        constexpr uint32_t kShowNormal = 1;
        constexpr uint32_t kShowNoActivate = 4;
        constexpr uint32_t kShow = 5;
        constexpr uint32_t kShowNA = 8;
        constexpr uint32_t kRestore = 9;
        constexpr uint32_t kShowDefault = 10;
        Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        const uint32_t command = call.arg32(1);
        const bool wasVisible = window->visible;
        const Done done = [wasVisible](HleCall& last) { last.setReturn(wasVisible ? 1 : 0); };
        if (command == kHide) {
            window->visible = false;
            window->needsPaint = false;
            return send(call, window->handle,
                        wasVisible ? std::vector<Message>{{wm::kShowWindow, 0, 0}}
                                   : std::vector<Message>{},
                        done);
        }
        const bool activate = command == kShowNormal || command == kShow || command == kRestore ||
                              command == kShowDefault;
        require(activate || command == kShowNoActivate || command == kShowNA,
                "minimized and maximized windows");
        if (wasVisible) {
            return done(call);
        }
        show(call, window->handle, activate, done);
    }

    void updateWindow(HleCall& call) {
        const Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        send(call, window->handle,
             window->needsPaint ? std::vector<Message>{{wm::kPaint, 0, 0}} : std::vector<Message>{},
             [](HleCall& last) { last.setReturn(1); });
    }

    void invalidateRect(HleCall& call) { // (window, rect, erase)
        require(call.arg(0) != 0, "invalidating every window");
        if (Window* window = target(call)) {
            window->needsPaint = window->visible;
            call.setReturn(1);
        }
    }
    void validateRect(HleCall& call) { // (window, rect)
        if (Window* window = target(call)) {
            require(call.arg(1) == 0, "validating part of a window");
            window->needsPaint = false;
            call.setReturn(1);
        }
    }
    // GDI is not implemented, so the device context is only good for handing to EndPaint. Drawing
    // with it stops at the gdi32 import.
    void beginPaint(HleCall& call) { // (window, paint)
        constexpr uint64_t kDeviceContext = 0x1'0010;
        if (Window* window = target(call)) {
            window->needsPaint = false;
            memory_.write(call.arg(1), PaintStruct{kDeviceContext, 1,
                                                   {0, 0, window->width, window->height},
                                                   0, 0, {}, 0});
            call.setReturn(kDeviceContext);
        }
    }

    // --- Messages

    void defWindowProc(HleCall& call) { // (window, message, wParam, lParam)
        Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        const uint32_t message = call.arg32(1);
        call.setReturn(0);
        switch (message) {
        case wm::kNcCreate:
            call.setReturn(1);
            return;
        case wm::kPaint:
            window->needsPaint = false;
            return;
        case wm::kClose:
            if (!window->destroying) {
                destroy(call, window->handle, [](HleCall& last) { last.setReturn(0); });
            }
            return;
        case wm::kSetText:
        case wm::kGetText:
        case wm::kGetTextLength:
        case wm::kSysCommand:
            throw UnimplementedSyscallException(strf("default handling of message 0x%x", message));
        default:
            return; // Nothing to do for the other messages that this file sends.
        }
    }

    GuestMessage stamp(uint64_t window, const Message& m) const {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        return {window, m.message, 0, m.wParam, m.lParam, static_cast<uint32_t>(ms), 0, 0, 0};
    }

    // The next message for GetMessage and PeekMessage: posted ones, then WM_QUIT, then WM_PAINT.
    // (out, window, first, last, ...)
    std::optional<GuestMessage> next(HleCall& call, bool remove) {
        const uint64_t only = call.arg(1);
        const uint32_t first = call.arg32(2);
        const uint32_t last = call.arg32(3);
        require(only != ~uint64_t{0}, "retrieving only thread messages");
        const auto wanted = [&](uint32_t message) {
            return (first == 0 && last == 0) || (message >= first && message <= last);
        };
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if ((only == 0 || it->window == only) && wanted(it->message)) {
                const GuestMessage found = *it;
                if (remove) {
                    queue_.erase(it);
                }
                return found;
            }
        }
        if (quitCode_) {
            const GuestMessage quit = stamp(0, {wm::kQuit, *quitCode_, 0});
            if (remove) {
                quitCode_.reset();
            }
            return quit;
        }
        for (const auto& [handle, window] : windows_) {
            // Stays due until the guest paints, whether or not it is removed.
            if (window.needsPaint && (only == 0 || handle == only) && wanted(wm::kPaint)) {
                return stamp(handle, {wm::kPaint, 0, 0});
            }
        }
        return std::nullopt;
    }

    void getMessage(HleCall& call) {
        const auto message = next(call, true);
        // The one guest thread is here, and the host sends no input, so nothing can arrive.
        require(message.has_value(), "waiting for a message when nothing can send one");
        memory_.write(call.arg(0), *message);
        call.setReturn(message->message != wm::kQuit ? 1 : 0);
    }
    void peekMessage(HleCall& call) { // (..., removeFlags)
        constexpr uint32_t kRemove = 1;
        const auto message = next(call, (call.arg32(4) & kRemove) != 0);
        if (message) {
            memory_.write(call.arg(0), *message);
        }
        call.setReturn(message ? 1 : 0);
    }
    void dispatchMessage(HleCall& call) {
        const auto message = memory_.read<GuestMessage>(call.arg(0));
        sendTo(call, message.window, {message.message, message.wParam, message.lParam});
    }
    void sendMessage(HleCall& call) { // (window, message, wParam, lParam)
        if (target(call) != nullptr) {
            sendTo(call, call.arg(0), {call.arg32(1), call.arg(2), call.arg(3)});
        }
    }
    void sendTo(HleCall& call, uint64_t handle, const Message& m) {
        const Window* window = find(handle);
        if (window == nullptr) {
            call.setReturn(0); // Thread messages belong to no window.
            return;
        }
        call.callGuest(window->procedure, {handle, m.message, m.wParam, m.lParam},
                       [](HleCall& last, uint64_t result) { last.setReturn(result); });
    }
    void postMessage(HleCall& call) { // (window, message, wParam, lParam)
        constexpr uint64_t kBroadcast = 0xFFFF;
        require(call.arg(0) != kBroadcast, "posting to every window");
        if (call.arg(0) != 0 && target(call) == nullptr) {
            return;
        }
        queue_.push_back(stamp(call.arg(0), {call.arg32(1), call.arg(2), call.arg(3)}));
        call.setReturn(1);
    }

    // --- Properties

    void getRect(HleCall& call, bool client) { // (window, rect)
        if (const Window* w = target(call)) {
            const int32_t x = client ? 0 : w->x;
            const int32_t y = client ? 0 : w->y;
            memory_.write(call.arg(1), GuestRect{x, y, x + w->width, y + w->height});
            call.setReturn(1);
        }
    }
    void setWindowText(HleCall& call, bool wide) {
        if (Window* window = target(call)) {
            window->title = readString(call.arg(1), wide);
            call.setReturn(1);
        }
    }

    static constexpr int32_t kLongUserData = -21;
    static constexpr int32_t kLongProcedure = -4;

    void getWindowLong(HleCall& call) { // (window, index)
        const Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        switch (static_cast<int32_t>(call.arg32(1))) {
        case kLongUserData: return call.setReturn(window->userData);
        case kLongProcedure: return call.setReturn(window->procedure);
        case -6: return call.setReturn(window->instance);
        case -16: return call.setReturn(window->style | (window->visible ? kStyleVisible : 0));
        case -20: return call.setReturn(window->extendedStyle);
        default: throw UnimplementedSyscallException("this window property");
        }
    }
    void setWindowLong(HleCall& call) { // (window, index, value)
        Window* window = target(call);
        if (window == nullptr) {
            return;
        }
        const auto index = static_cast<int32_t>(call.arg32(1));
        require(index == kLongUserData || index == kLongProcedure, "changing this window property");
        uint64_t& value = index == kLongUserData ? window->userData : window->procedure;
        process_.setLastError(kErrorSuccess); // Tells a previous value of zero from a failure.
        call.setReturn(std::exchange(value, call.arg(2)));
    }

    // Only the system's own cursors and icons, by resource number. They are never drawn.
    static void loadStock(HleCall& call) { // (instance, name)
        require(call.arg(0) == 0 && call.arg(1) != 0 && call.arg(1) < 0x10000,
                "cursors and icons from resources");
        call.setReturn(0x1'0000 + call.arg(1));
    }

    struct WindowClass {
        GuestAddr procedure;
        GuestAddr instance;
    };

    GuestProcess& process_;
    GuestMemory& memory_;
    std::map<std::string, WindowClass> classes_; // By lower-case name
    std::map<uint16_t, std::string> atoms_;
    std::map<uint64_t, Window> windows_;
    uint64_t nextHandle_ = 0x1'0004;
    std::deque<GuestMessage> queue_;
    std::optional<uint32_t> quitCode_; // From PostQuitMessage
};

void User32::registerFunctions() {
    const auto self = shared_from_this();
    const auto add = [&](const std::string& name, HleFunction function) {
        process_.hle().add("user32.dll", name, std::move(function));
    };
    const auto method = [&](const std::string& name, Method body) {
        add(name, [self, body](HleCall& call) { (self.get()->*body)(call); });
    };
    // Functions whose ANSI and Unicode versions do the same here.
    const auto both = [&](const std::string& name, Method body) {
        method(name + "A", body);
        method(name + "W", body);
    };
    for (const bool wide : {false, true}) {
        const char* suffix = wide ? "W" : "A";
        add(std::string("RegisterClass") + suffix,
            [self, wide](HleCall& call) { self->registerClass(call, false, wide); });
        add(std::string("RegisterClassEx") + suffix,
            [self, wide](HleCall& call) { self->registerClass(call, true, wide); });
        add(std::string("UnregisterClass") + suffix,
            [self, wide](HleCall& call) { self->unregisterClass(call, wide); });
        add(std::string("CreateWindowEx") + suffix,
            [self, wide](HleCall& call) { self->createWindow(call, wide); });
        add(std::string("SetWindowText") + suffix,
            [self, wide](HleCall& call) { self->setWindowText(call, wide); });
        add(std::string("LoadCursor") + suffix, loadStock);
        add(std::string("LoadIcon") + suffix, loadStock);
    }
    both("DefWindowProc", &User32::defWindowProc);
    both("GetMessage", &User32::getMessage);
    both("PeekMessage", &User32::peekMessage);
    both("DispatchMessage", &User32::dispatchMessage);
    both("SendMessage", &User32::sendMessage);
    both("PostMessage", &User32::postMessage);
    both("GetWindowLongPtr", &User32::getWindowLong);
    both("SetWindowLongPtr", &User32::setWindowLong);
    method("DestroyWindow", &User32::destroyWindow);
    method("ShowWindow", &User32::showWindow);
    method("UpdateWindow", &User32::updateWindow);
    method("InvalidateRect", &User32::invalidateRect);
    method("ValidateRect", &User32::validateRect);
    method("BeginPaint", &User32::beginPaint);
    add("EndPaint", [](HleCall& call) { call.setReturn(1); });
    add("TranslateMessage", [](HleCall& call) { call.setReturn(0); }); // There are no key messages.
    add("PostQuitMessage", [self](HleCall& call) { self->quitCode_ = call.arg32(0); });
    add("IsWindow",
        [self](HleCall& call) { call.setReturn(self->find(call.arg(0)) != nullptr ? 1 : 0); });
    add("IsWindowVisible", [self](HleCall& call) {
        const Window* window = self->find(call.arg(0));
        call.setReturn(window != nullptr && window->visible ? 1 : 0);
    });
    add("GetClientRect", [self](HleCall& call) { self->getRect(call, true); });
    add("GetWindowRect", [self](HleCall& call) { self->getRect(call, false); });
    for (const char* name : {"AdjustWindowRect", "AdjustWindowRectEx"}) { // Windows have no frame.
        add(name, [](HleCall& call) {
            call.memory().read<GuestRect>(call.arg(0));
            call.setReturn(1);
        });
    }
}

} // namespace

std::shared_ptr<WindowManager> registerUser32(GuestProcess& process) {
    const auto user32 = std::make_shared<User32>(process);
    user32->registerFunctions();
    return user32;
}

} // namespace macx::os
