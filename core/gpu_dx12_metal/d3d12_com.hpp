// d3d12.dll for guests: ID3D12Device and the objects it creates, as COM objects whose methods
// drive the device interface in device.hpp.
//
// Errors follow Direct3D 12. A creation call that breaks a rule returns E_INVALIDARG, and a bad
// command makes Close() fail; both log the reason. Valid calls that are not implemented raise
// UnimplementedSyscallException instead, so that they cannot pass unnoticed.
#pragma once

#include "gpu_dx12_metal/device.hpp"
#include "gpu_dx12_metal/shader_translator.hpp"
#include "os_hle/guest_process.hpp"

#include <memory>

namespace macx::gpu {

// Adds D3D12CreateDevice and D3D12GetDebugInterface to the process. Call before loading the image.
void registerD3D12(os::GuestProcess& process, std::shared_ptr<Device> device,
                   std::shared_ptr<IShaderTranslator> translator);

} // namespace macx::gpu
