#include "gpu_dx12_metal/command_list.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <utility>

namespace macx::gpu {
namespace {

bool sameTarget(const ColorAttachment& a, const ColorAttachment& b) {
    return a.resource == b.resource && a.mip == b.mip;
}

uint32_t mipSize(uint64_t size, uint32_t mip) {
    return std::max(static_cast<uint32_t>(size >> mip), 1u);
}

void checkBufferRange(const ResourcePtr& resource, uint64_t offset, uint64_t size) {
    if (!resource || resource->isTexture()) {
        throw GpuError("buffer copy on something that is not a buffer");
    }
    if (offset > resource->desc().width || size > resource->desc().width - offset) {
        throw GpuError("copy outside its buffer");
    }
}

ColorAttachment colorAttachment(const DescriptorHeap& heap, uint32_t index) {
    const Descriptor& view = heap.at(index);
    if (view.kind != Descriptor::Kind::Rtv) {
        throw GpuError(strf("descriptor %u is not a render target view", index));
    }
    return {view.resource, view.format, view.mip, std::nullopt};
}

DepthAttachment depthAttachment(const DescriptorHeap& heap, uint32_t index) {
    const Descriptor& view = heap.at(index);
    if (view.kind != Descriptor::Kind::Dsv) {
        throw GpuError(strf("descriptor %u is not a depth stencil view", index));
    }
    return {view.resource, std::nullopt};
}

TopologyType typeOf(PrimitiveTopology topology) {
    switch (topology) {
    case PrimitiveTopology::PointList: return TopologyType::Point;
    case PrimitiveTopology::LineList:
    case PrimitiveTopology::LineStrip: return TopologyType::Line;
    default: return TopologyType::Triangle;
    }
}

} // namespace

void CommandList::reset() {
    *this = CommandList();
}

void CommandList::requireRecording() const {
    if (!recording_) {
        throw GpuError("command recorded on a closed command list");
    }
}

void CommandList::close() {
    requireRecording();
    flushClears();
    endPass();
    recording_ = false;
}

std::shared_ptr<const std::vector<Pass>> CommandList::passes() const {
    if (recording_) {
        throw GpuError("command list executed before it was closed");
    }
    return passes_;
}

// --- Bindings -------------------------------------------------------------------------------------

void CommandList::setPipelineState(PipelineStatePtr pipeline) {
    requireRecording();
    state_.pipeline = std::move(pipeline);
}

void CommandList::setGraphicsRootSignature(RootSignaturePtr rootSignature) {
    requireRecording();
    if (rootSignature == rootSignature_) {
        return; // Direct3D keeps the arguments when the same signature is set again.
    }
    rootSignature_ = std::move(rootSignature);
    state_.rootArguments.assign(rootSignature_ ? rootSignature_->parameters().size() : 0, {});
}

RootArgument& CommandList::rootArgument(uint32_t parameter, RootParameter::Type type) {
    requireRecording();
    if (!rootSignature_) {
        throw GpuError("root argument set before a root signature");
    }
    if (parameter >= rootSignature_->parameters().size()) {
        throw GpuError(strf("root parameter %u does not exist", parameter));
    }
    const RootParameter::Type expected = rootSignature_->parameters()[parameter].type;
    const bool bufferView = type == RootParameter::Type::Cbv &&
                            expected == RootParameter::Type::Srv;
    if (expected != type && !bufferView) {
        throw GpuError(strf("root parameter %u has a different type", parameter));
    }
    return state_.rootArguments[parameter];
}

void CommandList::setGraphicsRoot32BitConstants(uint32_t parameter,
                                                std::span<const uint32_t> values,
                                                uint32_t destOffset) {
    RootArgument& argument = rootArgument(parameter, RootParameter::Type::Constants);
    const uint32_t count = rootSignature_->parameters()[parameter].count;
    if (destOffset > count || values.size() > count - destOffset) {
        throw GpuError("too many root constants");
    }
    if (!std::holds_alternative<RootConstants>(argument)) {
        argument = RootConstants{std::vector<uint32_t>(count)};
    }
    std::copy(values.begin(), values.end(),
              std::get<RootConstants>(argument).values.begin() + destOffset);
}

void CommandList::setGraphicsRootBufferView(uint32_t parameter, uint64_t gpuAddress) {
    rootArgument(parameter, RootParameter::Type::Cbv) = RootBuffer{gpuAddress};
}

void CommandList::setGraphicsRootDescriptorTable(uint32_t parameter, DescriptorHeapPtr heap,
                                                 uint32_t firstDescriptor) {
    RootArgument& argument = rootArgument(parameter, RootParameter::Type::DescriptorTable);
    const RootParameter& expected = rootSignature_->parameters()[parameter];
    if (!heap || !heap->shaderVisible() || heap->type() != expected.heapType) {
        throw GpuError("descriptor table needs a shader-visible heap of the declared type");
    }
    if (firstDescriptor > heap->count() || expected.count > heap->count() - firstDescriptor) {
        throw GpuError("descriptor table runs past the end of its heap");
    }
    argument = RootTable{std::move(heap), firstDescriptor, expected.count};
}

void CommandList::iaSetPrimitiveTopology(PrimitiveTopology topology) {
    requireRecording();
    state_.topology = topology;
}

void CommandList::iaSetVertexBuffer(uint32_t slot, const VertexBufferView& view) {
    requireRecording();
    if (slot >= kMaxVertexBuffers) {
        throw UnimplementedGpuFeature("vertex buffer slots above 14");
    }
    state_.vertexBuffers[slot] = view;
}

void CommandList::iaSetIndexBuffer(const IndexBufferView& view) {
    requireRecording();
    if (view.format != Format::R16_Uint && view.format != Format::R32_Uint) {
        throw GpuError("index buffers must be R16_UINT or R32_UINT");
    }
    indexBuffer_ = view;
}

void CommandList::rsSetViewport(const Viewport& viewport) {
    requireRecording();
    state_.viewport = viewport;
    viewportSet_ = true;
}

void CommandList::rsSetScissorRect(const Rect& rect) {
    requireRecording();
    state_.scissor = rect;
    scissorSet_ = true;
}

// --- Render targets and clears --------------------------------------------------------------------

void CommandList::omSetRenderTargets(const DescriptorHeap* rtvHeap, uint32_t firstRtv,
                                     uint32_t rtvCount, const DescriptorHeap* dsvHeap,
                                     uint32_t dsv) {
    requireRecording();
    if (rtvCount > kMaxRenderTargets || (rtvCount > 0 && rtvHeap == nullptr)) {
        throw GpuError("bad render target count or heap");
    }
    std::array<DescriptorRef, kMaxRenderTargets> rtvs;
    for (uint32_t i = 0; i < rtvCount; ++i) {
        rtvs[i] = {rtvHeap, firstRtv + i};
    }
    const DescriptorRef depth{dsvHeap, dsv};
    omSetRenderTargets(std::span(rtvs).first(rtvCount), dsvHeap != nullptr ? &depth : nullptr);
}

void CommandList::omSetRenderTargets(std::span<const DescriptorRef> rtvs,
                                     const DescriptorRef* dsv) {
    requireRecording();
    if (rtvs.size() > kMaxRenderTargets) {
        throw GpuError("more than 8 render targets");
    }
    std::vector<ColorAttachment> targets;
    for (const DescriptorRef& rtv : rtvs) {
        targets.push_back(colorAttachment(*rtv.heap, rtv.index));
    }
    std::optional<DepthAttachment> depth;
    if (dsv != nullptr) {
        depth = depthAttachment(*dsv->heap, dsv->index);
    }
    const bool unchanged =
        targets.size() == renderTargets_.size() &&
        std::equal(targets.begin(), targets.end(), renderTargets_.begin(),
                   [](const auto& a, const auto& b) {
                       return sameTarget(a, b) && a.format == b.format;
                   }) &&
        depth.has_value() == depthTarget_.has_value() &&
        (!depth || depth->resource == depthTarget_->resource);
    if (!unchanged) {
        endPass();
        renderTargets_ = std::move(targets);
        depthTarget_ = std::move(depth);
    }
}

void CommandList::clearRenderTargetView(const DescriptorHeap& heap, uint32_t rtv,
                                        const std::array<float, 4>& color) {
    requireRecording();
    ColorAttachment target = colorAttachment(heap, rtv);
    target.clear = color;
    endPass();
    std::erase_if(pendingColorClears_, [&](const auto& c) { return sameTarget(c, target); });
    pendingColorClears_.push_back(std::move(target));
}

void CommandList::clearDepthStencilView(const DescriptorHeap& heap, uint32_t dsv, float depth) {
    requireRecording();
    DepthAttachment target = depthAttachment(heap, dsv);
    target.clear = depth;
    endPass();
    std::erase_if(pendingDepthClears_,
                  [&](const auto& c) { return c.resource == target.resource; });
    pendingDepthClears_.push_back(std::move(target));
}

void CommandList::flushClears() {
    // One pass each: the targets may differ in size, which a single pass does not allow.
    for (ColorAttachment& clear : pendingColorClears_) {
        passes_->push_back(RenderPass{{std::move(clear)}, std::nullopt, {}});
    }
    for (DepthAttachment& clear : pendingDepthClears_) {
        passes_->push_back(RenderPass{{}, std::move(clear), {}});
    }
    pendingColorClears_.clear();
    pendingDepthClears_.clear();
}

// --- Draws ----------------------------------------------------------------------------------------

void CommandList::validateDraw() const {
    if (!state_.pipeline || !rootSignature_ ||
        state_.pipeline->rootSignature() != rootSignature_) {
        throw GpuError("draw without a pipeline state and its root signature");
    }
    if (!viewportSet_ || !scissorSet_) {
        throw GpuError("draw without a viewport and scissor rectangle");
    }
    for (size_t i = 0; i < state_.rootArguments.size(); ++i) {
        if (std::holds_alternative<std::monostate>(state_.rootArguments[i])) {
            throw GpuError(strf("draw with root parameter %zu unset", i));
        }
    }
    const GraphicsPipelineDesc& desc = state_.pipeline->desc();
    if (state_.topology == PrimitiveTopology::Undefined ||
        typeOf(state_.topology) != desc.topologyType) {
        throw GpuError("primitive topology does not match the pipeline state");
    }
    for (const InputElement& element : desc.inputLayout) {
        if (state_.vertexBuffers[element.inputSlot].bufferLocation == 0) {
            throw GpuError(strf("draw with vertex buffer slot %u unset", element.inputSlot));
        }
    }
    if (renderTargets_.empty() && !depthTarget_) {
        throw UnimplementedGpuFeature("draws without render targets");
    }
    const bool colorsMatch = std::equal(
        renderTargets_.begin(), renderTargets_.end(), desc.rtvFormats.begin(),
        desc.rtvFormats.end(), [](const auto& target, Format f) { return target.format == f; });
    const Format depthFormat =
        depthTarget_ ? depthTarget_->resource->desc().format : Format::Unknown;
    if (!colorsMatch || depthFormat != desc.dsvFormat) {
        throw GpuError("render target formats do not match the pipeline state");
    }
}

void CommandList::draw(DrawCall call) {
    validateDraw();
    if (call.elementCount == 0 || call.instanceCount == 0) {
        return; // Legal, and does nothing. Metal rejects such draws.
    }
    if (!passOpen_ || !std::holds_alternative<RenderPass>(passes_->back())) {
        RenderPass pass{renderTargets_, depthTarget_, {}};
        for (ColorAttachment& target : pass.colors) {
            const auto clear = std::find_if(pendingColorClears_.begin(), pendingColorClears_.end(),
                                            [&](const auto& c) { return sameTarget(c, target); });
            if (clear != pendingColorClears_.end()) {
                target.clear = clear->clear;
                pendingColorClears_.erase(clear);
            }
        }
        if (pass.depth) {
            const auto clear = std::find_if(
                pendingDepthClears_.begin(), pendingDepthClears_.end(),
                [&](const auto& c) { return c.resource == pass.depth->resource; });
            if (clear != pendingDepthClears_.end()) {
                pass.depth->clear = clear->clear;
                pendingDepthClears_.erase(clear);
            }
        }
        flushClears(); // Clears of other targets, which this pass might sample.
        passes_->push_back(std::move(pass));
        passOpen_ = true;
    }
    std::get<RenderPass>(passes_->back()).draws.push_back(std::move(call));
}

void CommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                uint32_t firstInstance) {
    requireRecording();
    DrawCall call = state_;
    call.elementCount = vertexCount;
    call.instanceCount = instanceCount;
    call.firstElement = firstVertex;
    call.firstInstance = firstInstance;
    draw(std::move(call));
}

