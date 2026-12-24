// Binary layouts of the public XInput and GameInput gamepad structures, as guest code sees them.
#pragma once

#include <cstddef>
#include <cstdint>

namespace macx::input {

inline constexpr uint32_t kErrorSuccess = 0;
inline constexpr uint32_t kErrorBadArguments = 160;
inline constexpr uint32_t kErrorDeviceNotConnected = 1167;
inline constexpr uint32_t kXInputMaxUsers = 4; // XUSER_MAX_COUNT

namespace xinput_button {
inline constexpr uint16_t kDpadUp = 0x0001;
inline constexpr uint16_t kDpadDown = 0x0002;
inline constexpr uint16_t kDpadLeft = 0x0004;
inline constexpr uint16_t kDpadRight = 0x0008;
inline constexpr uint16_t kStart = 0x0010;
inline constexpr uint16_t kBack = 0x0020;
inline constexpr uint16_t kLeftThumb = 0x0040;
inline constexpr uint16_t kRightThumb = 0x0080;
inline constexpr uint16_t kLeftShoulder = 0x0100;
inline constexpr uint16_t kRightShoulder = 0x0200;
inline constexpr uint16_t kA = 0x1000;
inline constexpr uint16_t kB = 0x2000;
inline constexpr uint16_t kX = 0x4000;
inline constexpr uint16_t kY = 0x8000;
} // namespace xinput_button

struct XINPUT_GAMEPAD {
    uint16_t wButtons;
    uint8_t bLeftTrigger;
    uint8_t bRightTrigger;
    int16_t sThumbLX;
    int16_t sThumbLY;
    int16_t sThumbRX;
    int16_t sThumbRY;
    bool operator==(const XINPUT_GAMEPAD&) const = default;
};
static_assert(sizeof(XINPUT_GAMEPAD) == 12);
static_assert(offsetof(XINPUT_GAMEPAD, sThumbLX) == 4);

struct XINPUT_STATE {
    uint32_t dwPacketNumber; // Changes if and only if Gamepad does.
    XINPUT_GAMEPAD Gamepad;
};
static_assert(sizeof(XINPUT_STATE) == 16);
static_assert(offsetof(XINPUT_STATE, Gamepad) == 4);

namespace gameinput_button { // GameInputGamepadButtons
inline constexpr uint32_t kMenu = 0x0001;
inline constexpr uint32_t kView = 0x0002;
inline constexpr uint32_t kA = 0x0004;
inline constexpr uint32_t kB = 0x0008;
inline constexpr uint32_t kX = 0x0010;
inline constexpr uint32_t kY = 0x0020;
inline constexpr uint32_t kDpadUp = 0x0040;
inline constexpr uint32_t kDpadDown = 0x0080;
inline constexpr uint32_t kDpadLeft = 0x0100;
inline constexpr uint32_t kDpadRight = 0x0200;
inline constexpr uint32_t kLeftShoulder = 0x0400;
inline constexpr uint32_t kRightShoulder = 0x0800;
inline constexpr uint32_t kLeftThumb = 0x1000;
inline constexpr uint32_t kRightThumb = 0x2000;
} // namespace gameinput_button

struct GameInputGamepadState {
    uint32_t buttons;
    float leftTrigger;      // 0 to 1
    float rightTrigger;
    float leftThumbstickX;  // -1 to 1, positive right and up
    float leftThumbstickY;
    float rightThumbstickX;
    float rightThumbstickY;
    bool operator==(const GameInputGamepadState&) const = default;
};
static_assert(sizeof(GameInputGamepadState) == 28);

} // namespace macx::input
