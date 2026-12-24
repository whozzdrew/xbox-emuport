// Exposes physical controllers, through GameController.framework, as XInput and GameInput state.
// Plain C++ so that non-Objective-C code can include it.
#pragma once

#include "io_audio_input/xinput_types.hpp"

#include <memory>

namespace macx::input {

class XInputBridge {
public:
    struct Options {
        uint32_t pollHz = 250;           // Clamped to 1..1000.
        bool monitorInBackground = false; // Keep receiving input while the app is inactive.
    };

    // Call on the main thread. GameController delivers hot-plug notifications and input through
    // the main run loop, so the process must run one (any AppKit application does).
    XInputBridge() : XInputBridge(Options{}) {}
    explicit XInputBridge(const Options& options);
    ~XInputBridge();
    XInputBridge(const XInputBridge&) = delete;
    XInputBridge& operator=(const XInputBridge&) = delete;

    // XInputGetState semantics, including return codes. `state` is only written on success.
    // Callable from any thread; returns the latest sample without touching the hardware.
    uint32_t getState(uint32_t userIndex, XINPUT_STATE& state) const;
    uint32_t getGameInputState(uint32_t userIndex, GameInputGamepadState& state) const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace macx::input
