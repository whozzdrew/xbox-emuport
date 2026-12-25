#include "gpu_dx12_metal/d3d12_com.hpp"

#include "common/log.hpp"
#include "gpu_dx12_metal/command_list.hpp"
#include "gpu_dx12_metal/d3d12_abi.hpp"
#include "os_hle/com.hpp"

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <map>
#include <new>
#include <optional>
#include <utility>

namespace macx::gpu {
namespace {

using os::ComMethod;
using os::ComObject;
using os::Guid;
using os::HleCall;
using os::makeGuid;
using os::UnimplementedSyscallException;
namespace hresult = os::hresult;

constexpr uint32_t kDxgiInvalidCall = 0x887A0001;
constexpr uint32_t kDxgiSdkComponentMissing = 0x887A002D;

constexpr Guid kIidObject =
    makeGuid(0xc4fec28f, 0x7966, 0x4e95, {0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8});
constexpr Guid kIidDeviceChild =
    makeGuid(0x905db94b, 0xa00c, 0x4140, {0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57});
constexpr Guid kIidPageable =
    makeGuid(0x63ee58fb, 0x1268, 0x4835, {0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6});
constexpr Guid kIidRootSignature =
    makeGuid(0xc54a6b66, 0x72df, 0x4ee8, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14});
constexpr Guid kIidResource =
    makeGuid(0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad});
constexpr Guid kIidCommandAllocator =
    makeGuid(0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24});
constexpr Guid kIidFence =
    makeGuid(0x0a753dcf, 0xc4d8, 0x4b91, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76});
constexpr Guid kIidPipelineState =
    makeGuid(0x765a30f3, 0xf624, 0x4c6f, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45});
constexpr Guid kIidDescriptorHeap =
    makeGuid(0x8efb471d, 0x616c, 0x4f49, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51});
constexpr Guid kIidCommandList =
    makeGuid(0x7116d91c, 0xe7e4, 0x47ce, {0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5});
constexpr Guid kIidGraphicsCommandList =
    makeGuid(0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55});
constexpr Guid kIidCommandQueue =
    makeGuid(0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed});
constexpr Guid kIidDevice =
    makeGuid(0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7});

constexpr uint32_t kDescriptorSize = 32; // GetDescriptorHandleIncrementSize, for every heap type.
constexpr uint32_t kAllSubresources = 0xFFFFFFFF;

// Guest arrays are read one element at a time after checking their length against this, so that a
// garbage count is an error and not a huge allocation.
constexpr uint32_t kMaxArray = 65536;
constexpr uint64_t kMaxBlob = 64 << 20;

// --- Host state of each object --------------------------------------------------------------------

struct NamedObject : ComObject {
    std::string name; // From SetName, for error messages.
};
struct DeviceObject final : NamedObject {
    uint32_t removedReason = hresult::kOk;
};
struct QueueObject final : NamedObject {
    std::unique_ptr<CommandQueue> queue;
    abi::CommandQueueDesc desc{};
};
struct AllocatorObject final : NamedObject {
    uint32_t type = 0;
    // True while a command list records into this allocator. Shared, as either may go first.
    std::shared_ptr<bool> inUse = std::make_shared<bool>(false);
};
struct ResourceObject final : NamedObject {
    ResourcePtr resource;
    abi::ResourceDesc desc{};
    abi::HeapProperties heap{};
    GuestMemory* memory = nullptr;
    GuestAddr mapped = 0;

    void released() override {
        if (mapped != 0) {
            memory->unmap(mapped);
        }
    }
};
struct HeapObject final : NamedObject {
    DescriptorHeapPtr heap;
    abi::DescriptorHeapDesc desc{};
    // Handles are addresses in an inaccessible guest range of the heap's size: unique to the heap,
    // and faulting if the guest wrongly dereferences one.
    GuestAddr base = 0;
    GuestMemory* memory = nullptr;
    std::map<GuestAddr, HeapObject*>* registry = nullptr;

    void released() override {
        registry->erase(base);
        memory->unmap(base);
    }
};
struct FenceObject final : NamedObject {
    std::shared_ptr<Fence> fence;
    uint64_t highestSignal = 0; // Of all signals requested so far, on any queue or the CPU.
    struct Waiter {
        uint64_t value;
        std::shared_ptr<os::Event> event;
    };
    std::vector<Waiter> waiters; // For values beyond highestSignal.

    void setWhenCompleted(const Waiter& waiter) {
        waiter.event->expect();
        fence->onCompletion(waiter.value, [event = waiter.event] { event->fulfil(); });
    }
    // Call once a signal has been requested.
    void signalRequested(uint64_t value) {
        highestSignal = std::max(highestSignal, value);
        std::erase_if(waiters, [this](const Waiter& waiter) {
            const bool due = waiter.value <= highestSignal;
            if (due) {
                setWhenCompleted(waiter);
            }
            return due;
        });
    }
};
struct RootSignatureObject final : NamedObject {
    RootSignaturePtr rootSignature;
};
struct PipelineObject final : NamedObject {
    PipelineStatePtr pipeline;
};
struct ListObject final : NamedObject {
    struct BoundHeap {
        GuestAddr base = 0;
        DescriptorHeapPtr heap;
    };
    CommandList list;
    uint32_t type = 0;
    bool open = true;
    bool failed = false; // A command broke a rule since the last Reset.
    std::shared_ptr<bool> allocatorInUse;
    std::vector<BoundHeap> heaps;

    void released() override {
        if (open) {
            *allocatorInUse = false;
        }
    }
};

template <typename Enum>
Enum checkedEnum(uint32_t value, Enum first, Enum last, const char* what) {
    if (value < static_cast<uint32_t>(first) || value > static_cast<uint32_t>(last)) {
        throw UnimplementedGpuFeature(strf("%s %u", what, value));
    }
    return static_cast<Enum>(value);
}

void require(bool supported, const char* feature) {
    if (!supported) {
        throw UnimplementedGpuFeature(feature);
    }
}

// --- d3d12.dll ------------------------------------------------------------------------------------

class D3D12 final : public D3D12Interop {
public:
    D3D12(os::GuestProcess& process, std::shared_ptr<Device> device,
          std::shared_ptr<IShaderTranslator> translator)
        : com_(process, "d3d12.dll"), memory_(process.memory()), device_(std::move(device)),
          translator_(std::move(translator)) {
        defineDevice();
        defineCommandQueue();
        defineCommandList();
        defineResource();
        defineSmallObjects();
    }

    // HRESULT D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL minimum, REFIID, void** out)
    void createDevice(HleCall& call) {
        constexpr uint32_t kLevel11_0 = 0xB000;
        constexpr uint32_t kLevel12_2 = 0xC200;
        if (call.arg(0) != 0 && !(isAdapter_ && isAdapter_(call.arg(0)))) {
            log(LogChannel::Gpu, LogLevel::Error, "D3D12CreateDevice: not a DXGI adapter");
            call.setReturn(hresult::kInvalidArg);
            return;
        }
        if (call.arg32(1) < kLevel11_0 || call.arg32(1) > kLevel12_2) {
            call.setReturn(hresult::kInvalidArg);
            return;
        }
        if (call.arg(3) == 0) {
            call.setReturn(hresult::kFalse); // Only asking whether it would work.
            return;
        }
        const GuestAddr created = com_.create("ID3D12Device", std::make_unique<DeviceObject>());
        call.setReturn(com_.handOver(created, call.arg(2), call.arg(3)));
    }

    // --- D3D12Interop

