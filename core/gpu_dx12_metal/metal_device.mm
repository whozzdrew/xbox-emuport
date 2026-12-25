// Metal 3 implementation of the device interface.
//
// Buffers use shared storage in every heap: Apple Silicon memory is unified, so an upload buffer's
// map() is the memory the GPU reads, with no staging copy. Textures are private, which lets the GPU
// compress them, and are filled through copies as Direct3D 12 requires anyway.
#include "common/log.hpp"
#include "gpu_dx12_metal/command_list.hpp"
#include "gpu_dx12_metal/device.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstring>
#include <utility>

#if !__has_feature(objc_arc)
#error "metal_device.mm requires ARC (-fobjc-arc)"
#endif

namespace macx::gpu {
namespace {

// --- Enum translation -----------------------------------------------------------------------------

MTLPixelFormat toPixelFormat(Format format) {
    switch (format) {
    case Format::R32G32B32A32_Float: return MTLPixelFormatRGBA32Float;
    case Format::R16G16B16A16_Float: return MTLPixelFormatRGBA16Float;
    case Format::R32G32_Float: return MTLPixelFormatRG32Float;
    case Format::R10G10B10A2_Unorm: return MTLPixelFormatRGB10A2Unorm;
    case Format::R8G8B8A8_Unorm: return MTLPixelFormatRGBA8Unorm;
    case Format::R8G8B8A8_Unorm_Srgb: return MTLPixelFormatRGBA8Unorm_sRGB;
    case Format::D32_Float: return MTLPixelFormatDepth32Float;
    case Format::R32_Float: return MTLPixelFormatR32Float;
    case Format::R32_Uint: return MTLPixelFormatR32Uint;
    case Format::R16_Uint: return MTLPixelFormatR16Uint;
    case Format::R8_Unorm: return MTLPixelFormatR8Unorm;
    case Format::B8G8R8A8_Unorm: return MTLPixelFormatBGRA8Unorm;
    case Format::B8G8R8A8_Unorm_Srgb: return MTLPixelFormatBGRA8Unorm_sRGB;
    case Format::R32G32B32_Float:
    case Format::Unknown: break;
    }
    throw UnimplementedGpuFeature(strf("texture format %u", static_cast<unsigned>(format)));
}

MTLVertexFormat toVertexFormat(Format format) {
    switch (format) {
    case Format::R32G32B32A32_Float: return MTLVertexFormatFloat4;
    case Format::R32G32B32_Float: return MTLVertexFormatFloat3;
    case Format::R16G16B16A16_Float: return MTLVertexFormatHalf4;
    case Format::R32G32_Float: return MTLVertexFormatFloat2;
    case Format::R10G10B10A2_Unorm: return MTLVertexFormatUInt1010102Normalized;
    case Format::R8G8B8A8_Unorm: return MTLVertexFormatUChar4Normalized;
    case Format::B8G8R8A8_Unorm: return MTLVertexFormatUChar4Normalized_BGRA;
    case Format::R32_Float: return MTLVertexFormatFloat;
    case Format::R32_Uint: return MTLVertexFormatUInt;
    case Format::R16_Uint: return MTLVertexFormatUShort;
    case Format::R8_Unorm: return MTLVertexFormatUCharNormalized;
    default: break;
    }
    throw UnimplementedGpuFeature(strf("vertex format %u", static_cast<unsigned>(format)));
}

MTLCompareFunction toCompare(ComparisonFunc func) {
    switch (func) {
    case ComparisonFunc::Never: return MTLCompareFunctionNever;
    case ComparisonFunc::Less: return MTLCompareFunctionLess;
    case ComparisonFunc::Equal: return MTLCompareFunctionEqual;
    case ComparisonFunc::LessEqual: return MTLCompareFunctionLessEqual;
    case ComparisonFunc::Greater: return MTLCompareFunctionGreater;
    case ComparisonFunc::NotEqual: return MTLCompareFunctionNotEqual;
    case ComparisonFunc::GreaterEqual: return MTLCompareFunctionGreaterEqual;
    case ComparisonFunc::Always: return MTLCompareFunctionAlways;
    }
    throw GpuError("bad comparison function");
}

MTLBlendFactor toBlendFactor(BlendFactor factor) {
    switch (factor) {
    case BlendFactor::Zero: return MTLBlendFactorZero;
    case BlendFactor::One: return MTLBlendFactorOne;
    case BlendFactor::SrcColor: return MTLBlendFactorSourceColor;
    case BlendFactor::InvSrcColor: return MTLBlendFactorOneMinusSourceColor;
    case BlendFactor::SrcAlpha: return MTLBlendFactorSourceAlpha;
    case BlendFactor::InvSrcAlpha: return MTLBlendFactorOneMinusSourceAlpha;
    case BlendFactor::DestAlpha: return MTLBlendFactorDestinationAlpha;
    case BlendFactor::InvDestAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
    case BlendFactor::DestColor: return MTLBlendFactorDestinationColor;
    case BlendFactor::InvDestColor: return MTLBlendFactorOneMinusDestinationColor;
    case BlendFactor::SrcAlphaSat: return MTLBlendFactorSourceAlphaSaturated;
    }
    throw UnimplementedGpuFeature("constant or dual-source blend factors");
}

MTLBlendOperation toBlendOp(BlendOp op) {
    switch (op) {
    case BlendOp::Add: return MTLBlendOperationAdd;
    case BlendOp::Subtract: return MTLBlendOperationSubtract;
    case BlendOp::RevSubtract: return MTLBlendOperationReverseSubtract;
    case BlendOp::Min: return MTLBlendOperationMin;
    case BlendOp::Max: return MTLBlendOperationMax;
    }
    throw GpuError("bad blend operation");
}

MTLColorWriteMask toWriteMask(uint8_t mask) {
    MTLColorWriteMask out = MTLColorWriteMaskNone;
    out |= (mask & 1) != 0 ? MTLColorWriteMaskRed : MTLColorWriteMaskNone;
    out |= (mask & 2) != 0 ? MTLColorWriteMaskGreen : MTLColorWriteMaskNone;
    out |= (mask & 4) != 0 ? MTLColorWriteMaskBlue : MTLColorWriteMaskNone;
    out |= (mask & 8) != 0 ? MTLColorWriteMaskAlpha : MTLColorWriteMaskNone;
    return out;
}

MTLPrimitiveType toPrimitive(PrimitiveTopology topology) {
    switch (topology) {
    case PrimitiveTopology::PointList: return MTLPrimitiveTypePoint;
    case PrimitiveTopology::LineList: return MTLPrimitiveTypeLine;
    case PrimitiveTopology::LineStrip: return MTLPrimitiveTypeLineStrip;
    case PrimitiveTopology::TriangleList: return MTLPrimitiveTypeTriangle;
    case PrimitiveTopology::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
    case PrimitiveTopology::Undefined: break;
    }
    throw GpuError("undefined primitive topology");
}

MTLPrimitiveTopologyClass toTopologyClass(TopologyType type) {
    switch (type) {
    case TopologyType::Point: return MTLPrimitiveTopologyClassPoint;
    case TopologyType::Line: return MTLPrimitiveTopologyClassLine;
    case TopologyType::Triangle: return MTLPrimitiveTopologyClassTriangle;
    }
    return MTLPrimitiveTopologyClassUnspecified;
}

MTLSamplerAddressMode toAddressMode(TextureAddressMode mode) {
    switch (mode) {
    case TextureAddressMode::Wrap: return MTLSamplerAddressModeRepeat;
    case TextureAddressMode::Mirror: return MTLSamplerAddressModeMirrorRepeat;
    case TextureAddressMode::Clamp: return MTLSamplerAddressModeClampToEdge;
    case TextureAddressMode::Border: return MTLSamplerAddressModeClampToBorderColor;
    case TextureAddressMode::MirrorOnce: return MTLSamplerAddressModeMirrorClampToEdge;
    }
    throw GpuError("bad texture address mode");
}

NSString* toNSString(const std::string& text) {
    return [[NSString alloc] initWithBytes:text.data()
                                    length:text.size()
                                  encoding:NSUTF8StringEncoding];
}

std::string describe(NSError* error) {
    return error != nil ? std::string(error.localizedDescription.UTF8String) : "unknown error";
}

uint64_t rawId(MTLResourceID resourceId) {
    uint64_t raw = 0;
    static_assert(sizeof(resourceId) == sizeof(raw));
    std::memcpy(&raw, &resourceId, sizeof(raw));
    return raw;
}

// --- Resources and descriptors --------------------------------------------------------------------

class MetalResource final : public Resource {
public:
    MetalResource(id<MTLDevice> device, std::shared_ptr<GpuAddressMap> addresses, HeapType heap,
                  const ResourceDesc& desc, ResourceState state)
        : Resource(heap, desc, state), addresses_(std::move(addresses)) {
        if (isTexture()) {
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:toPixelFormat(desc.format)
                                             width:static_cast<NSUInteger>(desc.width)
                                            height:desc.height
                                         mipmapped:NO];
            descriptor.mipmapLevelCount = desc.mipLevels;
            descriptor.storageMode = MTLStorageModePrivate;
            descriptor.usage = MTLTextureUsageShaderRead;
            if ((desc.flags &
                 (resource_flag::kAllowRenderTarget | resource_flag::kAllowDepthStencil)) != 0) {
                descriptor.usage |= MTLTextureUsageRenderTarget;
            }
            texture_ = [device newTextureWithDescriptor:descriptor];
        } else {
            const MTLResourceOptions cacheMode = heap == HeapType::Upload
                                                     ? MTLResourceCPUCacheModeWriteCombined
                                                     : MTLResourceCPUCacheModeDefaultCache;
            buffer_ = [device newBufferWithLength:static_cast<NSUInteger>(mappedSize())
                                          options:MTLResourceStorageModeShared | cacheMode];
        }
        if (texture_ == nil && buffer_ == nil) {
            throw GpuError("out of GPU memory");
        }
        if (buffer_ != nil) {
            // Only shaders reading descriptor tables see raw addresses. Devices without tables may
            // not provide any, so there buffers get made-up ones, which every other use looks up.
            gpuAddress_ = device.argumentBuffersSupport == MTLArgumentBuffersTier2
                              ? buffer_.gpuAddress
                              : inventAddress(mappedSize());
            addresses_->add(*this);
        }
    }
    ~MetalResource() override {
        if (buffer_ != nil) {
            addresses_->remove(*this);
        }
    }

