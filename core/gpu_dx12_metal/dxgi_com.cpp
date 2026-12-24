#include "gpu_dx12_metal/dxgi_com.hpp"

#include "common/log.hpp"
#include "gpu_dx12_metal/dxgi_abi.hpp"

#include <algorithm>
#include <cinttypes>
#include <new>
#include <utility>
#include <vector>

namespace macx::gpu {
namespace {

using os::ComMethod;
using os::ComObject;
using os::Guid;
using os::HleCall;
using os::makeGuid;
using os::UnimplementedSyscallException;
namespace hresult = os::hresult;

constexpr uint32_t kStatusOccluded = 0x087A0001; // A success code
constexpr uint32_t kInvalidCall = 0x887A0001;
constexpr uint32_t kNotFound = 0x887A0002;
constexpr uint32_t kDeviceRemoved = 0x887A0005;
constexpr uint32_t kSdkComponentMissing = 0x887A002D;
constexpr uint32_t kAccessDenied = 0x80070005;

constexpr Guid kIidObject =
    makeGuid(0xaec22fb8, 0x76f3, 0x4639, {0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e});
constexpr Guid kIidDeviceSubObject =
    makeGuid(0x3d3e0379, 0xf9de, 0x4d58, {0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6});
const std::vector<Guid> kIidsFactory = { // IDXGIFactory to IDXGIFactory7
    makeGuid(0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69}),
    makeGuid(0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}),
    makeGuid(0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}),
    makeGuid(0x25483823, 0xcd46, 0x4c7d, {0x86, 0xca, 0x47, 0xaa, 0x95, 0xb8, 0x37, 0xbd}),
    makeGuid(0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a}),
    makeGuid(0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}),
    makeGuid(0xc1b6694f, 0xff09, 0x44a9, {0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17}),
    makeGuid(0xa4966eed, 0x76db, 0x44da, {0x84, 0xc1, 0xee, 0x9a, 0x7a, 0xfb, 0x20, 0xa8}),
    kIidObject,
};
const std::vector<Guid> kIidsAdapter = { // IDXGIAdapter to IDXGIAdapter4
    makeGuid(0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}),
    makeGuid(0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}),
    makeGuid(0x0aa1ae0a, 0xfa0e, 0x4b84, {0x86, 0x44, 0xe0, 0x5f, 0xf8, 0xe5, 0xac, 0xb5}),
    makeGuid(0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}),
    makeGuid(0x3c8d99d1, 0x4fbf, 0x4181, {0xa8, 0x2c, 0xaf, 0x66, 0xbf, 0x7b, 0xd2, 0x4e}),
    kIidObject,
};
const std::vector<Guid> kIidsSwapChain = { // IDXGISwapChain to IDXGISwapChain4
    makeGuid(0x310d36a0, 0xd2e7, 0x4c0a, {0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a}),
    makeGuid(0x790a45f7, 0x0d42, 0x4876, {0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa}),
    makeGuid(0xa8be2ac4, 0x199f, 0x4946, {0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7}),
    makeGuid(0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1}),
    makeGuid(0x3d585d5a, 0xbd4a, 0x489e, {0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb}),
    kIidDeviceSubObject,
    kIidObject,
};

namespace swap_chain_flag {
constexpr uint32_t kAllowModeSwitch = 0x2;
constexpr uint32_t kAllowTearing = 0x800;
} // namespace swap_chain_flag

struct FactoryObject final : ComObject {
    uint32_t creationFlags = 0;
    uint64_t associatedWindow = 0; // From MakeWindowAssociation
};
struct AdapterObject final : ComObject {};
struct SwapChainObject final : ComObject {
    std::shared_ptr<void> surface; // Before the chain, which must be destroyed first.
    std::unique_ptr<SwapChain> chain;
    abi::DxgiSwapChainDesc1 desc{};
    uint64_t window = 0;
    GuestAddr queue = 0;             // Holds a reference.
    std::vector<GuestAddr> buffers;  // ID3D12Resources. Each holds a reference.
    uint32_t presentCount = 0;
    D3D12Interop* d3d12 = nullptr;
    os::WindowManager* windows = nullptr;

