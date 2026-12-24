// ID3D12GraphicsCommandList, recorded directly as Metal-shaped passes.
//
// Direct3D 12 issues clears, draws and copies as a flat stream. Metal needs draws grouped into
// render encoders whose attachments, and whether each is cleared, are fixed up front. Recording does
// that regrouping: a clear is held back and becomes the load action of the next pass that uses the
// target, or a pass of its own if nothing draws to it. Like Direct3D, recording reads RTV and DSV
// descriptors immediately, and shader-visible descriptors only at execution.
#pragma once

#include "gpu_dx12_metal/device.hpp"

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace macx::gpu {

struct ColorAttachment {
    ResourcePtr resource;
    Format format = Format::Unknown;
    uint32_t mip = 0;
    std::optional<std::array<float, 4>> clear; // Empty: keep the existing contents.
};
struct DepthAttachment {
    ResourcePtr resource;
    std::optional<float> clear;
};

struct RootConstants {
    std::vector<uint32_t> values;
};
struct RootBuffer {
    uint64_t gpuAddress = 0;
};
struct RootTable {
    DescriptorHeapPtr heap;
    uint32_t firstDescriptor = 0;
    uint32_t count = 0;
};
using RootArgument = std::variant<std::monostate, RootConstants, RootBuffer, RootTable>;

struct DrawCall {
    PipelineStatePtr pipeline;
    Viewport viewport;
    Rect scissor;
    PrimitiveTopology topology = PrimitiveTopology::Undefined;
    std::array<VertexBufferView, kMaxVertexBuffers> vertexBuffers{};
    std::optional<IndexBufferView> indexBuffer; // Set for indexed draws.
    std::vector<RootArgument> rootArguments;
    uint32_t elementCount = 0; // Vertices or indices
    uint32_t instanceCount = 0;
    uint32_t firstElement = 0;
    int32_t baseVertex = 0;
    uint32_t firstInstance = 0;
};

struct RenderPass {
    std::vector<ColorAttachment> colors;
    std::optional<DepthAttachment> depth;
    std::vector<DrawCall> draws;
};
struct BufferCopy {
    ResourcePtr dest;
    uint64_t destOffset = 0;
    ResourcePtr source;
    uint64_t sourceOffset = 0;
    uint64_t size = 0;
};
// D3D12_PLACED_SUBRESOURCE_FOOTPRINT: one mip level laid out in a buffer.
struct TextureFootprint {
    uint64_t offset = 0;  // Multiple of 512
    uint32_t rowPitch = 0; // Multiple of 256
};
struct TextureCopy {
    ResourcePtr texture;
    uint32_t mip = 0;
    ResourcePtr buffer;
    TextureFootprint footprint;
    bool toTexture = true;
};
struct CopyPass {
    std::vector<std::variant<BufferCopy, TextureCopy>> copies;
};
struct ResourceBarrier { // A transition. Metal's hazard tracking does the synchronization.
    ResourcePtr resource;
    ResourceState before = ResourceState::Common;
    ResourceState after = ResourceState::Common;
};

using Pass = std::variant<RenderPass, CopyPass, ResourceBarrier>;

struct DescriptorRef {
    const DescriptorHeap* heap = nullptr;
    uint32_t index = 0;
};

class CommandList {
public:
    CommandList() = default; // Created open, like ID3D12GraphicsCommandList.

    // Starts recording anew. Work already submitted is unaffected.
    void reset();
    void close();
    // The recorded passes. Throws GpuError unless the list is closed.
    std::shared_ptr<const std::vector<Pass>> passes() const;

    void setPipelineState(PipelineStatePtr pipeline);
    void setGraphicsRootSignature(RootSignaturePtr rootSignature);
    void setGraphicsRoot32BitConstants(uint32_t parameter, std::span<const uint32_t> values,
                                       uint32_t destOffset = 0);
    void setGraphicsRootBufferView(uint32_t parameter, uint64_t gpuAddress); // CBV or SRV
    void setGraphicsRootDescriptorTable(uint32_t parameter, DescriptorHeapPtr heap,
                                        uint32_t firstDescriptor);

    void iaSetPrimitiveTopology(PrimitiveTopology topology);
    void iaSetVertexBuffer(uint32_t slot, const VertexBufferView& view);
    void iaSetIndexBuffer(const IndexBufferView& view);
    void rsSetViewport(const Viewport& viewport);
    void rsSetScissorRect(const Rect& rect);

    // Descriptors come from consecutive entries of `rtvHeap`. `dsvHeap` may be null.
    void omSetRenderTargets(const DescriptorHeap* rtvHeap, uint32_t firstRtv, uint32_t rtvCount,
                            const DescriptorHeap* dsvHeap = nullptr, uint32_t dsv = 0);
    // The same with descriptors from anywhere. A null `dsv` means none.
    void omSetRenderTargets(std::span<const DescriptorRef> rtvs, const DescriptorRef* dsv);
    void clearRenderTargetView(const DescriptorHeap& heap, uint32_t rtv,
                               const std::array<float, 4>& color);
    void clearDepthStencilView(const DescriptorHeap& heap, uint32_t dsv, float depth);

    void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                       uint32_t firstInstance);
    void drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                              int32_t baseVertex, uint32_t firstInstance);

    void copyBufferRegion(ResourcePtr dest, uint64_t destOffset, ResourcePtr source,
                          uint64_t sourceOffset, uint64_t size);
    // CopyTextureRegion between one whole mip level and a buffer footprint.
    void copyBufferToTexture(ResourcePtr dest, uint32_t mip, ResourcePtr source,
                             const TextureFootprint& footprint);
    void copyTextureToBuffer(ResourcePtr dest, const TextureFootprint& footprint,
                             ResourcePtr source, uint32_t mip);

    void resourceBarrier(ResourcePtr resource, ResourceState before, ResourceState after);

private:
    void requireRecording() const;
    RootArgument& rootArgument(uint32_t parameter, RootParameter::Type type);
    void draw(DrawCall call);
    void validateDraw() const;
    void copyTexture(TextureCopy copy);
    CopyPass& openCopyPass();
    void endPass() { passOpen_ = false; }
    void flushClears();

    bool recording_ = true;
    std::shared_ptr<std::vector<Pass>> passes_ = std::make_shared<std::vector<Pass>>();
    bool passOpen_ = false; // The last pass can still take draws, or copies.

    std::vector<ColorAttachment> renderTargets_;
    std::optional<DepthAttachment> depthTarget_;
    std::vector<ColorAttachment> pendingColorClears_;
    std::vector<DepthAttachment> pendingDepthClears_;

    RootSignaturePtr rootSignature_;
    bool viewportSet_ = false;
    bool scissorSet_ = false;
    DrawCall state_; // The bindings the next draw captures.
    std::optional<IndexBufferView> indexBuffer_;
};

} // namespace macx::gpu