void CommandList::drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount,
                                       uint32_t firstIndex, int32_t baseVertex,
                                       uint32_t firstInstance) {
    requireRecording();
    if (!indexBuffer_) {
        throw GpuError("indexed draw without an index buffer");
    }
    const uint64_t end = (uint64_t{firstIndex} + indexCount) * bytesPerTexel(indexBuffer_->format);
    if (end > indexBuffer_->sizeInBytes) {
        throw GpuError("indexed draw reads past the index buffer view");
    }
    DrawCall call = state_;
    call.indexBuffer = indexBuffer_;
    call.elementCount = indexCount;
    call.instanceCount = instanceCount;
    call.firstElement = firstIndex;
    call.baseVertex = baseVertex;
    call.firstInstance = firstInstance;
    draw(std::move(call));
}

// --- Copies and barriers --------------------------------------------------------------------------

CopyPass& CommandList::openCopyPass() {
    flushClears(); // The copy may read a cleared target.
    if (!passOpen_ || !std::holds_alternative<CopyPass>(passes_->back())) {
        passes_->push_back(CopyPass{});
        passOpen_ = true;
    }
    return std::get<CopyPass>(passes_->back());
}

void CommandList::copyBufferRegion(ResourcePtr dest, uint64_t destOffset, ResourcePtr source,
                                   uint64_t sourceOffset, uint64_t size) {
    requireRecording();
    checkBufferRange(dest, destOffset, size);
    checkBufferRange(source, sourceOffset, size);
    if (dest == source) {
        throw GpuError("buffer copy within a single resource");
    }
    if (size % 4 != 0 || destOffset % 4 != 0 || sourceOffset % 4 != 0) {
        throw UnimplementedGpuFeature("buffer copies that are not 4-byte aligned");
    }
    if (size != 0) {
        openCopyPass().copies.push_back(
            BufferCopy{std::move(dest), destOffset, std::move(source), sourceOffset, size});
    }
}