    os::ComRuntime& objects() override { return com_; }
    CommandQueue* queueAt(GuestAddr address) override {
        const auto* object = com_.tryGet<QueueObject>(address);
        return object != nullptr ? object->queue.get() : nullptr;
    }
    uint32_t removedReason(GuestAddr child) override {
        return com_.get<DeviceObject>(com_.parentOf(child)).removedReason;
    }
    GuestAddr createBackBuffer(GuestAddr queue, ResourcePtr buffer) override {
        const ResourceDesc& desc = buffer->desc();
        auto object = std::make_unique<ResourceObject>();
        object->desc.dimension = static_cast<uint32_t>(desc.dimension);
        object->desc.alignment = 65536;
        object->desc.width = desc.width;
        object->desc.height = desc.height;
        object->desc.depthOrArraySize = 1;
        object->desc.mipLevels = 1;
        object->desc.format = static_cast<uint32_t>(desc.format);
        object->desc.sample = {1, 0};
        object->desc.flags = desc.flags;
        object->heap = {static_cast<uint32_t>(HeapType::Default), 0, 0, 1, 1};
        object->memory = &memory_;
        object->resource = std::move(buffer);
        return com_.create("ID3D12Resource", std::move(object), com_.parentOf(queue));
    }
    void setAdapterCheck(std::function<bool(GuestAddr)> isAdapter) override {
        isAdapter_ = std::move(isAdapter);
    }

private:
    using Method = void (D3D12::*)(HleCall&);

    // --- Error translation

    std::string label(GuestAddr object) const {
        const std::string& name = com_.get<NamedObject>(object).name;
        return name.empty() ? strf("0x%" PRIx64, object) : "\"" + name + "\"";
    }
    void report(HleCall& call, const char* method, const char* problem) const {
        log(LogChannel::Gpu, LogLevel::Error,
            strf("%s on %s: %s", method, label(call.arg(0)).c_str(), problem));
    }

    // A method returning an HRESULT, which `body` provides.
    template <typename Body>
    ComMethod returning(const char* name, Body body) {
        return {name, [this, name, body](HleCall& call) {
                    try {
                        call.setReturn((this->*body)(call));
                    } catch (const UnimplementedGpuFeature& feature) {
                        throw UnimplementedSyscallException(feature.what());
                    } catch (const GpuError& error) {
                        report(call, name, error.what());
                        call.setReturn(hresult::kInvalidArg);
                    } catch (const std::bad_alloc&) {
                        call.setReturn(hresult::kOutOfMemory);
                    }
                }};
    }
    // A void method of the device or a queue. Direct3D has no way to report misuse of these other
    // than removing the device.
    ComMethod removing(const char* name, Method body) {
        return {name, [this, name, body](HleCall& call) {
                    try {
                        (this->*body)(call);
                    } catch (const UnimplementedGpuFeature& feature) {
                        throw UnimplementedSyscallException(feature.what());
                    } catch (const GpuError& error) {
                        report(call, name, error.what());
                        const GuestAddr parent = com_.parentOf(call.arg(0));
                        com_.get<DeviceObject>(parent != 0 ? parent : call.arg(0)).removedReason =
                            kDxgiInvalidCall;
                    }
                }};
    }
    // A command. Misuse is remembered and makes Close fail.
    ComMethod recording(const char* name, void (D3D12::*body)(HleCall&, ListObject&)) {
        return {name, [this, name, body](HleCall& call) {
                    auto& list = com_.self<ListObject>(call);
                    try {
                        (this->*body)(call, list);
                    } catch (const UnimplementedGpuFeature& feature) {
                        throw UnimplementedSyscallException(feature.what());
                    } catch (const GpuError& error) {
                        report(call, name, error.what());
                        list.failed = list.failed || list.open;
                    }
                }};
    }
    static ComMethod unimplemented(const char* name) { return {name, {}}; }

    // --- ID3D12Object and ID3D12DeviceChild

    std::vector<ComMethod> objectMethods() {
        return {unimplemented("GetPrivateData"), unimplemented("SetPrivateData"),
                unimplemented("SetPrivateDataInterface"), returning("SetName", &D3D12::setName)};
    }
    uint32_t setName(HleCall& call) {
        constexpr size_t kLongest = 1024;
        std::string name;
        if (call.arg(1) == 0) {
            return hresult::kInvalidArg;
        }
        for (size_t i = 0; i < kLongest; ++i) {
            const auto c = memory_.read<uint16_t>(call.arg(1) + i * 2);
            if (c == 0) {
                break;
            }
            name += c < 0x80 ? static_cast<char>(c) : '?'; // Only used in log messages.
        }
        com_.self<NamedObject>(call).name = std::move(name);
        return hresult::kOk;
    }
    uint32_t getDevice(HleCall& call) {
        com_.self<NamedObject>(call);
        return com_.queryInterface(com_.parentOf(call.arg(0)), call.arg(1), call.arg(2));
    }

    // Defines an ID3D12DeviceChild with its own methods after the inherited ones.
    void defineChild(const char* name, std::vector<Guid> iids, std::vector<ComMethod> own) {
        std::vector<ComMethod> methods = objectMethods();
        methods.push_back(returning("GetDevice", &D3D12::getDevice));
        std::move(own.begin(), own.end(), std::back_inserter(methods));
        iids.insert(iids.end(), {kIidObject, kIidDeviceChild});
        com_.define({name, std::move(iids), std::move(methods)});
    }

    // Creates a child of the device in `this` and hands it to the guest.
    uint32_t give(HleCall& call, const char* interface, std::unique_ptr<ComObject> object,
                  GuestAddr iid, GuestAddr out) {
        return com_.handOver(com_.create(interface, std::move(object), call.arg(0)), iid, out);
    }

