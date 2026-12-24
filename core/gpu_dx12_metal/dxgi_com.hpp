// dxgi.dll for guests: factories, the one adapter, and flip-model swap chains for Direct3D 12.
//
// Errors follow DXGI. A call that breaks a rule logs the reason and returns
// DXGI_ERROR_INVALID_CALL. Valid calls that are not implemented, such as exclusive fullscreen,
// raise UnimplementedSyscallException.
#pragma once

#include "gpu_dx12_metal/d3d12_com.hpp"
#include "gpu_dx12_metal/device.hpp"
#include "os_hle/user32_api.hpp"

#include <cstdint>
#include <functional>
#include <memory>

namespace macx::gpu {

// Opens the place where a guest window of this size appears: a CAMetalLayer*, held for as long as a
// swap chain uses it. Null if the host already shows as many swap chains as it can.
using SurfaceProvider = std::function<std::shared_ptr<void>(uint32_t width, uint32_t height)>;

// Adds CreateDXGIFactory, CreateDXGIFactory1 and CreateDXGIFactory2. Call before loading the image.
void registerDxgi(os::GuestProcess& process, std::shared_ptr<Device> device,
                  std::shared_ptr<D3D12Interop> d3d12, std::shared_ptr<os::WindowManager> windows,
                  SurfaceProvider openSurface);

} // namespace macx::gpu
