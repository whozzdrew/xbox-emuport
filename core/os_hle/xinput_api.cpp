#include "os_hle/xinput_api.hpp"

#include <utility>

namespace macx::os {

void registerXInput(HleDispatcher& hle, ControllerSource source) {
    const HleFunction getState = [source = std::move(source)](HleCall& call) {
        input::XINPUT_STATE state{};
        const uint32_t result = source(call.arg32(0), state);
        if (result == input::kErrorSuccess) {
            call.memory().write(call.arg(1), state);
        }
        call.setReturn(result);
    };
    for (const char* module : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll",
                               "xinputuap.dll"}) {
        hle.add(module, "XInputGetState", getState);
    }
    hle.add("xinput1_3.dll", "#2", getState); // Its import library may bind by ordinal.
    hle.add("xinput1_4.dll", "#2", getState);
}

} // namespace macx::os