    std::vector<uint8_t> readBlob(GuestAddr address, uint64_t size) const {
        if (address == 0 || size == 0 || size > kMaxBlob) {
            throw GpuError("bad bytecode pointer or size");
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        memory_.readBytes(address, bytes.data(), bytes.size());
        return bytes;
    }

    // --- ID3D12Device

    void defineDevice() {
        std::vector<ComMethod> methods = objectMethods();
        std::vector<ComMethod> own = {
            {"GetNodeCount", [](HleCall& call) { call.setReturn(1); }},
            returning("CreateCommandQueue", &D3D12::createCommandQueue),
            returning("CreateCommandAllocator", &D3D12::createCommandAllocator),
            returning("CreateGraphicsPipelineState", &D3D12::createGraphicsPipelineState),
            unimplemented("CreateComputePipelineState"),
            returning("CreateCommandList", &D3D12::createCommandList),
            returning("CheckFeatureSupport", &D3D12::checkFeatureSupport),
            returning("CreateDescriptorHeap", &D3D12::createDescriptorHeap),
            {"GetDescriptorHandleIncrementSize",
             [](HleCall& call) { call.setReturn(kDescriptorSize); }},
            returning("CreateRootSignature", &D3D12::createRootSignature),
            removing("CreateConstantBufferView", &D3D12::createConstantBufferView),
            removing("CreateShaderResourceView", &D3D12::createShaderResourceView),
            unimplemented("CreateUnorderedAccessView"),
            removing("CreateRenderTargetView", &D3D12::createRenderTargetView),
            removing("CreateDepthStencilView", &D3D12::createDepthStencilView),
            removing("CreateSampler", &D3D12::createSampler),
            unimplemented("CopyDescriptors"),
            removing("CopyDescriptorsSimple", &D3D12::copyDescriptorsSimple),
            unimplemented("GetResourceAllocationInfo"),
            unimplemented("GetCustomHeapProperties"),
            returning("CreateCommittedResource", &D3D12::createCommittedResource),
            unimplemented("CreateHeap"),
            unimplemented("CreatePlacedResource"),
            unimplemented("CreateReservedResource"),
            unimplemented("CreateSharedHandle"),
            unimplemented("OpenSharedHandle"),
            unimplemented("OpenSharedHandleByName"),
            unimplemented("MakeResident"),
            unimplemented("Evict"),
            returning("CreateFence", &D3D12::createFence),
            {"GetDeviceRemovedReason",
             [this](HleCall& call) {
                 call.setReturn(com_.self<DeviceObject>(call).removedReason);
             }},
            removing("GetCopyableFootprints", &D3D12::getCopyableFootprints),
            unimplemented("CreateQueryHeap"),
            unimplemented("SetStablePowerState"),
            unimplemented("CreateCommandSignature"),
            unimplemented("GetResourceTiling"),
            {"GetAdapterLuid",
             [this](HleCall& call) {
                 com_.self<DeviceObject>(call);
                 returnStruct(call, device_->adapter().id);
             }},
        };
        std::move(own.begin(), own.end(), std::back_inserter(methods));
        com_.define({"ID3D12Device", {kIidDevice, kIidObject}, std::move(methods)});
    }

    static void requireListType(uint32_t type) {
        // Direct, compute and copy. The others are bundles and video.
        require(type == 0 || type == 2 || type == 3, "bundles and video command lists");
    }

    uint32_t createCommandQueue(HleCall& call) { // (desc, iid, out)
        auto object = std::make_unique<QueueObject>();
        object->desc = memory_.read<abi::CommandQueueDesc>(call.arg(1));
        requireListType(object->desc.type);
        object->queue = device_->createCommandQueue();
        return give(call, "ID3D12CommandQueue", std::move(object), call.arg(2), call.arg(3));
    }

    uint32_t createCommandAllocator(HleCall& call) { // (type, iid, out)
        requireListType(call.arg32(1));
        auto object = std::make_unique<AllocatorObject>();
        object->type = call.arg32(1);
        return give(call, "ID3D12CommandAllocator", std::move(object), call.arg(2), call.arg(3));
    }

    // (nodeMask, type, allocator, initialPipeline, iid, out)
    uint32_t createCommandList(HleCall& call) {
        requireListType(call.arg32(2));
        auto object = std::make_unique<ListObject>();
        object->type = call.arg32(2);
        beginRecording(*object, call.arg(3), call.arg(4));
        return give(call, "ID3D12GraphicsCommandList", std::move(object), call.arg(5),
                    call.arg(6));
    }

    void beginRecording(ListObject& object, GuestAddr allocator, GuestAddr pipeline) {
        auto& memory = com_.get<AllocatorObject>(allocator);
        if (memory.type != object.type) {
            throw GpuError("the command allocator is for another type of list");
        }
        if (*memory.inUse) {
            throw GpuError("the command allocator is in use by another open command list");
        }
        object.list.reset();
        if (pipeline != 0) {
            object.list.setPipelineState(com_.get<PipelineObject>(pipeline).pipeline);
        }
        object.open = true;
        object.failed = false;
        object.heaps.clear();
        object.allocatorInUse = memory.inUse;
        *memory.inUse = true;
    }

    uint32_t checkFeatureSupport(HleCall& call) { // (feature, data, size)
        constexpr uint32_t kArchitecture = 1;
        constexpr uint32_t kRootSignature = 12;
        const GuestAddr data = call.arg(2);
        const uint32_t size = call.arg32(3);
        switch (call.arg32(1)) {
        case kArchitecture: {
            struct Architecture {
                uint32_t nodeIndex, tileBasedRenderer, uma, cacheCoherentUma;
            };
            if (size != sizeof(Architecture)) {
                return hresult::kInvalidArg;
            }
            const auto node = memory_.read<uint32_t>(data);
            memory_.write(data, Architecture{node, 1, 1, 1}); // True of every Apple GPU.
            return hresult::kOk;
        }
        case kRootSignature: {
            constexpr uint32_t kVersion1_1 = 2;
            if (size != sizeof(uint32_t)) {
                return hresult::kInvalidArg;
            }
            memory_.write(data, std::min(memory_.read<uint32_t>(data), kVersion1_1));
            return hresult::kOk;
        }
        default: throw UnimplementedGpuFeature(strf("feature query %u", call.arg32(1)));
        }
    }

    uint32_t createDescriptorHeap(HleCall& call) { // (desc, iid, out)
        constexpr uint32_t kShaderVisible = 1;
        constexpr uint32_t kMaxDescriptors = 1'000'000; // The tier 1 and 2 limit.
        const auto desc = memory_.read<abi::DescriptorHeapDesc>(call.arg(1));
        if (desc.type > static_cast<uint32_t>(DescriptorHeapType::Dsv) ||
            desc.flags > kShaderVisible || desc.count > kMaxDescriptors) {
            throw GpuError("bad descriptor heap description");
        }
        auto object = std::make_unique<HeapObject>();
        object->desc = desc;
        object->heap = device_->createDescriptorHeap(static_cast<DescriptorHeapType>(desc.type),
                                                     desc.count, desc.flags == kShaderVisible);
        object->base = memory_.allocate(uint64_t{desc.count} * kDescriptorSize, Prot::None,
                                        "descriptor-heap");
        object->memory = &memory_;
        object->registry = &descriptorHeaps_;
        descriptorHeaps_[object->base] = object.get();
        return give(call, "ID3D12DescriptorHeap", std::move(object), call.arg(2), call.arg(3));
    }

    uint32_t createRootSignature(HleCall& call) { // (nodeMask, blob, size, iid, out)
        const ShaderContainer container(readBlob(call.arg(2), call.arg(3)));
        auto object = std::make_unique<RootSignatureObject>();
        object->rootSignature = std::make_shared<RootSignature>(parseRootSignature(container));
        return give(call, "ID3D12RootSignature", std::move(object), call.arg(4), call.arg(5));
    }

    uint32_t createFence(HleCall& call) { // (initialValue, flags, iid, out)
        require(call.arg32(2) == 0, "shared fences");
        auto object = std::make_unique<FenceObject>();
        object->fence = device_->createFence(call.arg(1));
        object->highestSignal = call.arg(1);
        return give(call, "ID3D12Fence", std::move(object), call.arg(3), call.arg(4));
    }

    // --- Resources

    ResourceDesc convert(abi::ResourceDesc& desc) const {
        constexpr uint32_t kDenyShaderResource = 0x8;
        constexpr uint32_t kRowMajor = 1;
        const auto dimension = static_cast<ResourceDimension>(desc.dimension);
        require(dimension == ResourceDimension::Buffer ||
                    dimension == ResourceDimension::Texture2D,
                "1D and 3D textures");
        require(desc.depthOrArraySize == 1, "texture arrays");
        require(desc.sample.count == 1, "multisampled textures");
        require((desc.flags & ~(resource_flag::kAllowRenderTarget |
                                resource_flag::kAllowDepthStencil | kDenyShaderResource)) == 0,
                "unordered access and shared resources");
        ResourceDesc out;
        out.dimension = dimension;
        out.width = desc.width;
        out.height = desc.height;
        out.format = static_cast<Format>(desc.format);
        out.flags = desc.flags & ~kDenyShaderResource;
        if (dimension == ResourceDimension::Buffer) {
            if (desc.height != 1 || desc.mipLevels != 1 || desc.format != 0 ||
                desc.layout != kRowMajor) {
                throw GpuError("bad buffer description");
            }
        } else {
            require(desc.layout == 0, "textures with a fixed layout");
            if (desc.mipLevels == 0) { // A full chain.
                const uint64_t largest = std::max<uint64_t>(desc.width, desc.height);
                desc.mipLevels = static_cast<uint16_t>(std::bit_width(largest));
            }
        }
        out.mipLevels = desc.mipLevels;
        return out;
    }

    // (heapProperties, heapFlags, desc, initialState, clearValue, iid, out). The clear value and
    // the heap flags only affect performance and where the heap may be used.
    uint32_t createCommittedResource(HleCall& call) {
        auto object = std::make_unique<ResourceObject>();
        object->heap = memory_.read<abi::HeapProperties>(call.arg(1));
        object->desc = memory_.read<abi::ResourceDesc>(call.arg(3));
        const HeapType heap =
            checkedEnum(object->heap.type, HeapType::Default, HeapType::Readback, "heap type");
        const auto state = static_cast<ResourceState>(call.arg32(4));
        if ((heap == HeapType::Upload && state != ResourceState::GenericRead) ||
            (heap == HeapType::Readback && state != ResourceState::CopyDest)) {
            throw GpuError("upload resources start in GENERIC_READ, readback ones in COPY_DEST");
        }
        object->resource = device_->createResource(heap, convert(object->desc), state);
        object->memory = &memory_;
        if (call.arg(7) == 0) {
            return hresult::kFalse;
        }
        if (!object->resource->isTexture()) {
            std::erase_if(buffers_, [](const auto& entry) { return entry.second.expired(); });
            buffers_[object->resource->gpuAddress()] = object->resource;
        }
        return give(call, "ID3D12Resource", std::move(object), call.arg(6), call.arg(7));
    }

    // (desc, firstSubresource, count, baseOffset, layouts, rowCounts, rowSizes, totalBytes)
    void getCopyableFootprints(HleCall& call) {
        auto raw = memory_.read<abi::ResourceDesc>(call.arg(1));
        const ResourceDesc desc = convert(raw);
        const uint32_t first = call.arg32(2);
        const uint32_t count = call.arg32(3);
        if (first > desc.mipLevels || count > desc.mipLevels - first) {
            throw GpuError("footprint of a subresource the texture does not have");
        }
        const bool buffer = desc.dimension == ResourceDimension::Buffer;
        const uint64_t texel = buffer ? 1 : bytesPerTexel(desc.format);
        const uint64_t base = call.arg(4);
        uint64_t end = base;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t mip = first + i;
            const auto width = static_cast<uint32_t>(std::max<uint64_t>(desc.width >> mip, 1));
            const uint32_t height = std::max(desc.height >> mip, 1u);
            const uint64_t rowSize = width * texel;
            const uint64_t rowPitch = (rowSize + 255) & ~uint64_t{255};
            const uint64_t offset = (end + 511) & ~uint64_t{511};
            end = offset + rowPitch * (height - 1) + rowSize;
            if (call.arg(5) != 0) {
                memory_.write(call.arg(5) + i * sizeof(abi::PlacedFootprint),
                              abi::PlacedFootprint{offset,
                                                   {raw.format, width, height, 1,
                                                    static_cast<uint32_t>(rowPitch)},
                                                   0});
            }
            if (call.arg(6) != 0) {
                memory_.write<uint32_t>(call.arg(6) + i * 4, height);
            }
            if (call.arg(7) != 0) {
                memory_.write<uint64_t>(call.arg(7) + uint64_t{i} * 8, rowSize);
            }
        }
        if (call.arg(8) != 0) {
            memory_.write<uint64_t>(call.arg(8), end - base);
        }
    }