void CommandList::copyTexture(TextureCopy copy) {
    requireRecording();
    if (!copy.texture || !copy.texture->isTexture()) {
        throw GpuError("texture copy on something that is not a texture");
    }
    const ResourceDesc& desc = copy.texture->desc();
    if (copy.mip >= desc.mipLevels) {
        throw GpuError("copy of a mip level the texture does not have");
    }
    const uint64_t rowBytes =
        uint64_t{mipSize(desc.width, copy.mip)} * bytesPerTexel(desc.format);
    const uint64_t rows = mipSize(desc.height, copy.mip);
    const TextureFootprint& footprint = copy.footprint;
    if (footprint.rowPitch % 256 != 0 || footprint.offset % 512 != 0 ||
        footprint.rowPitch < rowBytes) {
        throw GpuError("texture footprint is misaligned or its row pitch is too small");
    }
    checkBufferRange(copy.buffer, footprint.offset, footprint.rowPitch * (rows - 1) + rowBytes);
    openCopyPass().copies.push_back(std::move(copy));
}

void CommandList::copyBufferToTexture(ResourcePtr dest, uint32_t mip, ResourcePtr source,
                                      const TextureFootprint& footprint) {
    copyTexture({std::move(dest), mip, std::move(source), footprint, true});
}

void CommandList::copyTextureToBuffer(ResourcePtr dest, const TextureFootprint& footprint,
                                      ResourcePtr source, uint32_t mip) {
    copyTexture({std::move(source), mip, std::move(dest), footprint, false});
}

void CommandList::resourceBarrier(ResourcePtr resource, ResourceState before,
                                  ResourceState after) {
    requireRecording();
    if (!resource || before == after) {
        throw GpuError("transition barrier without a resource or a change of state");
    }
    flushClears();
    endPass();
    passes_->push_back(ResourceBarrier{std::move(resource), before, after});
}

} // namespace macx::gpu