    uint64_t gpuAddress() const override { return gpuAddress_; }
    void* map() override {
        if (heap() == HeapType::Default) {
            throw GpuError("Map called on a default-heap resource");
        }
        return buffer_.contents;
    }

    id<MTLBuffer> buffer() const { return buffer_; }
    id<MTLTexture> texture() const { return texture_; }
    id<MTLResource> resource() const {
        return texture_ != nil ? static_cast<id<MTLResource>>(texture_) : buffer_;
    }
    id<MTLTexture> textureAs(Format format) const {
        return format == desc().format
                   ? texture_
                   : [texture_ newTextureViewWithPixelFormat:toPixelFormat(format)];
    }

private:
    static uint64_t inventAddress(uint64_t size) {
        constexpr uint64_t kAlignment = 65536; // What Direct3D guarantees for buffers.
        static std::atomic<uint64_t> next{uint64_t{1} << 32};
        return next.fetch_add((size + kAlignment - 1) & ~(kAlignment - 1));
    }

    std::shared_ptr<GpuAddressMap> addresses_;
    uint64_t gpuAddress_ = 0;
    id<MTLBuffer> buffer_ = nil;
    id<MTLTexture> texture_ = nil;
};

// Every Resource reaching this backend was created by it.
const MetalResource& metal(const ResourcePtr& resource) {
    return static_cast<const MetalResource&>(*resource);
}

class MetalDescriptorHeap final : public DescriptorHeap {
public:
    MetalDescriptorHeap(id<MTLDevice> device, DescriptorHeapType type, uint32_t count,
                        bool shaderVisible)
        : DescriptorHeap(type, count, shaderVisible), device_(device), views_(count) {
        if (shaderVisible) {
            if (device.argumentBuffersSupport != MTLArgumentBuffersTier2) {
                throw UnimplementedGpuFeature("descriptor tables without tier 2 argument buffers");
            }
            table_ = [device newBufferWithLength:count * sizeof(DescriptorEntry)
                                         options:MTLResourceStorageModeShared];
            if (table_ == nil) {
                throw GpuError("out of GPU memory");
            }
        }
    }