    void releaseBuffers() {
        for (const GuestAddr buffer : std::exchange(buffers, {})) {
            d3d12->objects().release(buffer);
        }
    }
    void released() override {
        releaseBuffers();
        if (queue != 0) {
            d3d12->objects().release(queue);
        }
        if (os::Window* owner = windows->find(window)) {
            owner->hasSwapChain = false;
        }
    }
};

void require(bool supported, const char* feature) {
    if (!supported) {
        throw UnimplementedGpuFeature(feature);
    }
}
void demand(bool valid, const char* rule) {
    if (!valid) {
        throw GpuError(rule);
    }
}

class Dxgi {
public:
    Dxgi(os::GuestProcess& process, std::shared_ptr<Device> device,
         std::shared_ptr<D3D12Interop> d3d12, std::shared_ptr<os::WindowManager> windows,
         SurfaceProvider openSurface)
        : com_(process, "dxgi.dll"), memory_(process.memory()), device_(std::move(device)),
          d3d12_(std::move(d3d12)), windows_(std::move(windows)),
          openSurface_(std::move(openSurface)) {
        defineFactory();
        defineAdapter();
        defineSwapChain();
    }

    bool isAdapter(GuestAddr address) const {
        return com_.tryGet<AdapterObject>(address) != nullptr;
    }

    void createFactory(HleCall& call, uint32_t flags, GuestAddr iid, GuestAddr out) {
        constexpr uint32_t kDebug = 1;
        if ((flags & kDebug) != 0) {
            // The debug layer is an optional Windows feature. This is the answer without it.
            if (out != 0) {
                memory_.write<GuestAddr>(out, 0);
            }
            call.setReturn(kSdkComponentMissing);
            return;
        }
        auto factory = std::make_unique<FactoryObject>();
        factory->creationFlags = flags;
        call.setReturn(com_.handOver(com_.create("IDXGIFactory", std::move(factory)), iid, out));
    }

private:
    // A method returning an HRESULT, which `body` provides.
    ComMethod returning(const char* name, uint32_t (Dxgi::*body)(HleCall&)) {
        return {name, [this, name, body](HleCall& call) {
                    try {
                        call.setReturn((this->*body)(call));
                    } catch (const UnimplementedGpuFeature& feature) {
                        throw UnimplementedSyscallException(feature.what());
                    } catch (const GpuError& error) {
                        log(LogChannel::Gpu, LogLevel::Error,
                            strf("%s on 0x%" PRIx64 ": %s", name, call.arg(0), error.what()));
                        call.setReturn(kInvalidCall);
                    } catch (const std::bad_alloc&) {
                        call.setReturn(hresult::kOutOfMemory);
                    }
                }};
    }
    static ComMethod unimplemented(const char* name) { return {name, {}}; }

    // IDXGIObject after IUnknown
    void define(const char* name, std::vector<Guid> iids, std::vector<ComMethod> own) {
        std::vector<ComMethod> methods = {
            unimplemented("SetPrivateData"), unimplemented("SetPrivateDataInterface"),
            unimplemented("GetPrivateData"), returning("GetParent", &Dxgi::getParent)};
        std::move(own.begin(), own.end(), std::back_inserter(methods));
        com_.define({name, std::move(iids), std::move(methods)});
    }
    uint32_t getParent(HleCall& call) { // (iid, out)
        com_.self<ComObject>(call);
        const GuestAddr parent = com_.parentOf(call.arg(0));
        require(parent != 0, "the parent of a factory");
        return com_.queryInterface(parent, call.arg(1), call.arg(2));
    }

    // --- IDXGIFactory

