// Connects a guest process to this Mac's GPU and audio output.
#pragma once

#include "gpu_dx12_metal/device.hpp"
#include "os_hle/guest_process.hpp"

#include <memory>

namespace macx::app {

// The default Metal device, or null, with the reason logged, if there is none.
std::shared_ptr<gpu::Device> openMetalDevice();

// Adds d3d12.dll, unless `device` is null, and XAudio2. Call before loading the image. The audio
// output opens when the guest creates a mastering voice.
void addHostDevices(os::GuestProcess& process, std::shared_ptr<gpu::Device> device);

} // namespace macx::app
