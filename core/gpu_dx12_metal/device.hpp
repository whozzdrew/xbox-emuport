// Direct3D 12 device objects, independent of the host graphics API.
#pragma once

#include "gpu_dx12_metal/d3d12_types.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>

namespace macx::gpu {

class CommandList;

class Resource { // ID3D12Resource, always a committed resource.
public:
    Resource(HeapType heap, const ResourceDesc& desc, ResourceState state)
        : heap_(heap), desc_(desc), state_(state) {}
    virtual ~Resource() = default;
    Resource(const Resource&) = delete;
    Resource& operator=(const Resource&) = delete;

    const ResourceDesc& desc() const { return desc_; }
    HeapType heap() const { return heap_; }
    bool isTexture() const { return desc_.dimension != ResourceDimension::Buffer; }

    // GetGPUVirtualAddress: 0 for textures.
    virtual uint64_t gpuAddress() const = 0;
    // The CPU address of an upload or readback buffer, valid for the resource's lifetime. This is
    // the memory the GPU uses, not a staging copy. Throws GpuError for default-heap resources.
    // At least mappedSize() bytes are accessible.
    virtual void* map() = 0;
    // The width rounded up to whole 4 KiB pages, so that guest page tables can expose the buffer
    // without exposing anything next to it.
    uint64_t mappedSize() const { return (desc_.width + 4095) & ~uint64_t{4095}; }

    // The state after the last executed barrier. Maintained by CommandQueue::execute.
    ResourceState state() const { return state_; }
    void setState(ResourceState state) { state_ = state; }

private:
    HeapType heap_;
    ResourceDesc desc_;
    ResourceState state_;
};
using ResourcePtr = std::shared_ptr<Resource>;

// Finds the buffer containing a GPU virtual address. Thread-safe.
class GpuAddressMap {
public:
    struct Location {
        Resource* resource = nullptr;
        uint64_t offset = 0;
    };
    void add(Resource& buffer);
    void remove(const Resource& buffer);
    // Throws GpuError unless [address, address + size) lies in one live buffer.
    Location resolve(uint64_t address, uint64_t size) const;

private:
    mutable std::mutex mutex_;
    std::map<uint64_t, Resource*> buffers_;
};

// What a shader sees for each descriptor in a table: a tier 2 argument buffer element.
struct DescriptorEntry {
    uint64_t gpuAddress = 0; // Buffer address, or sampler resource ID.
    uint64_t textureId = 0;  // Texture resource ID.
    uint64_t metadata = 0;   // Buffer size in bytes.
};
static_assert(sizeof(DescriptorEntry) == 24);

struct Descriptor {
    enum class Kind : uint8_t { Empty, Rtv, Dsv, TextureSrv, BufferSrv, Cbv, Sampler };
    Kind kind = Kind::Empty;
    ResourcePtr resource;
    Format format = Format::Unknown;
    uint32_t mip = 0;
    uint64_t offset = 0; // Buffer views
    uint64_t size = 0;
    SamplerDesc sampler;
};

// ID3D12DescriptorHeap. The view-creation methods stand for the ID3D12Device::Create*View calls that
// target this heap.
class DescriptorHeap {
public:
    DescriptorHeap(DescriptorHeapType type, uint32_t count, bool shaderVisible);
    virtual ~DescriptorHeap() = default;
    DescriptorHeap(const DescriptorHeap&) = delete;
    DescriptorHeap& operator=(const DescriptorHeap&) = delete;

    DescriptorHeapType type() const { return type_; }
    uint32_t count() const { return static_cast<uint32_t>(descriptors_.size()); }
    bool shaderVisible() const { return shaderVisible_; }
    const Descriptor& at(uint32_t index) const;

    // `format` Unknown means the resource's own format.
    void createRenderTargetView(uint32_t index, ResourcePtr resource,
                                Format format = Format::Unknown, uint32_t mip = 0);
    void createDepthStencilView(uint32_t index, ResourcePtr resource);
    void createTextureView(uint32_t index, ResourcePtr resource, Format format = Format::Unknown);
    void createBufferView(uint32_t index, ResourcePtr resource, uint64_t offset, uint64_t size);
    void createConstantBufferView(uint32_t index, ResourcePtr resource, uint64_t offset,
                                  uint64_t size);
    void createSampler(uint32_t index, const SamplerDesc& desc);
    void copyDescriptor(uint32_t index, const DescriptorHeap& source, uint32_t sourceIndex);

protected:
    // Called after descriptor `index` changes, to update what shaders see.
    virtual void updated(uint32_t index, const Descriptor& descriptor) = 0;

private:
    void set(uint32_t index, DescriptorHeapType required, Descriptor descriptor);