    void defineFactory() {
        define("IDXGIFactory", kIidsFactory,
               {returning("EnumAdapters", &Dxgi::enumAdapters),
                returning("MakeWindowAssociation", &Dxgi::makeWindowAssociation),
                returning("GetWindowAssociation", &Dxgi::getWindowAssociation),
                returning("CreateSwapChain", &Dxgi::createSwapChain),
                unimplemented("CreateSoftwareAdapter"),
                returning("EnumAdapters1", &Dxgi::enumAdapters),
                {"IsCurrent", [](HleCall& call) { call.setReturn(1); }}, // The GPU never changes.
                {"IsWindowedStereoEnabled", [](HleCall& call) { call.setReturn(0); }},
                returning("CreateSwapChainForHwnd", &Dxgi::createSwapChainForHwnd),
                unimplemented("CreateSwapChainForCoreWindow"),
                unimplemented("GetSharedResourceAdapterLuid"),
                unimplemented("RegisterStereoStatusWindow"),
                unimplemented("RegisterStereoStatusEvent"),
                unimplemented("UnregisterStereoStatus"),
                unimplemented("RegisterOcclusionStatusWindow"),
                unimplemented("RegisterOcclusionStatusEvent"),
                unimplemented("UnregisterOcclusionStatus"),
                unimplemented("CreateSwapChainForComposition"),
                {"GetCreationFlags",
                 [this](HleCall& call) {
                     call.setReturn(com_.self<FactoryObject>(call).creationFlags);
                 }},
                returning("EnumAdapterByLuid", &Dxgi::enumAdapterByLuid),
                unimplemented("EnumWarpAdapter"),
                returning("CheckFeatureSupport", &Dxgi::checkFeatureSupport),
                returning("EnumAdapterByGpuPreference", &Dxgi::enumAdapterByGpuPreference),
                unimplemented("RegisterAdaptersChangedEvent"),
                unimplemented("UnregisterAdaptersChangedEvent")});
    }

    GuestAddr createAdapter(HleCall& call) {
        return com_.create("IDXGIAdapter", std::make_unique<AdapterObject>(), call.arg(0));
    }
    uint32_t noAdapter(GuestAddr out) {
        demand(out != 0, "no output pointer");
        memory_.write<GuestAddr>(out, 0);
        return kNotFound;
    }
    uint32_t enumAdapters(HleCall& call) { // (index, out)
        com_.self<FactoryObject>(call);
        if (call.arg32(1) != 0) {
            return noAdapter(call.arg(2));
        }
        demand(call.arg(2) != 0, "no output pointer");
        memory_.write<GuestAddr>(call.arg(2), 0); // A bad pointer must fault before creation.
        memory_.write<GuestAddr>(call.arg(2), createAdapter(call));
        return hresult::kOk;
    }
    uint32_t enumAdapterByLuid(HleCall& call) { // (luid, iid, out)
        com_.self<FactoryObject>(call);
        if (call.arg(1) != device_->adapter().id) {
            return noAdapter(call.arg(3));
        }
        return com_.handOver(createAdapter(call), call.arg(2), call.arg(3));
    }
    uint32_t enumAdapterByGpuPreference(HleCall& call) { // (index, preference, iid, out)
        com_.self<FactoryObject>(call);
        if (call.arg32(1) != 0) {
            return noAdapter(call.arg(4));
        }
        return com_.handOver(createAdapter(call), call.arg(3), call.arg(4));
    }

    uint32_t makeWindowAssociation(HleCall& call) { // (window, flags)
        // Its flags turn off the Alt+Enter and Print Screen handling that DXGI adds to a window.
        // No key reaches guest windows, so there is nothing to turn off.
        com_.self<FactoryObject>(call).associatedWindow = call.arg(1);
        return hresult::kOk;
    }
    uint32_t getWindowAssociation(HleCall& call) { // (out)
        memory_.write(call.arg(1), com_.self<FactoryObject>(call).associatedWindow);
        return hresult::kOk;
    }

    uint32_t checkFeatureSupport(HleCall& call) { // (feature, data, size)
        constexpr uint32_t kPresentAllowTearing = 0;
        if (call.arg32(1) != kPresentAllowTearing || call.arg32(3) != sizeof(uint32_t)) {
            return hresult::kInvalidArg;
        }
        memory_.write<uint32_t>(call.arg(2), 0); // The macOS compositor never tears.
        return hresult::kOk;
    }

    // (device, desc, out)
    uint32_t createSwapChain(HleCall& call) {
        constexpr uint32_t kStretch = 0;
        const auto desc = memory_.read<abi::DxgiSwapChainDesc>(call.arg(2));
        require(desc.windowed != 0, "exclusive fullscreen");
        return create(call, desc.window,
                      {desc.buffer.width, desc.buffer.height, desc.buffer.format, 0, desc.sample,
                       desc.usage, desc.bufferCount, kStretch, desc.swapEffect, 0, desc.flags},
                      call.arg(3));
    }
    // (device, window, desc, fullscreenDesc, restrictToOutput, out)
    uint32_t createSwapChainForHwnd(HleCall& call) {
        if (call.arg(4) != 0) {
            require(memory_.read<abi::SwapChainFullscreenDesc>(call.arg(4)).windowed != 0,
                    "exclusive fullscreen");
        }
        require(call.arg(5) == 0, "restricting a swap chain to an output");
        return create(call, call.arg(2), memory_.read<abi::DxgiSwapChainDesc1>(call.arg(3)),
                      call.arg(6));
    }