    id<MTLBuffer> table() const { return table_; }
    // The object behind a texture or sampler descriptor, or nil.
    id viewAt(uint32_t index) const { return views_[index]; }

private:
    void updated(uint32_t index, const Descriptor& descriptor) override {
        DescriptorEntry entry;
        id view = nil;
        switch (descriptor.kind) {
        case Descriptor::Kind::TextureSrv: {
            const id<MTLTexture> texture =
                metal(descriptor.resource).textureAs(descriptor.format);
            entry.textureId = rawId(texture.gpuResourceID);
            view = texture;
            break;
        }
        case Descriptor::Kind::BufferSrv:
        case Descriptor::Kind::Cbv:
            entry.gpuAddress = descriptor.resource->gpuAddress() + descriptor.offset;
            entry.metadata = descriptor.size;
            break;
        case Descriptor::Kind::Sampler: {
            const id<MTLSamplerState> sampler = makeSampler(descriptor.sampler);
            entry.gpuAddress = rawId(sampler.gpuResourceID);
            view = sampler;
            break;
        }
        case Descriptor::Kind::Rtv:
        case Descriptor::Kind::Dsv:
        case Descriptor::Kind::Empty: break;
        }
        views_[index] = view;
        if (table_ != nil) {
            std::memcpy(static_cast<DescriptorEntry*>(table_.contents) + index, &entry,
                        sizeof(entry));
        }
    }

    id<MTLSamplerState> makeSampler(const SamplerDesc& desc) const {
        MTLSamplerDescriptor* d = [[MTLSamplerDescriptor alloc] init];
        const bool anisotropic = (desc.filter & 0x40) != 0;
        const auto filter = [&](uint32_t bit) {
            return (desc.filter & bit) != 0 ? MTLSamplerMinMagFilterLinear
                                            : MTLSamplerMinMagFilterNearest;
        };
        d.mipFilter = (desc.filter & 0x01) != 0 ? MTLSamplerMipFilterLinear
                                                : MTLSamplerMipFilterNearest;
        d.magFilter = filter(0x04);
        d.minFilter = filter(0x10);
        d.maxAnisotropy = anisotropic ? std::clamp<uint32_t>(desc.maxAnisotropy, 1, 16) : 1;
        d.sAddressMode = toAddressMode(desc.addressU);
        d.tAddressMode = toAddressMode(desc.addressV);
        d.rAddressMode = toAddressMode(desc.addressW);
        d.lodMinClamp = desc.minLod;
        d.lodMaxClamp = desc.maxLod;
        if ((desc.filter & 0x80) != 0) {
            d.compareFunction = toCompare(desc.comparison);
        }
        d.supportArgumentBuffers = YES;
        const id<MTLSamplerState> sampler = [device_ newSamplerStateWithDescriptor:d];
        if (sampler == nil) {
            throw GpuError("cannot create sampler");
        }
        return sampler;
    }

