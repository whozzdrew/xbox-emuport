// d3d12.dll for guests: ID3D12Device and the objects it creates, as COM objects whose methods
// drive the device interface in device.hpp.
//
// Errors follow Direct3D 12. A creation call that breaks a rule returns E_INVALIDARG, and a bad
// command makes Close() fail; both log the reason. Valid calls that are not implemented raise
// UnimplementedSyscallException instead, so that they cannot pass unnoticed.
#pragma once

#include "gpu_dx12_metal/device.hpp"
#include "gpu_dx12_metal/shader_translator.hpp"
#include "os_hle/com.hpp"
#include "os_hle/guest_process.hpp"

#include <cstdint>
#include <functional>
#include <memory>

namespace macx::gpu {

// What DXGI needs from Direct3D 12.
class D3D12Interop {
public:
    virtual ~D3D12Interop() = default;
    // The runtime that owns ID3D12 objects, for their references.
    virtual os::ComRuntime& objects() = 0;
    // The queue behind an ID3D12CommandQueue, or null if the address is anything else.
    virtual CommandQueue* queueAt(GuestAddr address) = 0;
    // GetDeviceRemovedReason of the device that owns an object. S_OK while it works.
    virtual uint32_t removedReason(GuestAddr child) = 0;
    // Creates the ID3D12Resource for a swap chain's buffer, with one reference.
    virtual GuestAddr createBackBuffer(GuestAddr queue, ResourcePtr buffer) = 0;
    // Decides which adapters D3D12CreateDevice accepts, besides null for the default one.
    virtual void setAdapterCheck(std::function<bool(GuestAddr)> isAdapter) = 0;
};

// Adds D3D12CreateDevice and D3D12GetDebugInterface to the process. Call before loading the image.
std::shared_ptr<D3D12Interop> registerD3D12(os::GuestProcess& process,
                                            std::shared_ptr<Device> device,
                                            std::shared_ptr<IShaderTranslator> translator);

} // namespace macx::gpu