    uint32_t create(HleCall& call, uint64_t window, abi::DxgiSwapChainDesc1 desc, GuestAddr out) {
        com_.self<FactoryObject>(call);
        demand(out != 0, "no output pointer");
        memory_.write<GuestAddr>(out, 0);
        const GuestAddr queue = call.arg(1);
        demand(d3d12_->queueAt(queue) != nullptr,
               "a Direct3D 12 swap chain is created from a command queue");
        os::Window* owner = windows_->find(window);
        demand(owner != nullptr, "not a window");
        complete(desc, *owner);
        validate(desc, *owner);
        if (owner->hasSwapChain) {
            log(LogChannel::Gpu, LogLevel::Error, "the window already has a flip-model swap chain");
            return kAccessDenied;
        }

        auto object = std::make_unique<SwapChainObject>();
        object->d3d12 = d3d12_.get();
        object->windows = windows_.get();
        object->desc = desc;
        object->window = window;
        object->surface = openSurface_(static_cast<uint32_t>(owner->width),
                                       static_cast<uint32_t>(owner->height));
        require(object->surface != nullptr, "more than one swap chain on screen");
        d3d12_->objects().addRef(queue);
        object->queue = queue;
        try {
            build(*object, *owner);
        } catch (...) {
            object->released();
            throw;
        }
        owner->hasSwapChain = true;
        memory_.write(out, com_.create("IDXGISwapChain", std::move(object), call.arg(0)));
        return hresult::kOk;
    }

    // Fills in the values that take their defaults from the window.
    static void complete(abi::DxgiSwapChainDesc1& desc, const os::Window& window) {
        // A window without an area still gets a buffer, as in DXGI.
        desc.width = desc.width != 0 ? desc.width
                                     : static_cast<uint32_t>(std::max(window.width, 1));
        desc.height = desc.height != 0 ? desc.height
                                       : static_cast<uint32_t>(std::max(window.height, 1));
    }

    static void validate(const abi::DxgiSwapChainDesc1& desc, const os::Window& window) {
        constexpr uint32_t kFlipSequential = 3;
        constexpr uint32_t kFlipDiscard = 4;
        constexpr uint32_t kStretch = 0;
        constexpr uint32_t kUsageRenderTarget = 0x20;
        constexpr uint32_t kUsageBackBuffer = 0x40;
        constexpr uint32_t kAlphaUnspecified = 0;
        constexpr uint32_t kAlphaIgnore = 3;
        demand(desc.swapEffect == kFlipSequential || desc.swapEffect == kFlipDiscard,
               "Direct3D 12 needs a flip-model swap effect");
        demand(desc.bufferCount >= 2 && desc.bufferCount <= 16,
               "a flip-model swap chain has 2 to 16 buffers");
        demand(desc.sample.count == 1 && desc.sample.quality == 0,
               "flip-model buffers cannot be multisampled");
        const auto format = static_cast<Format>(desc.format);
        demand(format == Format::R8G8B8A8_Unorm || format == Format::B8G8R8A8_Unorm ||
                   format == Format::R10G10B10A2_Unorm || format == Format::R16G16B16A16_Float,
               "not a flip-model buffer format");
        demand((desc.flags & swap_chain_flag::kAllowTearing) == 0,
               "tearing is not supported, as CheckFeatureSupport reports");
        demand(desc.alphaMode == kAlphaUnspecified || desc.alphaMode == kAlphaIgnore,
               "a window's swap chain cannot have alpha");
        require((desc.flags & ~swap_chain_flag::kAllowModeSwitch) == 0, "this swap chain flag");
        require(desc.stereo == 0, "stereo swap chains");
        require((desc.usage & ~(kUsageRenderTarget | kUsageBackBuffer)) == 0,
                "swap chain buffers used other than as render targets");
        // All scaling modes agree while the buffers have the window's size.
        require(desc.scaling == kStretch ||
                    (desc.width == static_cast<uint32_t>(window.width) &&
                     desc.height == static_cast<uint32_t>(window.height)),
                "swap chain scaling other than stretching");
    }