    DescriptorHeapType type_;
    bool shaderVisible_;
    std::vector<Descriptor> descriptors_;
};
using DescriptorHeapPtr = std::shared_ptr<DescriptorHeap>;

class RootSignature {
public:
    explicit RootSignature(RootSignatureDesc parameters);
    const RootSignatureDesc& parameters() const { return parameters_; }

private:
    RootSignatureDesc parameters_;
};
using RootSignaturePtr = std::shared_ptr<const RootSignature>;

class PipelineState {
public:
    PipelineState(GraphicsPipelineDesc desc, RootSignaturePtr rootSignature)
        : desc_(std::move(desc)), rootSignature_(std::move(rootSignature)) {}
    virtual ~PipelineState() = default;
    const GraphicsPipelineDesc& desc() const { return desc_; }
    const RootSignaturePtr& rootSignature() const { return rootSignature_; }

private:
    GraphicsPipelineDesc desc_;
    RootSignaturePtr rootSignature_;
};
using PipelineStatePtr = std::shared_ptr<PipelineState>;

class Fence {
public:
    virtual ~Fence() = default;
    virtual uint64_t completedValue() const = 0;
    // Returns false on timeout.
    virtual bool wait(uint64_t value, uint64_t timeoutMs) = 0;
    virtual void signal(uint64_t value) = 0; // From the CPU.
    // Calls `callback` once, on any thread and possibly before this returns, when the fence has
    // reached `value`.
    virtual void onCompletion(uint64_t value, std::function<void()> callback) = 0;
};

class CommandQueue {
public:
    virtual ~CommandQueue() = default;
    // Every list must be closed. Lists may be reset as soon as this returns.
    virtual void execute(std::span<CommandList* const> lists) = 0;
    void execute(CommandList& list) {
        CommandList* const lists[] = {&list};
        execute(lists);
    }
    virtual void signal(Fence& fence, uint64_t value) = 0;
    // Holds back work submitted later until the fence reaches `value`.
    virtual void wait(Fence& fence, uint64_t value) = 0;
};

struct SwapChainDesc {
    Format format = Format::R8G8B8A8_Unorm;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bufferCount = 2;
    // The size of the window it fills, which decides the aspect ratio on screen. 0 means the size
    // of the buffers.
    uint32_t windowWidth = 0;
    uint32_t windowHeight = 0;
};

class SwapChain {
public:
    virtual ~SwapChain() = default;
    virtual uint32_t bufferCount() const = 0;
    virtual uint32_t currentBackBufferIndex() const = 0;
    virtual const ResourcePtr& backBuffer(uint32_t index) const = 0;
    // Shows the current back buffer, scaled to fit, and advances to the next. Blocks while the
    // display has no free drawable, which paces the caller to vsync. Returns false if the frame was
    // dropped because none became free (for instance, the window is hidden). With `visible` false
    // it only advances, and returns false.
    virtual bool present(bool visible) = 0;
};

struct AdapterInfo {
    uint64_t id = 0;     // Stays the same while the host is up.
    uint64_t memory = 0; // Bytes of unified memory that the GPU can use well.
};

class Device {
public:
    virtual ~Device() = default;
    virtual std::string name() const = 0;
    virtual AdapterInfo adapter() const = 0;

    virtual ResourcePtr createResource(HeapType heap, const ResourceDesc& desc,
                                       ResourceState initialState) = 0;
    virtual DescriptorHeapPtr createDescriptorHeap(DescriptorHeapType type, uint32_t count,
                                                   bool shaderVisible) = 0;
    virtual PipelineStatePtr createGraphicsPipeline(const GraphicsPipelineDesc& desc,
                                                    RootSignaturePtr rootSignature) = 0;
    virtual std::unique_ptr<Fence> createFence(uint64_t initialValue) = 0;
    virtual std::unique_ptr<CommandQueue> createCommandQueue() = 0;
    // `layer` is a CAMetalLayer*, such as an MTKView's layer. It must outlive the swap chain.
    virtual std::unique_ptr<SwapChain> createSwapChain(CommandQueue& queue, void* layer,
                                                       const SwapChainDesc& desc) = 0;

    // Whether shader-visible descriptor heaps can be created.
    virtual bool supportsDescriptorTables() const = 0;

    // The host device object (id<MTLDevice>), for configuring views.
    virtual void* nativeDevice() const = 0;
    // Logs every executed pass to the GPU log channel.
    virtual void setCommandLogging(bool enabled) = 0;
};

// Checks shared by backends. Throw GpuError or UnimplementedGpuFeature.
void validateResourceDesc(HeapType heap, const ResourceDesc& desc);
void validatePipelineDesc(const GraphicsPipelineDesc& desc);

// The default Metal device. Throws GpuError if there is none. Descriptor
// tables need tier 2 argument buffers, which every Apple Silicon Mac has.
std::unique_ptr<Device> createMetalDevice();

// A CAMetalLayer that belongs to no window, for running without one. Frames are really rendered to
// its drawables, but nobody sees them.
std::shared_ptr<void> createOffscreenLayer(uint32_t width, uint32_t height);

} // namespace macx::gpu