    void defineResource() {
        defineChild("ID3D12Resource", {kIidResource, kIidPageable},
                    {returning("Map", &D3D12::map),
                     {"Unmap", [this](HleCall& call) { com_.self<ResourceObject>(call); }},
                     {"GetDesc",
                      [this](HleCall& call) {
                          returnStruct(call, com_.self<ResourceObject>(call).desc);
                      }},
                     {"GetGPUVirtualAddress",
                      [this](HleCall& call) {
                          call.setReturn(com_.self<ResourceObject>(call).resource->gpuAddress());
                      }},
                     unimplemented("WriteToSubresource"),
                     unimplemented("ReadFromSubresource"),
                     returning("GetHeapProperties", &D3D12::getHeapProperties)});
    }

    // (subresource, readRange, out). The guest maps the very memory the GPU uses, and the mapping
    // stays until the resource is released: Unmap only promises that the guest is done with it.
    uint32_t map(HleCall& call) {
        auto& object = com_.self<ResourceObject>(call);
        if (call.arg32(1) != 0) {
            throw GpuError("Map of a subresource that does not exist");
        }
        if (object.mapped == 0) {
            void* host = object.resource->map();
            object.mapped = memory_.allocateAlias(host, object.resource->mappedSize(),
                                                  Prot::Read | Prot::Write, "d3d12-buffer");
        }
        if (call.arg(3) != 0) {
            memory_.write(call.arg(3), object.mapped);
        }
        return hresult::kOk;
    }

    uint32_t getHeapProperties(HleCall& call) { // (properties, flags)
        const auto& object = com_.self<ResourceObject>(call);
        if (call.arg(1) != 0) {
            memory_.write(call.arg(1), object.heap);
        }
        if (call.arg(2) != 0) {
            memory_.write<uint32_t>(call.arg(2), 0);
        }
        return hresult::kOk;
    }

    // The Microsoft ABI returns every structure from a member function through a hidden pointer,
    // passed after `this`, even one that would fit in RAX.
    template <typename T>
    void returnStruct(HleCall& call, const T& value) {
        memory_.write(call.arg(1), value);
        call.setReturn(call.arg(1));
    }

    // --- Descriptors

    DescriptorRef resolve(GuestAddr handle) const {
        auto it = descriptorHeaps_.upper_bound(handle);
        if (it != descriptorHeaps_.begin()) {
            --it;
            const uint64_t offset = handle - it->first;
            if (offset % kDescriptorSize == 0 &&
                offset / kDescriptorSize < it->second->desc.count) {
                return {it->second->heap.get(), static_cast<uint32_t>(offset / kDescriptorSize)};
            }
        }
        throw GpuError(strf("0x%" PRIx64 " is not a descriptor handle", handle));
    }
    DescriptorRef resolve(GuestAddr handle, DescriptorHeapType type) const {
        const DescriptorRef ref = resolve(handle);
        if (ref.heap->type() != type) {
            throw GpuError("descriptor handle from a heap of the wrong type");
        }
        return ref;
    }
    static DescriptorHeap& writable(const DescriptorRef& ref) {
        return const_cast<DescriptorHeap&>(*ref.heap); // Every heap is created non-const.
    }
    ResourcePtr resourceAt(GuestAddr object) const {
        return object != 0 ? com_.get<ResourceObject>(object).resource : nullptr;
    }

    void createConstantBufferView(HleCall& call) { // (desc, handle)
        const auto desc = memory_.read<abi::ConstantBufferViewDesc>(call.arg(1));
        const DescriptorRef target = resolve(call.arg(2));
        auto it = buffers_.upper_bound(desc.bufferLocation);
        const ResourcePtr buffer = it != buffers_.begin() ? std::prev(it)->second.lock() : nullptr;
        if (!buffer) {
            throw GpuError("constant buffer view of an address that is not in a buffer");
        }
        writable(target).createConstantBufferView(
            target.index, buffer, desc.bufferLocation - buffer->gpuAddress(), desc.size);
    }

    void createShaderResourceView(HleCall& call) { // (resource, desc, handle)
        constexpr uint32_t kBuffer = 1;
        constexpr uint32_t kTexture2D = 4;
        constexpr uint32_t kIdentityMapping = 0x1688;
        constexpr uint32_t kRaw = 1;
        const DescriptorRef target = resolve(call.arg(3));
        const ResourcePtr resource = resourceAt(call.arg(1));
        require(resource != nullptr, "null shader resource views");
        if (call.arg(2) == 0) {
            writable(target).createTextureView(target.index, resource);
            return;
        }
        const auto desc = memory_.read<abi::ShaderResourceViewDesc>(call.arg(2));
        require(desc.componentMapping == kIdentityMapping, "shader resource view swizzles");
        if (desc.dimension == kTexture2D) {
            const auto& view = desc.texture2D;
            const uint16_t levels = resource->desc().mipLevels;
            require(view.mostDetailedMip == 0 && view.planeSlice == 0 &&
                        view.minLodClamp <= 0 &&
                        (view.mipLevels == kAllSubresources || view.mipLevels == levels),
                    "views of some of a texture's mip levels");
            writable(target).createTextureView(target.index, resource,
                                               static_cast<Format>(desc.format));
        } else {
            require(desc.dimension == kBuffer, "shader resource views other than 2D and buffers");
            const auto& view = desc.buffer;
            const uint64_t stride = view.flags == kRaw ? 4 : view.structureStride;
            require(stride != 0, "typed buffer views");
            if (view.firstElement > UINT32_MAX) {
                throw GpuError("buffer view outside its buffer");
            }
            writable(target).createBufferView(target.index, resource, view.firstElement * stride,
                                              view.elementCount * stride);
        }
    }

