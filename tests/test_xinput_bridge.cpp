// Links and starts the real GameController bridge. Runs with or without controllers attached.
#include "io_audio_input/xinput_bridge.hpp"
#include "tests/check.hpp"

#include <chrono>
#include <thread>

using namespace macx::input;

int main() {
    XInputBridge bridge;
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // Let the poll timer fire.
    XINPUT_STATE state{};
    GameInputGamepadState gameInput{};
    for (uint32_t user = 0; user < kXInputMaxUsers; ++user) {
        const uint32_t result = bridge.getState(user, state);
        CHECK(result == kErrorSuccess || result == kErrorDeviceNotConnected);
        CHECK(result == kErrorSuccess || state.dwPacketNumber == 0);
    }
    CHECK(bridge.getState(kXInputMaxUsers, state) == kErrorBadArguments);
    CHECK(bridge.getGameInputState(kXInputMaxUsers, gameInput) == kErrorBadArguments);
    return macx::test::testResult();
}