    id<MTLDevice> device_;
    id<MTLBuffer> table_ = nil;
    std::vector<id> views_;
};

// --- Pipelines ------------------------------------------------------------------------------------

id<MTLFunction> compileFunction(id<MTLDevice> device, const ShaderBytecode& shader) {
    MTLCompileOptions* options = [[MTLCompileOptions alloc] init];
    options.languageVersion = MTLLanguageVersion3_1;
    NSError* error = nil;
    const id<MTLLibrary> library = [device newLibraryWithSource:toNSString(shader.msl)
                                                        options:options
                                                          error:&error];
    if (library == nil) {
        throw GpuError("shader compilation failed: " + describe(error));
    }
    const id<MTLFunction> function = [library newFunctionWithName:toNSString(shader.entryPoint)];
    if (function == nil) {
        throw GpuError("shader has no function named " + shader.entryPoint);
    }
    return function;
}

class MetalPipelineState final : public PipelineState {
public:
    MetalPipelineState(id<MTLDevice> device, const GraphicsPipelineDesc& desc,
                       RootSignaturePtr rootSignature)
        : PipelineState(desc, std::move(rootSignature)) {
        MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
        d.vertexFunction = compileFunction(device, desc.vs);
        if (!desc.ps.msl.empty()) {
            d.fragmentFunction = compileFunction(device, desc.ps);
        }
        d.inputPrimitiveTopology = toTopologyClass(desc.topologyType);

        if (!desc.inputLayout.empty()) {
            MTLVertexDescriptor* vertex = [MTLVertexDescriptor vertexDescriptor];
            for (size_t i = 0; i < desc.inputLayout.size(); ++i) {
                const InputElement& element = desc.inputLayout[i];
                const NSUInteger buffer = kFirstVertexBufferIndex + element.inputSlot;
                vertex.attributes[i].format = toVertexFormat(element.format);
                vertex.attributes[i].offset = element.alignedByteOffset;
                vertex.attributes[i].bufferIndex = buffer;
                // Direct3D 12 supplies strides with the vertex buffers, not the pipeline.
                vertex.layouts[buffer].stride = MTLBufferLayoutStrideDynamic;
                vertex.layouts[buffer].stepFunction = element.instanceStepRate == 0
                                                          ? MTLVertexStepFunctionPerVertex
                                                          : MTLVertexStepFunctionPerInstance;
                vertex.layouts[buffer].stepRate = std::max(element.instanceStepRate, 1u);
            }
            d.vertexDescriptor = vertex;
        }

        for (size_t i = 0; i < desc.rtvFormats.size(); ++i) {
            MTLRenderPipelineColorAttachmentDescriptor* color = d.colorAttachments[i];
            const RenderTargetBlend& blend = desc.blend[i];
            color.pixelFormat = toPixelFormat(desc.rtvFormats[i]);
            color.writeMask = toWriteMask(blend.writeMask);
            color.blendingEnabled = blend.enable;
            if (blend.enable) {
                color.sourceRGBBlendFactor = toBlendFactor(blend.src);
                color.destinationRGBBlendFactor = toBlendFactor(blend.dest);
                color.rgbBlendOperation = toBlendOp(blend.op);
                color.sourceAlphaBlendFactor = toBlendFactor(blend.srcAlpha);
                color.destinationAlphaBlendFactor = toBlendFactor(blend.destAlpha);
                color.alphaBlendOperation = toBlendOp(blend.opAlpha);
            }
        }
        if (desc.dsvFormat != Format::Unknown) {
            d.depthAttachmentPixelFormat = toPixelFormat(desc.dsvFormat);
        }

        NSError* error = nil;
        render_ = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (render_ == nil) {
            throw GpuError("cannot create pipeline state: " + describe(error));
        }

        MTLDepthStencilDescriptor* depth = [[MTLDepthStencilDescriptor alloc] init];
        depth.depthCompareFunction =
            desc.depthEnable ? toCompare(desc.depthFunc) : MTLCompareFunctionAlways;
        depth.depthWriteEnabled = desc.depthEnable && desc.depthWrite;
        depth_ = [device newDepthStencilStateWithDescriptor:depth];
    }

    void bind(id<MTLRenderCommandEncoder> encoder) const {
        [encoder setRenderPipelineState:render_];
        [encoder setDepthStencilState:depth_];
        [encoder setCullMode:desc().cullMode == CullMode::None    ? MTLCullModeNone
                             : desc().cullMode == CullMode::Front ? MTLCullModeFront
                                                                  : MTLCullModeBack];
        [encoder setFrontFacingWinding:desc().frontCounterClockwise ? MTLWindingCounterClockwise
                                                                    : MTLWindingClockwise];
        [encoder setTriangleFillMode:desc().fillMode == FillMode::Wireframe
                                         ? MTLTriangleFillModeLines
                                         : MTLTriangleFillModeFill];
    }

private:
    id<MTLRenderPipelineState> render_ = nil;
    id<MTLDepthStencilState> depth_ = nil;
};

// --- Execution ------------------------------------------------------------------------------------

class MetalFence final : public Fence {
public:
    MetalFence(id<MTLDevice> device, MTLSharedEventListener* listener, uint64_t initialValue)
        : event_([device newSharedEvent]), listener_(listener) {
        event_.signaledValue = initialValue;
    }
    uint64_t completedValue() const override { return event_.signaledValue; }
    bool wait(uint64_t value, uint64_t timeoutMs) override {
        return [event_ waitUntilSignaledValue:value timeoutMS:timeoutMs];
    }
    void signal(uint64_t value) override { event_.signaledValue = value; }
    void onCompletion(uint64_t value, std::function<void()> callback) override {
        // Holds on to the event: the guest may release its fence before the GPU gets there.
        const id<MTLSharedEvent> event = event_;
        [event notifyListener:listener_
                      atValue:value
                        block:^(id<MTLSharedEvent>, uint64_t) {
                            (void)event;
                            callback();
                        }];
    }
    id<MTLSharedEvent> event() const { return event_; }

private:
    id<MTLSharedEvent> event_;
    MTLSharedEventListener* listener_;
};

// Ends the encoder on every path: Metal aborts if one is released while still open.
class EncoderScope {
public:
    explicit EncoderScope(id<MTLCommandEncoder> encoder) : encoder_(encoder) {}
    ~EncoderScope() { [encoder_ endEncoding]; }
    EncoderScope(const EncoderScope&) = delete;
    EncoderScope& operator=(const EncoderScope&) = delete;

private:
    id<MTLCommandEncoder> encoder_;
};

class MetalCommandQueue final : public CommandQueue {
public:
    MetalCommandQueue(id<MTLDevice> device, std::shared_ptr<GpuAddressMap> addresses,
                      std::shared_ptr<std::atomic<bool>> logging)
        : queue_([device newCommandQueue]), addresses_(std::move(addresses)),
          logging_(std::move(logging)) {
        if (queue_ == nil) {
            throw GpuError("cannot create command queue");
        }
    }

