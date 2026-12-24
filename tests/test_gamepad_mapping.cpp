#include "io_audio_input/gamepad_mapping.hpp"
#include "tests/check.hpp"

#include <cstring>
#include <limits>

using namespace macx::input;

int main() {
    CHECK(toThumbAxis(0) == 0);
    CHECK(toThumbAxis(1) == 32767);
    CHECK(toThumbAxis(-1) == -32768);
    CHECK(toThumbAxis(2) == 32767);
    CHECK(toThumbAxis(-2) == -32768);
    CHECK(toThumbAxis(0.5f) == 16384);
    CHECK(toThumbAxis(std::numeric_limits<float>::quiet_NaN()) == 0);
    CHECK(toTriggerByte(0) == 0);
    CHECK(toTriggerByte(1) == 255);
    CHECK(toTriggerByte(-1) == 0);
    CHECK(toTriggerByte(9) == 255);
    CHECK(toTriggerByte(std::numeric_limits<float>::quiet_NaN()) == 0);

    GamepadSample sample;
    sample.a = sample.dpadLeft = sample.menu = sample.rightShoulder = true;
    sample.leftTrigger = 1;
    sample.leftX = -1;
    sample.rightY = 1;
    const XINPUT_STATE state{7, toXInput(sample)};
    const uint8_t expected[16] = {7,    0,    0, 0, 0x14, 0x12, 255,  0,
                                  0x00, 0x80, 0, 0, 0,    0,    0xFF, 0x7F};
    CHECK(std::memcmp(&state, expected, sizeof(expected)) == 0);

    const GameInputGamepadState gameInput = toGameInput(sample);
    CHECK(gameInput.buttons == (gameinput_button::kA | gameinput_button::kDpadLeft |
                                gameinput_button::kMenu | gameinput_button::kRightShoulder));
    CHECK(gameInput.leftThumbstickX == -1.0f);
    CHECK(gameInput.rightThumbstickY == 1.0f);
    return macx::test::testResult();
}