    // Creates the buffers that object.desc describes.
    void build(SwapChainObject& object, const os::Window& window) {
        SwapChainDesc desc;
        desc.format = static_cast<Format>(object.desc.format);
        desc.width = object.desc.width;
        desc.height = object.desc.height;
        desc.bufferCount = object.desc.bufferCount;
        desc.windowWidth = static_cast<uint32_t>(window.width);
        desc.windowHeight = static_cast<uint32_t>(window.height);
        object.chain =
            device_->createSwapChain(*d3d12_->queueAt(object.queue), object.surface.get(), desc);
        for (uint32_t i = 0; i < desc.bufferCount; ++i) {
            object.buffers.push_back(
                d3d12_->createBackBuffer(object.queue, object.chain->backBuffer(i)));
        }
    }

    // --- IDXGIAdapter

    void defineAdapter() {
        define("IDXGIAdapter", kIidsAdapter,
               {unimplemented("EnumOutputs"), returning("GetDesc", &Dxgi::getAdapterDesc),
                unimplemented("CheckInterfaceSupport"),
                returning("GetDesc1", &Dxgi::getAdapterDesc1), unimplemented("GetDesc2"),
                unimplemented("RegisterHardwareContentProtectionTeardownStatusEvent"),
                unimplemented("UnregisterHardwareContentProtectionTeardownStatus"),
                unimplemented("QueryVideoMemoryInfo"), unimplemented("SetVideoMemoryReservation"),
                unimplemented("RegisterVideoMemoryBudgetChangeNotificationEvent"),
                unimplemented("UnregisterVideoMemoryBudgetChangeNotification"),
                unimplemented("GetDesc3")});
    }

    abi::AdapterDesc describeAdapter(HleCall& call) const {
        constexpr uint32_t kVendorApple = 0x106B;
        com_.self<AdapterObject>(call);
        const AdapterInfo info = device_->adapter();
        abi::AdapterDesc desc{};
        const std::string name = device_->name();
        for (size_t i = 0; i < std::min(name.size(), desc.description.size() - 1); ++i) {
            const auto c = static_cast<unsigned char>(name[i]);
            desc.description[i] = c < 0x80 ? c : '?';
        }
        desc.vendorId = kVendorApple;
        desc.sharedSystemMemory = info.memory; // Unified: the GPU has no memory of its own.
        desc.luid = info.id;
        return desc;
    }
    uint32_t getAdapterDesc(HleCall& call) {
        memory_.write(call.arg(1), describeAdapter(call));
        return hresult::kOk;
    }
    uint32_t getAdapterDesc1(HleCall& call) {
        memory_.write(call.arg(1), abi::AdapterDesc1{describeAdapter(call), 0, 0});
        return hresult::kOk;
    }

    // --- IDXGISwapChain

    void defineSwapChain() {
        define("IDXGISwapChain", kIidsSwapChain,
               {returning("GetDevice", &Dxgi::getDevice), returning("Present", &Dxgi::present),
                returning("GetBuffer", &Dxgi::getBuffer),
                returning("SetFullscreenState", &Dxgi::setFullscreenState),
                returning("GetFullscreenState", &Dxgi::getFullscreenState),
                returning("GetDesc", &Dxgi::getDesc),
                returning("ResizeBuffers", &Dxgi::resizeBuffers), unimplemented("ResizeTarget"),
                unimplemented("GetContainingOutput"), unimplemented("GetFrameStatistics"),
                returning("GetLastPresentCount", &Dxgi::getLastPresentCount),
                returning("GetDesc1", &Dxgi::getDesc1),
                returning("GetFullscreenDesc", &Dxgi::getFullscreenDesc),
                returning("GetHwnd", &Dxgi::getHwnd), unimplemented("GetCoreWindow"),
                returning("Present1", &Dxgi::present1),
                {"IsTemporaryMonoSupported", [](HleCall& call) { call.setReturn(0); }},
                unimplemented("GetRestrictToOutput"), unimplemented("SetBackgroundColor"),
                unimplemented("GetBackgroundColor"), unimplemented("SetRotation"),
                unimplemented("GetRotation"), unimplemented("SetSourceSize"),
                unimplemented("GetSourceSize"), unimplemented("SetMaximumFrameLatency"),
                unimplemented("GetMaximumFrameLatency"),
                unimplemented("GetFrameLatencyWaitableObject"),
                unimplemented("SetMatrixTransform"), unimplemented("GetMatrixTransform"),
                {"GetCurrentBackBufferIndex",
                 [this](HleCall& call) {
                     call.setReturn(
                         com_.self<SwapChainObject>(call).chain->currentBackBufferIndex());
                 }},
                returning("CheckColorSpaceSupport", &Dxgi::checkColorSpaceSupport),
                returning("SetColorSpace1", &Dxgi::setColorSpace), unimplemented("ResizeBuffers1"),
                unimplemented("SetHDRMetaData")});
    }