    id<MTLCommandQueue> native() const { return queue_; }

    using CommandQueue::execute;
    void execute(std::span<CommandList* const> lists) override {
        @autoreleasepool {
            const id<MTLCommandBuffer> commands = [queue_ commandBuffer];
            std::vector<std::shared_ptr<const std::vector<Pass>>> retained;
            for (const CommandList* list : lists) {
                retained.push_back(list->passes());
                for (const Pass& pass : *retained.back()) {
                    std::visit([&](const auto& p) { encode(commands, p); }, pass);
                }
            }
            // Holding the passes keeps every resource and heap they name alive until completion.
            [commands addCompletedHandler:^(id<MTLCommandBuffer> finished) {
              if (finished.status == MTLCommandBufferStatusError) {
                  log(LogChannel::Gpu, LogLevel::Error,
                      strf("command buffer with %zu lists failed: %s", retained.size(),
                           describe(finished.error).c_str()));
              }
            }];
            [commands commit];
        }
    }

    void signal(Fence& fence, uint64_t value) override {
        @autoreleasepool {
            const id<MTLCommandBuffer> commands = [queue_ commandBuffer];
            [commands encodeSignalEvent:static_cast<MetalFence&>(fence).event() value:value];
            [commands commit];
        }
    }

    void wait(Fence& fence, uint64_t value) override {
        @autoreleasepool {
            const id<MTLCommandBuffer> commands = [queue_ commandBuffer];
            [commands encodeWaitForEvent:static_cast<MetalFence&>(fence).event() value:value];
            [commands commit];
        }
    }

private:
    void trace(const std::string& message) const {
        if (logging_->load(std::memory_order_relaxed)) {
            log(LogChannel::Gpu, LogLevel::Debug, message);
        }
    }

    void encode(id<MTLCommandBuffer>, const ResourceBarrier& barrier) const {
        const ResourceState current = barrier.resource->state();
        // Buffers, and any resource in COMMON, may be promoted implicitly; only flag the rest.
        if (barrier.resource->isTexture() && current != barrier.before &&
            current != ResourceState::Common) {
            log(LogChannel::Gpu, LogLevel::Warning,
                strf("barrier expects state 0x%x but the resource is in 0x%x",
                     static_cast<unsigned>(barrier.before), static_cast<unsigned>(current)));
        }
        barrier.resource->setState(barrier.after);
        trace(strf("barrier 0x%x -> 0x%x", static_cast<unsigned>(barrier.before),
                   static_cast<unsigned>(barrier.after)));
    }

    void encode(id<MTLCommandBuffer> commands, const CopyPass& pass) const {
        const id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        const EncoderScope scope(encoder);
        for (const auto& copy : pass.copies) {
            if (const auto* buffer = std::get_if<BufferCopy>(&copy)) {
                [encoder copyFromBuffer:metal(buffer->source).buffer()
                           sourceOffset:static_cast<NSUInteger>(buffer->sourceOffset)
                               toBuffer:metal(buffer->dest).buffer()
                      destinationOffset:static_cast<NSUInteger>(buffer->destOffset)
                                   size:static_cast<NSUInteger>(buffer->size)];
            } else {
                encodeTextureCopy(encoder, std::get<TextureCopy>(copy));
            }
        }
        trace(strf("copy pass: %zu copies", pass.copies.size()));
    }

