// user32.dll windows and messages, as far as a program needs them to own a swap chain.
//
// Guest windows are top-level and have no frame: the client area is the whole window, and
// AdjustWindowRect returns its input. Window procedures are guest code and really get called, in
// the documented order. WM_GETMINMAXINFO, WM_NCCALCSIZE and WM_WINDOWPOS* are not sent.
//
// Keyboard and mouse input goes to the window in the viewport: the visible one with a swap chain,
// or else the one shown last. WM_NCHITTEST, WM_SETCURSOR and WM_MOUSEACTIVATE do not precede it.
#pragma once

#include "os_hle/guest_process.hpp"
#include "os_hle/window_input.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace macx::os {

struct Window {
    uint64_t handle = 0;
    GuestAddr procedure = 0;
    GuestAddr instance = 0;
    uint64_t userData = 0; // GWLP_USERDATA
    uint32_t style = 0;
    uint32_t extendedStyle = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    std::string title;
    bool visible = false;
    bool shown = false;      // Has been visible before.
    uint64_t showOrder = 0;  // Higher for windows shown later.
    bool doubleClicks = false; // Its class has CS_DBLCLKS.
    bool needsPaint = false; // A WM_PAINT is due.
    bool destroying = false;
    bool hasSwapChain = false; // Kept by DXGI, which allows one for each window.
};

class WindowManager {
public:
    virtual ~WindowManager() = default;
    // Null if there is no such window. Valid until the guest runs again.
    virtual Window* find(uint64_t handle) = 0;
};

// Call before loading the image. Without `input`, windows get none, and waiting for a message that
// the guest did not post is an error because it would never end.
std::shared_ptr<WindowManager> registerUser32(GuestProcess& process,
                                              std::shared_ptr<InputQueue> input = nullptr);

} // namespace macx::os
