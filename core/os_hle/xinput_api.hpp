// Guest XInput DLLs, backed by a host-supplied controller source.
#pragma once

#include "io_audio_input/xinput_types.hpp"
#include "os_hle/hle_dispatch.hpp"

#include <functional>

namespace macx::os {

// XInputGetState semantics: returns a Win32 error code and writes the state only on success.
using ControllerSource = std::function<uint32_t(uint32_t userIndex, input::XINPUT_STATE& state)>;

// Adds XInputGetState to every XInput DLL version. Call before loading the image.
void registerXInput(HleDispatcher& hle, ControllerSource source);

} // namespace macx::os