    static void encodeTextureCopy(id<MTLBlitCommandEncoder> encoder, const TextureCopy& copy) {
        const id<MTLTexture> texture = metal(copy.texture).texture();
        const id<MTLBuffer> buffer = metal(copy.buffer).buffer();
        const MTLSize size = MTLSizeMake(std::max<NSUInteger>(texture.width >> copy.mip, 1),
                                         std::max<NSUInteger>(texture.height >> copy.mip, 1), 1);
        const NSUInteger rowPitch = copy.footprint.rowPitch;
        const auto offset = static_cast<NSUInteger>(copy.footprint.offset);
        if (copy.toTexture) {
            [encoder copyFromBuffer:buffer
                       sourceOffset:offset
                  sourceBytesPerRow:rowPitch
                sourceBytesPerImage:rowPitch * size.height
                         sourceSize:size
                          toTexture:texture
                   destinationSlice:0
                   destinationLevel:copy.mip
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
        } else {
            [encoder copyFromTexture:texture
                             sourceSlice:0
                             sourceLevel:copy.mip
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:size
                                toBuffer:buffer
                       destinationOffset:offset
                  destinationBytesPerRow:rowPitch
                destinationBytesPerImage:rowPitch * size.height];
        }
    }

    void encode(id<MTLCommandBuffer> commands, const RenderPass& pass) const {
        MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        NSUInteger width = NSUIntegerMax;
        NSUInteger height = NSUIntegerMax;
        const auto limitTo = [&](id<MTLTexture> texture, uint32_t mip) {
            width = std::min(width, std::max<NSUInteger>(texture.width >> mip, 1));
            height = std::min(height, std::max<NSUInteger>(texture.height >> mip, 1));
        };
        for (size_t i = 0; i < pass.colors.size(); ++i) {
            const ColorAttachment& color = pass.colors[i];
            MTLRenderPassColorAttachmentDescriptor* target = descriptor.colorAttachments[i];
            target.texture = metal(color.resource).textureAs(color.format);
            target.level = color.mip;
            target.loadAction = color.clear ? MTLLoadActionClear : MTLLoadActionLoad;
            target.storeAction = MTLStoreActionStore;
            if (color.clear) {
                const auto& c = *color.clear;
                target.clearColor = MTLClearColorMake(static_cast<double>(c[0]),
                                                      static_cast<double>(c[1]),
                                                      static_cast<double>(c[2]),
                                                      static_cast<double>(c[3]));
            }
            limitTo(target.texture, color.mip);
        }
        if (pass.depth) {
            MTLRenderPassDepthAttachmentDescriptor* target = descriptor.depthAttachment;
            target.texture = metal(pass.depth->resource).texture();
            target.loadAction = pass.depth->clear ? MTLLoadActionClear : MTLLoadActionLoad;
            target.storeAction = MTLStoreActionStore;
            target.clearDepth = static_cast<double>(pass.depth->clear.value_or(1.0f));
            limitTo(target.texture, 0);
        }

        const id<MTLRenderCommandEncoder> encoder =
            [commands renderCommandEncoderWithDescriptor:descriptor];
        const EncoderScope scope(encoder);
        const PipelineState* bound = nullptr;
        for (const DrawCall& draw : pass.draws) {
            if (draw.pipeline.get() != bound) {
                bound = draw.pipeline.get();
                static_cast<const MetalPipelineState&>(*bound).bind(encoder);
            }
            encodeDraw(encoder, draw, width, height);
        }
        trace(strf("render pass %zux%zu: %zu color, %s depth, %zu draws",
                   static_cast<size_t>(width), static_cast<size_t>(height), pass.colors.size(),
                   pass.depth ? "with" : "no", pass.draws.size()));
    }

    void encodeDraw(id<MTLRenderCommandEncoder> encoder, const DrawCall& draw, NSUInteger width,
                    NSUInteger height) const {
        // Metal requires the scissor to lie inside the target; Direct3D only intersects them.
        const auto clampTo = [](int32_t value, NSUInteger limit) {
            return std::min(static_cast<NSUInteger>(std::max(value, 0)), limit);
        };
        const NSUInteger left = clampTo(draw.scissor.left, width);
        const NSUInteger top = clampTo(draw.scissor.top, height);
        const NSUInteger right = clampTo(draw.scissor.right, width);
        const NSUInteger bottom = clampTo(draw.scissor.bottom, height);
        if (left >= right || top >= bottom) {
            return;
        }
        [encoder setScissorRect:MTLScissorRect{left, top, right - left, bottom - top}];
        const Viewport& v = draw.viewport;
        [encoder setViewport:MTLViewport{static_cast<double>(v.x), static_cast<double>(v.y),
                                         static_cast<double>(v.width),
                                         static_cast<double>(v.height),
                                         static_cast<double>(v.minDepth),
                                         static_cast<double>(v.maxDepth)}];

        for (const InputElement& element : draw.pipeline->desc().inputLayout) {
            const VertexBufferView& view = draw.vertexBuffers[element.inputSlot];
            if (view.strideInBytes == 0) {
                throw UnimplementedGpuFeature("vertex buffers with a stride of zero");
            }
            const auto at = addresses_->resolve(view.bufferLocation, view.sizeInBytes);
            [encoder setVertexBuffer:static_cast<MetalResource*>(at.resource)->buffer()
                              offset:static_cast<NSUInteger>(at.offset)
                     attributeStride:view.strideInBytes
                             atIndex:kFirstVertexBufferIndex + element.inputSlot];
        }
        for (NSUInteger i = 0; i < draw.rootArguments.size(); ++i) {
            std::visit([&](const auto& argument) { bindRoot(encoder, i, argument); },
                       draw.rootArguments[i]);
        }

        const MTLPrimitiveType primitive = toPrimitive(draw.topology);
        if (draw.indexBuffer) {
            const uint32_t indexSize = bytesPerTexel(draw.indexBuffer->format);
            const auto at = addresses_->resolve(draw.indexBuffer->bufferLocation,
                                                draw.indexBuffer->sizeInBytes);
            [encoder drawIndexedPrimitives:primitive
                                indexCount:draw.elementCount
                                 indexType:indexSize == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                               indexBuffer:static_cast<MetalResource*>(at.resource)->buffer()
                         indexBufferOffset:static_cast<NSUInteger>(
                                               at.offset + uint64_t{draw.firstElement} * indexSize)
                             instanceCount:draw.instanceCount
                                baseVertex:draw.baseVertex
                              baseInstance:draw.firstInstance];
        } else {
            [encoder drawPrimitives:primitive
                        vertexStart:draw.firstElement
                        vertexCount:draw.elementCount
                      instanceCount:draw.instanceCount
                       baseInstance:draw.firstInstance];
        }
    }

    // Root parameters are visible to both stages; the shaders use what they declare.
    void bindRoot(id<MTLRenderCommandEncoder>, NSUInteger, const std::monostate&) const {}
    void bindRoot(id<MTLRenderCommandEncoder> encoder, NSUInteger index,
                  const RootConstants& constants) const {
        const NSUInteger length = constants.values.size() * sizeof(uint32_t);
        [encoder setVertexBytes:constants.values.data() length:length atIndex:index];
        [encoder setFragmentBytes:constants.values.data() length:length atIndex:index];
    }
    void bindRoot(id<MTLRenderCommandEncoder> encoder, NSUInteger index,
                  const RootBuffer& view) const {
        const auto at = addresses_->resolve(view.gpuAddress, 1);
        const id<MTLBuffer> buffer = static_cast<MetalResource*>(at.resource)->buffer();
        const auto offset = static_cast<NSUInteger>(at.offset);
        [encoder setVertexBuffer:buffer offset:offset atIndex:index];
        [encoder setFragmentBuffer:buffer offset:offset atIndex:index];
    }
    void bindRoot(id<MTLRenderCommandEncoder> encoder, NSUInteger index,
                  const RootTable& table) const {
        const auto& heap = static_cast<const MetalDescriptorHeap&>(*table.heap);
        const NSUInteger offset = table.firstDescriptor * sizeof(DescriptorEntry);
        [encoder setVertexBuffer:heap.table() offset:offset atIndex:index];
        [encoder setFragmentBuffer:heap.table() offset:offset atIndex:index];
        // Metal cannot see what a table points at, so residency and hazards must be declared.
        for (uint32_t i = 0; i < table.count; ++i) {
            const uint32_t slot = table.firstDescriptor + i;
            const Descriptor& descriptor = heap.at(slot);
            if (!descriptor.resource) {
                continue;
            }
            const id<MTLResource> resource = descriptor.resource->isTexture()
                                                 ? static_cast<id<MTLResource>>(heap.viewAt(slot))
                                                 : metal(descriptor.resource).resource();
            [encoder useResource:resource
                           usage:MTLResourceUsageRead
                          stages:MTLRenderStageVertex | MTLRenderStageFragment];
        }
    }

    id<MTLCommandQueue> queue_;
    std::shared_ptr<GpuAddressMap> addresses_;
    std::shared_ptr<std::atomic<bool>> logging_;
};

// --- Presentation ---------------------------------------------------------------------------------

// CAMetalLayer does not accept every back buffer format, and window and back buffer sizes differ,
// so presenting draws the back buffer onto the drawable rather than copying it.
constexpr const char* kPresentShader = R"(
#include <metal_stdlib>
using namespace metal;
struct Varyings { float4 position [[position]]; float2 uv; };
vertex Varyings presentVertex(uint id [[vertex_id]]) {
    const float2 uv = float2((id << 1) & 2, id & 2);
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), uv};
}
fragment float4 presentFragment(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler smooth(filter::linear, address::clamp_to_edge);
    return float4(image.sample(smooth, in.uv).rgb, 1);
}
)";