    uint32_t getDevice(HleCall& call) { // (iid, out)
        os::ComRuntime& objects = d3d12_->objects();
        const GuestAddr device = objects.parentOf(com_.self<SwapChainObject>(call).queue);
        return objects.queryInterface(device, call.arg(1), call.arg(2));
    }

    uint32_t getBuffer(HleCall& call) { // (index, iid, out)
        const auto& object = com_.self<SwapChainObject>(call);
        demand(call.arg32(1) < object.buffers.size(), "no such buffer");
        return d3d12_->objects().queryInterface(object.buffers[call.arg32(1)], call.arg(2),
                                                call.arg(3));
    }

    uint32_t present(HleCall& call) { // (syncInterval, flags)
        constexpr uint32_t kTest = 0x1;
        constexpr uint32_t kAllowTearing = 0x200;
        constexpr uint32_t kLongestInterval = 4;
        auto& object = com_.self<SwapChainObject>(call);
        const uint32_t interval = call.arg32(1);
        const uint32_t flags = call.arg32(2);
        demand(interval <= kLongestInterval, "the sync interval is 0 to 4");
        demand((flags & kAllowTearing) == 0, "the swap chain does not allow tearing");
        require((flags & ~kTest) == 0, "this Present flag");
        // Interval 0 may replace a frame that is still queued. Here it waits like interval 1.
        require(interval <= 1, "sync intervals over 1");
        const os::Window* window = windows_->find(object.window);
        demand(window != nullptr, "the window was destroyed");
        if (d3d12_->removedReason(object.queue) != hresult::kOk) {
            return kDeviceRemoved;
        }
        if ((flags & kTest) != 0) {
            return window->visible ? hresult::kOk : kStatusOccluded;
        }
        const ResourcePtr& buffer =
            object.chain->backBuffer(object.chain->currentBackBufferIndex());
        demand(buffer->state() == ResourceState::Common,
               "the back buffer must be in the PRESENT state");
        ++object.presentCount;
        return object.chain->present(window->visible) ? hresult::kOk : kStatusOccluded;
    }
    uint32_t present1(HleCall& call) { // (syncInterval, flags, parameters)
        if (call.arg(3) != 0) {
            const auto parameters = memory_.read<abi::PresentParameters>(call.arg(3));
            // Dirty rectangles only promise what did not change: showing everything is right too.
            require(parameters.scrollRect == 0, "scrolling presents");
        }
        return present(call);
    }

    uint32_t resizeBuffers(HleCall& call) { // (count, width, height, format, flags)
        auto& object = com_.self<SwapChainObject>(call);
        const os::Window* window = windows_->find(object.window);
        demand(window != nullptr, "the window was destroyed");
        abi::DxgiSwapChainDesc1 desc = object.desc;
        desc.bufferCount = call.arg32(1) != 0 ? call.arg32(1) : desc.bufferCount;
        desc.width = call.arg32(2);
        desc.height = call.arg32(3);
        desc.format = call.arg32(4) != 0 ? call.arg32(4) : desc.format;
        desc.flags = call.arg32(5);
        complete(desc, *window);
        validate(desc, *window);
        for (const GuestAddr buffer : object.buffers) {
            demand(d3d12_->objects().references(buffer) == 1,
                   "release every reference to the buffers before resizing them");
        }
        const abi::DxgiSwapChainDesc1 previous = std::exchange(object.desc, desc);
        object.releaseBuffers();
        try {
            build(object, *window);
        } catch (...) {
            object.releaseBuffers();
            object.desc = previous; // This size worked before.
            build(object, *window);
            throw;
        }
        return hresult::kOk;
    }

