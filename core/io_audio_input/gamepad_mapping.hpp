// Conversion from normalized controller values to the guest structures. Free of platform types so
// it can be tested anywhere.
#pragma once

#include "io_audio_input/xinput_types.hpp"

#include <algorithm>
#include <cmath>

namespace macx::input {

// One controller sample: triggers 0 to 1, sticks -1 to 1 with positive right and up. This is the
// convention of both GameController.framework and XInput, so no axis is inverted.
struct GamepadSample {
    bool a = false, b = false, x = false, y = false;
    bool dpadUp = false, dpadDown = false, dpadLeft = false, dpadRight = false;
    bool leftShoulder = false, rightShoulder = false;
    bool leftThumb = false, rightThumb = false;
    bool menu = false; // Xbox Menu, PlayStation Options
    bool view = false; // Xbox View, PlayStation Share/Create
    float leftTrigger = 0, rightTrigger = 0;
    float leftX = 0, leftY = 0, rightX = 0, rightY = 0;
};

inline uint8_t toTriggerByte(float value) {
    if (!(value > 0)) { // Also catches NaN.
        return 0;
    }
    return static_cast<uint8_t>(std::lround(std::min(value, 1.0f) * 255.0f));
}

// Reaches both ends of the asymmetric int16 range: -1 maps to -32768 and 1 to 32767.
inline int16_t toThumbAxis(float value) {
    if (std::isnan(value)) {
        return 0;
    }
    const float clamped = std::clamp(value, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lround(clamped * (clamped < 0 ? 32768.0f : 32767.0f)));
}

inline XINPUT_GAMEPAD toXInput(const GamepadSample& s) {
    namespace button = xinput_button;
    uint32_t buttons = 0;
    const auto set = [&](bool pressed, uint16_t mask) { buttons |= pressed ? mask : 0u; };
    set(s.dpadUp, button::kDpadUp);
    set(s.dpadDown, button::kDpadDown);
    set(s.dpadLeft, button::kDpadLeft);
    set(s.dpadRight, button::kDpadRight);
    set(s.menu, button::kStart);
    set(s.view, button::kBack);
    set(s.leftThumb, button::kLeftThumb);
    set(s.rightThumb, button::kRightThumb);
    set(s.leftShoulder, button::kLeftShoulder);
    set(s.rightShoulder, button::kRightShoulder);
    set(s.a, button::kA);
    set(s.b, button::kB);
    set(s.x, button::kX);
    set(s.y, button::kY);
    return {static_cast<uint16_t>(buttons), toTriggerByte(s.leftTrigger),
            toTriggerByte(s.rightTrigger),  toThumbAxis(s.leftX),
            toThumbAxis(s.leftY),           toThumbAxis(s.rightX),
            toThumbAxis(s.rightY)};
}

inline GameInputGamepadState toGameInput(const GamepadSample& s) {
    namespace button = gameinput_button;
    uint32_t buttons = 0;
    const auto set = [&](bool pressed, uint32_t mask) { buttons |= pressed ? mask : 0u; };
    set(s.menu, button::kMenu);
    set(s.view, button::kView);
    set(s.a, button::kA);
    set(s.b, button::kB);
    set(s.x, button::kX);
    set(s.y, button::kY);
    set(s.dpadUp, button::kDpadUp);
    set(s.dpadDown, button::kDpadDown);
    set(s.dpadLeft, button::kDpadLeft);
    set(s.dpadRight, button::kDpadRight);
    set(s.leftShoulder, button::kLeftShoulder);
    set(s.rightShoulder, button::kRightShoulder);
    set(s.leftThumb, button::kLeftThumb);
    set(s.rightThumb, button::kRightThumb);
    return {buttons, s.leftTrigger, s.rightTrigger, s.leftX, s.leftY, s.rightX, s.rightY};
}

} // namespace macx::input