class MetalSwapChain final : public SwapChain {
public:
    MetalSwapChain(id<MTLDevice> device, id<MTLCommandQueue> queue, CAMetalLayer* layer,
                   const SwapChainDesc& desc, std::vector<ResourcePtr> buffers)
        : queue_(queue), layer_(layer), buffers_(std::move(buffers)),
          windowWidth_(desc.windowWidth != 0 ? desc.windowWidth : desc.width),
          windowHeight_(desc.windowHeight != 0 ? desc.windowHeight : desc.height) {
        layer.device = device;
        MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
        d.vertexFunction = compileFunction(device, {kPresentShader, "presentVertex", {}});
        d.fragmentFunction = compileFunction(device, {kPresentShader, "presentFragment", {}});
        d.colorAttachments[0].pixelFormat = layer.pixelFormat;
        NSError* error = nil;
        pipeline_ = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (pipeline_ == nil) {
            throw GpuError("cannot create presentation pipeline: " + describe(error));
        }
    }

    uint32_t bufferCount() const override { return static_cast<uint32_t>(buffers_.size()); }
    uint32_t currentBackBufferIndex() const override { return current_; }
    const ResourcePtr& backBuffer(uint32_t index) const override { return buffers_.at(index); }

    bool present(bool visible) override {
        const id<MTLTexture> image = metal(buffers_[current_]).texture();
        current_ = (current_ + 1) % bufferCount();
        if (!visible) {
            return false;
        }
        @autoreleasepool {
            const id<CAMetalDrawable> drawable = [layer_ nextDrawable];
            if (drawable == nil) {
                return false;
            }
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear; // The letterbox bars.
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;

            const auto targetWidth = static_cast<double>(drawable.texture.width);
            const auto targetHeight = static_cast<double>(drawable.texture.height);
            const double scale =
                std::min(targetWidth / windowWidth_, targetHeight / windowHeight_);
            const double width = windowWidth_ * scale;
            const double height = windowHeight_ * scale;

            const id<MTLCommandBuffer> commands = [queue_ commandBuffer];
            const id<MTLRenderCommandEncoder> encoder =
                [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:pipeline_];
            [encoder setViewport:MTLViewport{(targetWidth - width) / 2,
                                             (targetHeight - height) / 2, width, height, 0, 1}];
            [encoder setFragmentTexture:image atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            [commands presentDrawable:drawable];
            [commands commit];
        }
        return true;
    }

private:
    id<MTLCommandQueue> queue_;
    CAMetalLayer* layer_;
    id<MTLRenderPipelineState> pipeline_ = nil;
    std::vector<ResourcePtr> buffers_;
    double windowWidth_;
    double windowHeight_;
    uint32_t current_ = 0;
};

// --- Device ---------------------------------------------------------------------------------------

class MetalDevice final : public Device {
public:
    MetalDevice() : device_(MTLCreateSystemDefaultDevice()) {
        if (device_ == nil) {
            throw GpuError("no Metal device is available");
        }
    }