    void createRenderTargetView(HleCall& call) { // (resource, desc, handle)
        constexpr uint32_t kTexture2D = 4;
        const DescriptorRef target = resolve(call.arg(3));
        const ResourcePtr resource = resourceAt(call.arg(1));
        require(resource != nullptr, "null render target views");
        Format format = Format::Unknown;
        uint32_t mip = 0;
        if (call.arg(2) != 0) {
            const auto desc = memory_.read<abi::RenderTargetViewDesc>(call.arg(2));
            require(desc.dimension == kTexture2D && desc.planeSlice == 0,
                    "render target views other than 2D");
            format = static_cast<Format>(desc.format);
            mip = desc.mipSlice;
        }
        writable(target).createRenderTargetView(target.index, resource, format, mip);
    }

    void createDepthStencilView(HleCall& call) { // (resource, desc, handle)
        constexpr uint32_t kTexture2D = 3;
        const DescriptorRef target = resolve(call.arg(3));
        const ResourcePtr resource = resourceAt(call.arg(1));
        require(resource != nullptr, "null depth stencil views");
        if (call.arg(2) != 0) {
            const auto desc = memory_.read<abi::DepthStencilViewDesc>(call.arg(2));
            const auto format = static_cast<Format>(desc.format);
            require(desc.dimension == kTexture2D && desc.mipSlice == 0 && desc.flags == 0 &&
                        (format == Format::Unknown || format == resource->desc().format),
                    "depth stencil views other than of a whole 2D texture");
        }
        writable(target).createDepthStencilView(target.index, resource);
    }

    void createSampler(HleCall& call) { // (desc, handle)
        const auto desc = memory_.read<abi::SamplerDesc>(call.arg(1));
        const DescriptorRef target = resolve(call.arg(2));
        const auto address = [](uint32_t mode) {
            return checkedEnum(mode, TextureAddressMode::Wrap, TextureAddressMode::MirrorOnce,
                               "texture address mode");
        };
        SamplerDesc out;
        require(desc.filter <= 0xFF, "minimum and maximum filters");
        out.filter = desc.filter;
        out.addressU = address(desc.addressU);
        out.addressV = address(desc.addressV);
        out.addressW = address(desc.addressW);
        const bool border = out.addressU == TextureAddressMode::Border ||
                            out.addressV == TextureAddressMode::Border ||
                            out.addressW == TextureAddressMode::Border;
        const bool transparentBlack = std::all_of(
            desc.borderColor.begin(), desc.borderColor.end(), [](float c) { return c == 0; });
        require(!border || transparentBlack, "border colors other than transparent black");
        require(desc.mipLodBias == 0, "mip level bias");
        out.maxAnisotropy = desc.maxAnisotropy;
        constexpr uint32_t kComparisonFilter = 0x80;
        if ((desc.filter & kComparisonFilter) != 0) {
            out.comparison = checkedEnum(desc.comparison, ComparisonFunc::Never,
                                         ComparisonFunc::Always, "comparison function");
        }
        out.minLod = desc.minLod;
        out.maxLod = desc.maxLod;
        writable(target).createSampler(target.index, out);
    }

