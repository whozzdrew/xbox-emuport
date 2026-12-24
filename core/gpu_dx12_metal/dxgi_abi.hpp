// DXGI structures exactly as x64 guests lay them out. See d3d12_abi.hpp.
#pragma once

#include "gpu_dx12_metal/d3d12_abi.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace macx::gpu::abi {

struct Rational {
    uint32_t numerator, denominator;
};
struct ModeDesc {
    uint32_t width, height;
    Rational refreshRate;
    uint32_t format, scanlineOrdering, scaling;
};
struct DxgiSwapChainDesc { // DXGI_SWAP_CHAIN_DESC
    ModeDesc buffer;
    SampleDesc sample;
    uint32_t usage, bufferCount;
    uint64_t window;
    uint32_t windowed, swapEffect, flags, padding;
};
struct DxgiSwapChainDesc1 {
    uint32_t width, height, format, stereo;
    SampleDesc sample;
    uint32_t usage, bufferCount, scaling, swapEffect, alphaMode, flags;
};
struct SwapChainFullscreenDesc {
    Rational refreshRate;
    uint32_t scanlineOrdering, scaling, windowed;
};
struct PresentParameters {
    uint32_t dirtyRectCount, padding;
    uint64_t dirtyRects, scrollRect, scrollOffset;
};
struct AdapterDesc { // DXGI_ADAPTER_DESC
    std::array<uint16_t, 128> description;
    uint32_t vendorId, deviceId, subsystemId, revision;
    uint64_t dedicatedVideoMemory, dedicatedSystemMemory, sharedSystemMemory, luid;
};
struct AdapterDesc1 {
    AdapterDesc base;
    uint32_t flags, padding;
};

static_assert(sizeof(DxgiSwapChainDesc) == 72 && offsetof(DxgiSwapChainDesc, sample) == 28 &&
              offsetof(DxgiSwapChainDesc, window) == 48 &&
              offsetof(DxgiSwapChainDesc, flags) == 64);
static_assert(sizeof(DxgiSwapChainDesc1) == 48 && offsetof(DxgiSwapChainDesc1, usage) == 24);
static_assert(sizeof(SwapChainFullscreenDesc) == 20 && sizeof(PresentParameters) == 32);
static_assert(sizeof(AdapterDesc) == 304 && offsetof(AdapterDesc, dedicatedVideoMemory) == 272);
static_assert(sizeof(AdapterDesc1) == 312 && offsetof(AdapterDesc1, flags) == 304);

} // namespace macx::gpu::abi