    std::string name() const override { return device_.name.UTF8String; }
    AdapterInfo adapter() const override {
        return {device_.registryID, device_.recommendedMaxWorkingSetSize};
    }
    bool supportsDescriptorTables() const override {
        return device_.argumentBuffersSupport == MTLArgumentBuffersTier2;
    }
    void* nativeDevice() const override { return (__bridge void*)device_; }
    void setCommandLogging(bool enabled) override { logging_->store(enabled); }

    ResourcePtr createResource(HeapType heap, const ResourceDesc& desc,
                               ResourceState initialState) override {
        validateResourceDesc(heap, desc);
        @autoreleasepool {
            return std::make_shared<MetalResource>(device_, addresses_, heap, desc, initialState);
        }
    }
    DescriptorHeapPtr createDescriptorHeap(DescriptorHeapType type, uint32_t count,
                                           bool shaderVisible) override {
        return std::make_shared<MetalDescriptorHeap>(device_, type, count, shaderVisible);
    }
    PipelineStatePtr createGraphicsPipeline(const GraphicsPipelineDesc& desc,
                                            RootSignaturePtr rootSignature) override {
        validatePipelineDesc(desc);
        if (!rootSignature) {
            throw GpuError("pipeline without a root signature");
        }
        @autoreleasepool {
            return std::make_shared<MetalPipelineState>(device_, desc, std::move(rootSignature));
        }
    }
    std::unique_ptr<Fence> createFence(uint64_t initialValue) override {
        return std::make_unique<MetalFence>(device_, listener_, initialValue);
    }
    std::unique_ptr<CommandQueue> createCommandQueue() override {
        return std::make_unique<MetalCommandQueue>(device_, addresses_, logging_);
    }

    std::unique_ptr<SwapChain> createSwapChain(CommandQueue& queue, void* layer,
                                               const SwapChainDesc& desc) override {
        if (desc.format != Format::R8G8B8A8_Unorm && desc.format != Format::B8G8R8A8_Unorm &&
            desc.format != Format::R10G10B10A2_Unorm) {
            throw UnimplementedGpuFeature("HDR swap chain formats");
        }
        if (layer == nullptr || desc.bufferCount < 2 || desc.bufferCount > 16) {
            throw GpuError("a swap chain needs a layer and 2 to 16 buffers");
        }
        std::vector<ResourcePtr> buffers;
        for (uint32_t i = 0; i < desc.bufferCount; ++i) {
            buffers.push_back(createResource(
                HeapType::Default,
                ResourceDesc::texture2D(desc.format, desc.width, desc.height,
                                        resource_flag::kAllowRenderTarget),
                ResourceState::Common));
        }
        @autoreleasepool {
            return std::make_unique<MetalSwapChain>(
                device_, static_cast<MetalCommandQueue&>(queue).native(),
                (__bridge CAMetalLayer*)layer, desc, std::move(buffers));
        }
    }

private:
    id<MTLDevice> device_;
    MTLSharedEventListener* listener_ = [[MTLSharedEventListener alloc] init];
    std::shared_ptr<GpuAddressMap> addresses_ = std::make_shared<GpuAddressMap>();
    std::shared_ptr<std::atomic<bool>> logging_ = std::make_shared<std::atomic<bool>>(false);
};

} // namespace

std::unique_ptr<Device> createMetalDevice() {
    @autoreleasepool {
        return std::make_unique<MetalDevice>();
    }
}

std::shared_ptr<void> createOffscreenLayer(uint32_t width, uint32_t height) {
    @autoreleasepool {
        CAMetalLayer* layer = [CAMetalLayer layer];
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.drawableSize = CGSizeMake(width, height);
        return {const_cast<void*>(CFBridgingRetain(layer)), [](void* object) { CFRelease(object); }};
    }
}

} // namespace macx::gpu