    void copyDescriptorsSimple(HleCall& call) { // (count, dest, source, heapType)
        const uint32_t count = call.arg32(1);
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t offset = uint64_t{i} * kDescriptorSize;
            const DescriptorRef target = resolve(call.arg(2) + offset);
            const DescriptorRef source = resolve(call.arg(3) + offset);
            writable(target).copyDescriptor(target.index, *source.heap, source.index);
        }
    }

    // --- Pipeline states

    static RenderTargetBlend convert(const abi::RenderTargetBlendDesc& desc) {
        RenderTargetBlend out;
        require(desc.logicOpEnable == 0, "logic operations");
        out.writeMask = desc.writeMask;
        out.enable = desc.blendEnable != 0;
        if (out.enable) { // Otherwise the rest is ignored, and often left zero.
            const auto factor = [](uint32_t value) {
                return checkedEnum(value, BlendFactor::Zero, BlendFactor::SrcAlphaSat,
                                   "blend factor");
            };
            const auto op = [](uint32_t value) {
                return checkedEnum(value, BlendOp::Add, BlendOp::Max, "blend operation");
            };
            out.src = factor(desc.srcBlend);
            out.dest = factor(desc.destBlend);
            out.op = op(desc.blendOp);
            out.srcAlpha = factor(desc.srcBlendAlpha);
            out.destAlpha = factor(desc.destBlendAlpha);
            out.opAlpha = op(desc.blendOpAlpha);
        }
        return out;
    }

    uint32_t createGraphicsPipelineState(HleCall& call) { // (desc, iid, out)
        const auto desc = memory_.read<abi::GraphicsPipelineStateDesc>(call.arg(1));
        require(desc.ds.size == 0 && desc.hs.size == 0 && desc.gs.size == 0,
                "geometry and tessellation shaders");
        require(desc.streamOutput.entryCount == 0, "stream output");
        require(desc.rootSignature != 0, "root signatures embedded in shaders");
        const RootSignaturePtr rootSignature =
            com_.get<RootSignatureObject>(desc.rootSignature).rootSignature;

        GraphicsPipelineDesc out;
        std::vector<InputSemantic> semantics;
        convertInputLayout(desc.inputLayout, out.inputLayout, semantics);
        convertFixedFunction(desc, out);

        const auto translate = [&](const abi::ShaderBytecode& code, ShaderStage stage) {
            const ShaderContainer container(readBlob(code.data, code.size));
            return translator_->translate({container, stage, *rootSignature, semantics});
        };
        out.vs = translate(desc.vs, ShaderStage::Vertex);
        if (desc.ps.size != 0) {
            out.ps = translate(desc.ps, ShaderStage::Pixel);
        }

        auto object = std::make_unique<PipelineObject>();
        object->pipeline = device_->createGraphicsPipeline(out, rootSignature);
        return give(call, "ID3D12PipelineState", std::move(object), call.arg(2), call.arg(3));
    }

    void convertInputLayout(const abi::InputLayoutDesc& desc, std::vector<InputElement>& elements,
                            std::vector<InputSemantic>& semantics) const {
        constexpr uint32_t kMaxElements = 32;
        constexpr uint32_t kAppendAligned = 0xFFFFFFFF;
        if (desc.count > kMaxElements) {
            throw GpuError("more than 32 input elements");
        }
        std::map<uint32_t, uint32_t> slotEnd;
        for (uint32_t i = 0; i < desc.count; ++i) {
            const auto source = memory_.read<abi::InputElementDesc>(
                desc.elements + i * sizeof(abi::InputElementDesc));
            InputElement element;
            element.format = static_cast<Format>(source.format);
            element.inputSlot = source.inputSlot;
            const uint32_t size = bytesPerTexel(element.format);
            const uint32_t alignment = std::min(size, 4u);
            uint32_t& end = slotEnd[source.inputSlot];
            element.alignedByteOffset = source.alignedByteOffset == kAppendAligned
                                            ? (end + alignment - 1) & ~(alignment - 1)
                                            : source.alignedByteOffset;
            end = element.alignedByteOffset + size;
            if (source.inputSlotClass != 0) { // Per instance
                require(source.instanceStepRate != 0, "an instance step rate of zero");
                element.instanceStepRate = source.instanceStepRate;
            }
            elements.push_back(element);
            semantics.push_back({memory_.readCString(source.semanticName, 256),
                                 source.semanticIndex});
        }
    }

    static void convertFixedFunction(const abi::GraphicsPipelineStateDesc& desc,
                                     GraphicsPipelineDesc& out) {
        require(desc.sample.count == 1 && desc.sampleMask == 0xFFFFFFFF, "multisampling");
        require(desc.blend.alphaToCoverageEnable == 0, "alpha to coverage");
        for (size_t i = 0; i < out.blend.size(); ++i) {
            const size_t source = desc.blend.independentBlendEnable != 0 ? i : 0;
            out.blend[i] = convert(desc.blend.renderTargets[source]);
        }

        const abi::RasterizerDesc& raster = desc.rasterizer;
        require(raster.depthBias == 0 && raster.slopeScaledDepthBias == 0, "depth bias");
        require(raster.depthClipEnable != 0, "disabling depth clipping");
        require(raster.forcedSampleCount == 0 && raster.conservativeRaster == 0,
                "forced sample counts and conservative rasterization");
        out.fillMode =
            checkedEnum(raster.fillMode, FillMode::Wireframe, FillMode::Solid, "fill mode");
        out.cullMode = checkedEnum(raster.cullMode, CullMode::None, CullMode::Back, "cull mode");
        out.frontCounterClockwise = raster.frontCounterClockwise != 0;

        const abi::DepthStencilDesc& depth = desc.depthStencil;
        require(depth.stencilEnable == 0, "stencil tests");
        out.depthEnable = depth.depthEnable != 0;
        out.depthWrite = depth.depthWriteMask != 0;
        if (out.depthEnable) {
            out.depthFunc = checkedEnum(depth.depthFunc, ComparisonFunc::Never,
                                        ComparisonFunc::Always, "depth function");
        }

        require(desc.indexBufferStripCutValue == 0, "strip cut values");
        out.topologyType = checkedEnum(desc.primitiveTopologyType, TopologyType::Point,
                                       TopologyType::Triangle, "primitive topology type");
        if (desc.renderTargetCount > desc.rtvFormats.size()) {
            throw GpuError("more than 8 render targets");
        }
        for (uint32_t i = 0; i < desc.renderTargetCount; ++i) {
            out.rtvFormats.push_back(static_cast<Format>(desc.rtvFormats[i]));
        }
        out.dsvFormat = static_cast<Format>(desc.dsvFormat);
    }

    // --- ID3D12CommandQueue

    void defineCommandQueue() {
        defineChild("ID3D12CommandQueue", {kIidCommandQueue, kIidPageable},
                    {unimplemented("UpdateTileMappings"), unimplemented("CopyTileMappings"),
                     removing("ExecuteCommandLists", &D3D12::executeCommandLists),
                     unimplemented("SetMarker"), unimplemented("BeginEvent"),
                     unimplemented("EndEvent"), returning("Signal", &D3D12::queueSignal),
                     returning("Wait", &D3D12::queueWait),
                     unimplemented("GetTimestampFrequency"), unimplemented("GetClockCalibration"),
                     {"GetDesc", [this](HleCall& call) {
                          returnStruct(call, com_.self<QueueObject>(call).desc);
                      }}});
    }

    void executeCommandLists(HleCall& call) { // (count, lists)
        auto& queue = com_.self<QueueObject>(call);
        const uint32_t count = call.arg32(1);
        if (count > kMaxArray) {
            throw GpuError("bad command list count");
        }
        if (com_.get<DeviceObject>(com_.parentOf(call.arg(0))).removedReason != hresult::kOk) {
            return; // As Direct3D does once the device is removed.
        }
        std::vector<CommandList*> lists;
        for (uint32_t i = 0; i < count; ++i) {
            auto& object =
                com_.get<ListObject>(memory_.read<GuestAddr>(call.arg(2) + uint64_t{i} * 8));
            if (object.open || object.failed) {
                throw GpuError("command list executed without a successful Close");
            }
            if (object.type != queue.desc.type) {
                throw GpuError("command list executed on a queue of another type");
            }
            lists.push_back(&object.list);
        }
        queue.queue->execute(lists);
    }

    uint32_t queueSignal(HleCall& call) { // (fence, value)
        auto& queue = com_.self<QueueObject>(call);
        auto& fence = com_.get<FenceObject>(call.arg(1));
        queue.queue->signal(*fence.fence, call.arg(2));
        fence.signalRequested(call.arg(2));
        return hresult::kOk;
    }

    uint32_t queueWait(HleCall& call) { // (fence, value)
        com_.self<QueueObject>(call).queue->wait(*com_.get<FenceObject>(call.arg(1)).fence,
                                                 call.arg(2));
        return hresult::kOk;
    }

    // --- Fences, allocators, descriptor heaps, root signatures, pipeline states

    void defineSmallObjects() {
        defineChild("ID3D12Fence", {kIidFence, kIidPageable},
                    {{"GetCompletedValue",
                      [this](HleCall& call) {
                          call.setReturn(com_.self<FenceObject>(call).fence->completedValue());
                      }},
                     returning("SetEventOnCompletion", &D3D12::setEventOnCompletion),
                     returning("Signal", &D3D12::fenceSignal)});
        defineChild("ID3D12CommandAllocator", {kIidCommandAllocator, kIidPageable},
                    {returning("Reset", &D3D12::resetAllocator)});
        defineChild("ID3D12DescriptorHeap", {kIidDescriptorHeap, kIidPageable},
                    {{"GetDesc",
                      [this](HleCall& call) {
                          returnStruct(call, com_.self<HeapObject>(call).desc);
                      }},
                     {"GetCPUDescriptorHandleForHeapStart",
                      [this](HleCall& call) {
                          returnStruct(call, com_.self<HeapObject>(call).base);
                      }},
                     {"GetGPUDescriptorHandleForHeapStart", [this](HleCall& call) {
                          const auto& heap = com_.self<HeapObject>(call);
                          returnStruct(call, heap.heap->shaderVisible() ? heap.base : 0);
                      }}});
        defineChild("ID3D12RootSignature", {kIidRootSignature}, {});
        defineChild("ID3D12PipelineState", {kIidPipelineState, kIidPageable},
                    {unimplemented("GetCachedBlob")});
    }

    uint32_t setEventOnCompletion(HleCall& call) { // (value, event)
        constexpr uint64_t kGpuHangMs = 30'000;
        auto& fence = com_.self<FenceObject>(call);
        if (call.arg(2) != 0) {
            const FenceObject::Waiter waiter{call.arg(1),
                                             com_.process().events().find(call.arg(2))};
            if (!waiter.event) {
                throw GpuError("not an event handle");
            }
            if (waiter.value <= fence.highestSignal) {
                fence.setWhenCompleted(waiter);
            } else {
                fence.waiters.push_back(waiter); // Until something asks for that signal.
            }
            return hresult::kOk;
        }
        // Without an event the call blocks. There is one guest thread, so a value nobody has asked
        // for yet can never arrive.
        if (call.arg(1) > fence.highestSignal) {
            throw UnimplementedGpuFeature("waiting for a fence value that nothing will signal");
        }
        if (!fence.fence->wait(call.arg(1), kGpuHangMs)) {
            report(call, "SetEventOnCompletion", "the GPU did not finish within 30 seconds");
            return hresult::kFail;
        }
        return hresult::kOk;
    }

    uint32_t fenceSignal(HleCall& call) { // (value)
        auto& fence = com_.self<FenceObject>(call);
        fence.fence->signal(call.arg(1));
        fence.signalRequested(call.arg(1));
        return hresult::kOk;
    }

    uint32_t resetAllocator(HleCall& call) {
        // Recorded commands own their memory, so there is nothing to recycle.
        if (*com_.self<AllocatorObject>(call).inUse) {
            report(call, "Reset", "a command list is still recording into this allocator");
            return hresult::kFail;
        }
        return hresult::kOk;
    }

    // --- ID3D12GraphicsCommandList

    void defineCommandList() {
        defineChild(
            "ID3D12GraphicsCommandList", {kIidGraphicsCommandList, kIidCommandList},
            {
                {"GetType",
                 [this](HleCall& call) { call.setReturn(com_.self<ListObject>(call).type); }},
                returning("Close", &D3D12::close),
                returning("Reset", &D3D12::resetList),
                unimplemented("ClearState"),
                recording("DrawInstanced", &D3D12::drawInstanced),
                recording("DrawIndexedInstanced", &D3D12::drawIndexedInstanced),
                unimplemented("Dispatch"),
                recording("CopyBufferRegion", &D3D12::copyBufferRegion),
                recording("CopyTextureRegion", &D3D12::copyTextureRegion),
                recording("CopyResource", &D3D12::copyResource),
                unimplemented("CopyTiles"),
                unimplemented("ResolveSubresource"),
                recording("IASetPrimitiveTopology", &D3D12::iaSetPrimitiveTopology),
                recording("RSSetViewports", &D3D12::rsSetViewports),
                recording("RSSetScissorRects", &D3D12::rsSetScissorRects),
                unimplemented("OMSetBlendFactor"),
                unimplemented("OMSetStencilRef"),
                recording("SetPipelineState", &D3D12::setPipelineState),
                recording("ResourceBarrier", &D3D12::resourceBarrier),
                unimplemented("ExecuteBundle"),
                recording("SetDescriptorHeaps", &D3D12::setDescriptorHeaps),
                unimplemented("SetComputeRootSignature"),
                recording("SetGraphicsRootSignature", &D3D12::setGraphicsRootSignature),
                unimplemented("SetComputeRootDescriptorTable"),
                recording("SetGraphicsRootDescriptorTable",
                          &D3D12::setGraphicsRootDescriptorTable),
                unimplemented("SetComputeRoot32BitConstant"),
                recording("SetGraphicsRoot32BitConstant", &D3D12::setGraphicsRoot32BitConstant),
                unimplemented("SetComputeRoot32BitConstants"),
                recording("SetGraphicsRoot32BitConstants", &D3D12::setGraphicsRoot32BitConstants),
                unimplemented("SetComputeRootConstantBufferView"),
                recording("SetGraphicsRootConstantBufferView", &D3D12::setGraphicsRootBufferView),
                unimplemented("SetComputeRootShaderResourceView"),
                recording("SetGraphicsRootShaderResourceView", &D3D12::setGraphicsRootBufferView),
                unimplemented("SetComputeRootUnorderedAccessView"),
                unimplemented("SetGraphicsRootUnorderedAccessView"),
                recording("IASetIndexBuffer", &D3D12::iaSetIndexBuffer),
                recording("IASetVertexBuffers", &D3D12::iaSetVertexBuffers),
                unimplemented("SOSetTargets"),
                recording("OMSetRenderTargets", &D3D12::omSetRenderTargets),
                recording("ClearDepthStencilView", &D3D12::clearDepthStencilView),
                recording("ClearRenderTargetView", &D3D12::clearRenderTargetView),
                unimplemented("ClearUnorderedAccessViewUint"),
                unimplemented("ClearUnorderedAccessViewFloat"),
                unimplemented("DiscardResource"),
                unimplemented("BeginQuery"),
                unimplemented("EndQuery"),
                unimplemented("ResolveQueryData"),
                unimplemented("SetPredication"),
                unimplemented("SetMarker"),
                unimplemented("BeginEvent"),
                unimplemented("EndEvent"),
                unimplemented("ExecuteIndirect"),
            });
    }

    uint32_t close(HleCall& call) {
        auto& object = com_.self<ListObject>(call);
        if (!object.open) {
            report(call, "Close", "the command list is already closed");
            return hresult::kFail;
        }
        object.list.close();
        object.open = false;
        *object.allocatorInUse = false;
        return object.failed ? hresult::kFail : hresult::kOk;
    }

    uint32_t resetList(HleCall& call) { // (allocator, initialPipeline)
        auto& object = com_.self<ListObject>(call);
        if (object.open) {
            report(call, "Reset", "the command list is still open");
            return hresult::kFail;
        }
        beginRecording(object, call.arg(1), call.arg(2));
        return hresult::kOk;
    }

    // (vertexCount, instanceCount, firstVertex, firstInstance)
    void drawInstanced(HleCall& call, ListObject& object) {
        object.list.drawInstanced(call.arg32(1), call.arg32(2), call.arg32(3), call.arg32(4));
    }

    // (indexCount, instanceCount, firstIndex, baseVertex, firstInstance)
    void drawIndexedInstanced(HleCall& call, ListObject& object) {
        object.list.drawIndexedInstanced(call.arg32(1), call.arg32(2), call.arg32(3),
                                         static_cast<int32_t>(call.arg32(4)), call.arg32(5));
    }

    // (dest, destOffset, source, sourceOffset, size)
    void copyBufferRegion(HleCall& call, ListObject& object) {
        object.list.copyBufferRegion(resourceAt(call.arg(1)), call.arg(2),
                                     resourceAt(call.arg(3)), call.arg(4), call.arg(5));
    }

    void copyResource(HleCall& call, ListObject& object) { // (dest, source)
        const ResourcePtr dest = resourceAt(call.arg(1));
        const ResourcePtr source = resourceAt(call.arg(2));
        if (!dest || !source || dest->desc().width != source->desc().width) {
            throw GpuError("CopyResource needs two resources of the same size");
        }
        require(!dest->isTexture() && !source->isTexture(), "copies between textures");
        object.list.copyBufferRegion(dest, 0, source, 0, dest->desc().width);
    }

    // (dest, x, y, z, source, sourceBox)
    void copyTextureRegion(HleCall& call, ListObject& object) {
        constexpr uint32_t kSubresourceIndex = 0;
        constexpr uint32_t kPlacedFootprint = 1;
        const auto dest = memory_.read<abi::TextureCopyLocation>(call.arg(1));
        const auto source = memory_.read<abi::TextureCopyLocation>(call.arg(5));
        require(dest.type != source.type, "copies between textures");
        if (dest.type > kPlacedFootprint || source.type > kPlacedFootprint) {
            throw GpuError("bad texture copy type");
        }
        const bool toTexture = dest.type == kSubresourceIndex;
        const auto& textureSide = toTexture ? dest : source;
        const auto& bufferSide = toTexture ? source : dest;
        const ResourcePtr texture = resourceAt(textureSide.resource);
        const ResourcePtr buffer = resourceAt(bufferSide.resource);
        if (!texture || !texture->isTexture()) {
            throw GpuError("texture copy on something that is not a texture");
        }
        const uint32_t mip = textureSide.subresource;
        const ResourceDesc& desc = texture->desc();
        if (mip >= desc.mipLevels) {
            throw GpuError("copy of a subresource the texture does not have");
        }
        const abi::SubresourceFootprint& print = bufferSide.placed.footprint;
        const uint64_t width = std::max<uint64_t>(desc.width >> mip, 1);
        const uint32_t height = std::max(desc.height >> mip, 1u);
        require(call.arg32(2) == 0 && call.arg32(3) == 0 && call.arg32(4) == 0 &&
                    print.width == width && print.height == height && print.depth == 1 &&
                    (call.arg(6) == 0 || isWhole(call.arg(6), static_cast<uint32_t>(width),
                                                 height)),
                "copying part of a mip level");
        if (!viewCompatible(desc.format, static_cast<Format>(print.format))) {
            throw GpuError("the footprint's format does not match the texture");
        }
        const TextureFootprint footprint{bufferSide.placed.offset, print.rowPitch};
        if (toTexture) {
            object.list.copyBufferToTexture(texture, mip, buffer, footprint);
        } else {
            object.list.copyTextureToBuffer(buffer, footprint, texture, mip);
        }
    }
    bool isWhole(GuestAddr box, uint32_t width, uint32_t height) const {
        using Box = std::array<uint32_t, 6>; // Left, top, front, right, bottom, back
        return memory_.read<Box>(box) == Box{0, 0, 0, width, height, 1};
    }

    void iaSetPrimitiveTopology(HleCall& call, ListObject& object) {
        object.list.iaSetPrimitiveTopology(checkedEnum(call.arg32(1), PrimitiveTopology::Undefined,
                                                       PrimitiveTopology::TriangleStrip,
                                                       "primitive topology"));
    }

    void rsSetViewports(HleCall& call, ListObject& object) { // (count, viewports)
        static_assert(sizeof(Viewport) == 24);
        require(call.arg32(1) == 1, "a number of viewports other than one");
        object.list.rsSetViewport(memory_.read<Viewport>(call.arg(2)));
    }

    void rsSetScissorRects(HleCall& call, ListObject& object) { // (count, rects)
        static_assert(sizeof(Rect) == 16);
        require(call.arg32(1) == 1, "a number of scissor rectangles other than one");
        object.list.rsSetScissorRect(memory_.read<Rect>(call.arg(2)));
    }

    void setPipelineState(HleCall& call, ListObject& object) {
        object.list.setPipelineState(com_.get<PipelineObject>(call.arg(1)).pipeline);
    }

    void resourceBarrier(HleCall& call, ListObject& object) { // (count, barriers)
        constexpr uint32_t kTransition = 0;
        constexpr uint32_t kBeginOnly = 1;
        const uint32_t count = call.arg32(1);
        if (count > kMaxArray) {
            throw GpuError("bad barrier count");
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto barrier = memory_.read<abi::ResourceBarrier>(
                call.arg(2) + i * sizeof(abi::ResourceBarrier));
            require(barrier.type == kTransition, "aliasing and unordered access barriers");
            if (barrier.flags == kBeginOnly) {
                continue; // The matching END_ONLY barrier does the whole transition.
            }
            const ResourcePtr resource = resourceAt(barrier.resource);
            require(barrier.subresource == kAllSubresources ||
                        (barrier.subresource == 0 && resource &&
                         resource->desc().mipLevels == 1),
                    "barriers on single subresources");
            object.list.resourceBarrier(resource, static_cast<ResourceState>(barrier.stateBefore),
                                        static_cast<ResourceState>(barrier.stateAfter));
        }
    }

    void setDescriptorHeaps(HleCall& call, ListObject& object) { // (count, heaps)
        const uint32_t count = call.arg32(1);
        if (count > 2) {
            throw GpuError("at most one heap of each shader-visible type can be set");
        }
        std::vector<ListObject::BoundHeap> heaps;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& heap =
                com_.get<HeapObject>(memory_.read<GuestAddr>(call.arg(2) + uint64_t{i} * 8));
            if (!heap.heap->shaderVisible()) {
                throw GpuError("the descriptor heap is not shader visible");
            }
            heaps.push_back({heap.base, heap.heap});
        }
        object.heaps = std::move(heaps);
    }

    void setGraphicsRootSignature(HleCall& call, ListObject& object) {
        object.list.setGraphicsRootSignature(
            call.arg(1) != 0 ? com_.get<RootSignatureObject>(call.arg(1)).rootSignature : nullptr);
    }

    void setGraphicsRootDescriptorTable(HleCall& call, ListObject& object) { // (parameter, handle)
        const GuestAddr handle = call.arg(2);
        for (const ListObject::BoundHeap& bound : object.heaps) {
            const uint64_t offset = handle - bound.base;
            if (handle >= bound.base && offset % kDescriptorSize == 0 &&
                offset / kDescriptorSize < bound.heap->count()) {
                object.list.setGraphicsRootDescriptorTable(
                    call.arg32(1), bound.heap, static_cast<uint32_t>(offset / kDescriptorSize));
                return;
            }
        }
        throw GpuError("the descriptor table is not in a heap set with SetDescriptorHeaps");
    }

    // (parameter, value, destOffset)
    void setGraphicsRoot32BitConstant(HleCall& call, ListObject& object) {
        const uint32_t value = call.arg32(2);
        object.list.setGraphicsRoot32BitConstants(call.arg32(1), {&value, 1}, call.arg32(3));
    }

    // (parameter, count, values, destOffset)
    void setGraphicsRoot32BitConstants(HleCall& call, ListObject& object) {
        const uint32_t count = call.arg32(2);
        if (count > kMaxRootConstants) {
            throw GpuError("too many root constants");
        }
        std::array<uint32_t, kMaxRootConstants> values;
        memory_.readBytes(call.arg(3), values.data(), count * sizeof(uint32_t));
        object.list.setGraphicsRoot32BitConstants(call.arg32(1), std::span(values).first(count),
                                                  call.arg32(4));
    }

    void setGraphicsRootBufferView(HleCall& call, ListObject& object) { // (parameter, address)
        object.list.setGraphicsRootBufferView(call.arg32(1), call.arg(2));
    }

    void iaSetIndexBuffer(HleCall& call, ListObject& object) {
        static_assert(sizeof(IndexBufferView) == 16);
        require(call.arg(1) != 0, "unbinding the index buffer");
        object.list.iaSetIndexBuffer(memory_.read<IndexBufferView>(call.arg(1)));
    }

    void iaSetVertexBuffers(HleCall& call, ListObject& object) { // (firstSlot, count, views)
        static_assert(sizeof(VertexBufferView) == 16);
        const uint32_t first = call.arg32(1);
        const uint32_t count = call.arg32(2);
        constexpr uint32_t kMaxSlots = 32;
        if (first > kMaxSlots || count > kMaxSlots - first) {
            throw GpuError("vertex buffer slot out of range");
        }
        for (uint32_t i = 0; i < count; ++i) {
            const GuestAddr views = call.arg(3);
            object.list.iaSetVertexBuffer(
                first + i, views != 0 ? memory_.read<VertexBufferView>(
                                            views + i * sizeof(VertexBufferView))
                                      : VertexBufferView{});
        }
    }

    // (count, handles, handlesAreOneRange, depthHandle)
    void omSetRenderTargets(HleCall& call, ListObject& object) {
        const uint32_t count = call.arg32(1);
        if (count > kMaxRenderTargets) {
            throw GpuError("more than 8 render targets");
        }
        const bool range = call.arg32(3) != 0;
        std::array<DescriptorRef, kMaxRenderTargets> rtvs;
        for (uint32_t i = 0; i < count; ++i) {
            const GuestAddr handle =
                range ? memory_.read<GuestAddr>(call.arg(2)) + uint64_t{i} * kDescriptorSize
                      : memory_.read<GuestAddr>(call.arg(2) + uint64_t{i} * 8);
            rtvs[i] = resolve(handle, DescriptorHeapType::Rtv);
        }
        std::optional<DescriptorRef> dsv;
        if (call.arg(4) != 0) {
            dsv = resolve(memory_.read<GuestAddr>(call.arg(4)), DescriptorHeapType::Dsv);
        }
        object.list.omSetRenderTargets(std::span(rtvs).first(count), dsv ? &*dsv : nullptr);
    }

    // (handle, flags, depth, stencil, rectCount, rects)
    void clearDepthStencilView(HleCall& call, ListObject& object) {
        constexpr uint32_t kDepth = 1;
        const DescriptorRef target = resolve(call.arg(1), DescriptorHeapType::Dsv);
        require(call.arg32(5) == 0, "clearing rectangles");
        if ((call.arg32(2) & kDepth) != 0) { // No supported format has a stencil plane to clear.
            object.list.clearDepthStencilView(*target.heap, target.index, call.argFloat(3));
        }
    }

    // (handle, color, rectCount, rects)
    void clearRenderTargetView(HleCall& call, ListObject& object) {
        const DescriptorRef target = resolve(call.arg(1), DescriptorHeapType::Rtv);
        require(call.arg32(3) == 0, "clearing rectangles");
        object.list.clearRenderTargetView(*target.heap, target.index,
                                          memory_.read<std::array<float, 4>>(call.arg(2)));
    }

    os::ComRuntime com_;
    GuestMemory& memory_;
    std::shared_ptr<Device> device_;
    std::shared_ptr<IShaderTranslator> translator_;
    std::function<bool(GuestAddr)> isAdapter_;
    std::map<GuestAddr, HeapObject*> descriptorHeaps_;    // By first handle
    std::map<uint64_t, std::weak_ptr<Resource>> buffers_; // By GPU address
};

} // namespace

std::shared_ptr<D3D12Interop> registerD3D12(os::GuestProcess& process,
                                            std::shared_ptr<Device> device,
                                            std::shared_ptr<IShaderTranslator> translator) {
    // Owned by the dispatch table through this closure, and so destroyed with the process.
    const auto d3d12 =
        std::make_shared<D3D12>(process, std::move(device), std::move(translator));
    process.hle().add("d3d12.dll", "D3D12CreateDevice",
                      [d3d12](HleCall& call) { d3d12->createDevice(call); });
    // The debug layer is an optional Windows feature. This is the answer where it is missing.
    process.hle().add("d3d12.dll", "D3D12GetDebugInterface", [](HleCall& call) {
        if (call.arg(1) != 0) {
            call.memory().write<GuestAddr>(call.arg(1), 0);
        }
        call.setReturn(kDxgiSdkComponentMissing);
    });
    return d3d12;
}

} // namespace macx::gpu
