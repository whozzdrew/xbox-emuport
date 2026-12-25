// Connects a guest process to this Mac's GPU and audio output.
#pragma once

#include "gpu_dx12_metal/device.hpp"
#include "gpu_dx12_metal/dxgi_com.hpp"
#include "os_hle/guest_process.hpp"

#include <memory>

namespace macx::app {

// The default Metal device, or null, with the reason logged, if there is none.
std::shared_ptr<gpu::Device> openMetalDevice();

// Adds user32.dll, XAudio2 and, unless `device` is null, d3d12.dll and dxgi.dll. Call before
// loading the image. The audio output opens when the guest creates a mastering voice, and
// `openSurface` is called when it creates a swap chain. Without `input`, guest windows get none.
void addHostDevices(os::GuestProcess& process, std::shared_ptr<gpu::Device> device,
                    gpu::SurfaceProvider openSurface,
                    std::shared_ptr<os::InputQueue> input = nullptr);

} // namespace macx::app