    uint32_t setFullscreenState(HleCall& call) { // (fullscreen, target)
        com_.self<SwapChainObject>(call);
        require(call.arg32(1) == 0, "exclusive fullscreen");
        return hresult::kOk;
    }
    uint32_t getFullscreenState(HleCall& call) { // (fullscreen, target)
        com_.self<SwapChainObject>(call);
        if (call.arg(1) != 0) {
            memory_.write<uint32_t>(call.arg(1), 0);
        }
        if (call.arg(2) != 0) {
            memory_.write<GuestAddr>(call.arg(2), 0);
        }
        return hresult::kOk;
    }

    uint32_t getDesc(HleCall& call) {
        const auto& object = com_.self<SwapChainObject>(call);
        const abi::DxgiSwapChainDesc1& desc = object.desc;
        memory_.write(call.arg(1),
                      abi::DxgiSwapChainDesc{{desc.width, desc.height, {0, 0}, desc.format, 0, 0},
                                             desc.sample, desc.usage, desc.bufferCount,
                                             object.window, 1, desc.swapEffect, desc.flags, 0});
        return hresult::kOk;
    }
    uint32_t getDesc1(HleCall& call) {
        memory_.write(call.arg(1), com_.self<SwapChainObject>(call).desc);
        return hresult::kOk;
    }
    uint32_t getFullscreenDesc(HleCall& call) {
        com_.self<SwapChainObject>(call);
        memory_.write(call.arg(1), abi::SwapChainFullscreenDesc{{0, 0}, 0, 0, 1});
        return hresult::kOk;
    }
    uint32_t getHwnd(HleCall& call) {
        memory_.write(call.arg(1), com_.self<SwapChainObject>(call).window);
        return hresult::kOk;
    }
    uint32_t getLastPresentCount(HleCall& call) {
        memory_.write(call.arg(1), com_.self<SwapChainObject>(call).presentCount);
        return hresult::kOk;
    }

    // Only DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, which is ordinary sRGB.
    uint32_t checkColorSpaceSupport(HleCall& call) { // (colorSpace, out)
        constexpr uint32_t kSupportsPresent = 1;
        com_.self<SwapChainObject>(call);
        memory_.write<uint32_t>(call.arg(2), call.arg32(1) == 0 ? kSupportsPresent : 0);
        return hresult::kOk;
    }
    uint32_t setColorSpace(HleCall& call) { // (colorSpace)
        com_.self<SwapChainObject>(call);
        demand(call.arg32(1) == 0, "unsupported color space");
        return hresult::kOk;
    }

    os::ComRuntime com_;
    GuestMemory& memory_;
    std::shared_ptr<Device> device_;
    std::shared_ptr<D3D12Interop> d3d12_;
    std::shared_ptr<os::WindowManager> windows_;
    SurfaceProvider openSurface_;
};

} // namespace

void registerDxgi(os::GuestProcess& process, std::shared_ptr<Device> device,
                  std::shared_ptr<D3D12Interop> d3d12, std::shared_ptr<os::WindowManager> windows,
                  SurfaceProvider openSurface) {
    const auto dxgi = std::make_shared<Dxgi>(process, std::move(device), d3d12, std::move(windows),
                                             std::move(openSurface));
    // Weak, because `dxgi` owns `d3d12`.
    d3d12->setAdapterCheck([weak = std::weak_ptr<Dxgi>(dxgi)](GuestAddr address) {
        const auto owner = weak.lock();
        return owner != nullptr && owner->isAdapter(address);
    });
    const auto simple = [dxgi](HleCall& call) {
        dxgi->createFactory(call, 0, call.arg(0), call.arg(1));
    };
    process.hle().add("dxgi.dll", "CreateDXGIFactory", simple);
    process.hle().add("dxgi.dll", "CreateDXGIFactory1", simple);
    process.hle().add("dxgi.dll", "CreateDXGIFactory2", [dxgi](HleCall& call) {
        dxgi->createFactory(call, call.arg32(0), call.arg(1), call.arg(2));
    });
}

} // namespace macx::gpu
