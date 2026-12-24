#include "gpu_dx12_metal/device.hpp"

#include "common/log.hpp"

#include <bit>
#include <cinttypes>
#include <utility>

namespace macx::gpu {

uint32_t bytesPerTexel(Format format) {
    switch (format) {
    case Format::R32G32B32A32_Float: return 16;
    case Format::R32G32B32_Float: return 12;
    case Format::R16G16B16A16_Float:
    case Format::R32G32_Float: return 8;
    case Format::R10G10B10A2_Unorm:
    case Format::R8G8B8A8_Unorm:
    case Format::R8G8B8A8_Unorm_Srgb:
    case Format::D32_Float:
    case Format::R32_Float:
    case Format::R32_Uint:
    case Format::B8G8R8A8_Unorm:
    case Format::B8G8R8A8_Unorm_Srgb: return 4;
    case Format::R16_Uint: return 2;
    case Format::R8_Unorm: return 1;
    case Format::Unknown: break;
    }
    throw UnimplementedGpuFeature(strf("DXGI format %u", static_cast<unsigned>(format)));
}

bool viewCompatible(Format resource, Format view) {
    const auto linear = [](Format format) {
        switch (format) {
        case Format::R8G8B8A8_Unorm_Srgb: return Format::R8G8B8A8_Unorm;
        case Format::B8G8R8A8_Unorm_Srgb: return Format::B8G8R8A8_Unorm;
        default: return format;
        }
    };
    return linear(resource) == linear(view);
}

void GpuAddressMap::add(Resource& buffer) {
    std::lock_guard lock(mutex_);
    buffers_[buffer.gpuAddress()] = &buffer;
}

void GpuAddressMap::remove(const Resource& buffer) {
    std::lock_guard lock(mutex_);
    buffers_.erase(buffer.gpuAddress());
}

GpuAddressMap::Location GpuAddressMap::resolve(uint64_t address, uint64_t size) const {
    std::lock_guard lock(mutex_);
    auto it = buffers_.upper_bound(address);
    if (it != buffers_.begin()) {
        --it;
        const uint64_t offset = address - it->first;
        const uint64_t width = it->second->desc().width;
        if (offset < width && size <= width - offset) {
            return {it->second, offset};
        }
    }
    throw GpuError(strf("GPU address range 0x%" PRIx64 "+0x%" PRIx64 " is not in a live buffer",
                        address, size));
}

DescriptorHeap::DescriptorHeap(DescriptorHeapType type, uint32_t count, bool shaderVisible)
    : type_(type), shaderVisible_(shaderVisible), descriptors_(count) {
    if (count == 0) {
        throw GpuError("a descriptor heap needs at least one descriptor");
    }
    if (shaderVisible && (type == DescriptorHeapType::Rtv || type == DescriptorHeapType::Dsv)) {
        throw GpuError("RTV and DSV heaps cannot be shader visible");
    }
}

const Descriptor& DescriptorHeap::at(uint32_t index) const {
    if (index >= descriptors_.size()) {
        throw GpuError(strf("descriptor index %u is outside a heap of %zu", index,
                            descriptors_.size()));
    }
    return descriptors_[index];
}

void DescriptorHeap::set(uint32_t index, DescriptorHeapType required, Descriptor descriptor) {
    if (type_ != required) {
        throw GpuError("descriptor created in a heap of the wrong type");
    }
    at(index); // Bounds check
    descriptors_[index] = std::move(descriptor);
    updated(index, descriptors_[index]);
}

namespace {

Descriptor textureDescriptor(Descriptor::Kind kind, ResourcePtr resource, Format format,
                             uint32_t mip) {
    if (!resource || !resource->isTexture()) {
        throw GpuError("texture view of something that is not a texture");
    }
    const ResourceDesc& desc = resource->desc();
    if (format == Format::Unknown) {
        format = desc.format;
    }
    if (!viewCompatible(desc.format, format)) {
        throw UnimplementedGpuFeature("texture view with a reinterpreted format");
    }
    if (mip >= desc.mipLevels) {
        throw GpuError("view of a mip level the texture does not have");
    }
    Descriptor out;
    out.kind = kind;
    out.resource = std::move(resource);
    out.format = format;
    out.mip = mip;
    return out;
}

Descriptor bufferDescriptor(Descriptor::Kind kind, ResourcePtr resource, uint64_t offset,
                            uint64_t size) {
    if (!resource || resource->isTexture()) {
        throw GpuError("buffer view of something that is not a buffer");
    }
    if (size == 0 || offset > resource->desc().width || size > resource->desc().width - offset) {
        throw GpuError("buffer view outside its buffer");
    }
    Descriptor out;
    out.kind = kind;
    out.resource = std::move(resource);
    out.offset = offset;
    out.size = size;
    return out;
}

} // namespace

void DescriptorHeap::createRenderTargetView(uint32_t index, ResourcePtr resource, Format format,
                                            uint32_t mip) {
    Descriptor view =
        textureDescriptor(Descriptor::Kind::Rtv, std::move(resource), format, mip);
    if ((view.resource->desc().flags & resource_flag::kAllowRenderTarget) == 0) {
        throw GpuError("RTV of a texture created without ALLOW_RENDER_TARGET");
    }
    set(index, DescriptorHeapType::Rtv, std::move(view));
}

void DescriptorHeap::createDepthStencilView(uint32_t index, ResourcePtr resource) {
    Descriptor view =
        textureDescriptor(Descriptor::Kind::Dsv, std::move(resource), Format::Unknown, 0);
    if ((view.resource->desc().flags & resource_flag::kAllowDepthStencil) == 0) {
        throw GpuError("DSV of a texture created without ALLOW_DEPTH_STENCIL");
    }
    set(index, DescriptorHeapType::Dsv, std::move(view));
}

void DescriptorHeap::createTextureView(uint32_t index, ResourcePtr resource, Format format) {
    set(index, DescriptorHeapType::CbvSrvUav,
        textureDescriptor(Descriptor::Kind::TextureSrv, std::move(resource), format, 0));
}

void DescriptorHeap::createBufferView(uint32_t index, ResourcePtr resource, uint64_t offset,
                                      uint64_t size) {
    set(index, DescriptorHeapType::CbvSrvUav,
        bufferDescriptor(Descriptor::Kind::BufferSrv, std::move(resource), offset, size));
}

void DescriptorHeap::createConstantBufferView(uint32_t index, ResourcePtr resource, uint64_t offset,
                                              uint64_t size) {
    if (offset % 256 != 0 || size % 256 != 0) {
        throw GpuError("constant buffer views must be 256-byte aligned");
    }
    set(index, DescriptorHeapType::CbvSrvUav,
        bufferDescriptor(Descriptor::Kind::Cbv, std::move(resource), offset, size));
}

void DescriptorHeap::createSampler(uint32_t index, const SamplerDesc& desc) {
    Descriptor out;
    out.kind = Descriptor::Kind::Sampler;
    out.sampler = desc;
    set(index, DescriptorHeapType::Sampler, std::move(out));
}

void DescriptorHeap::copyDescriptor(uint32_t index, const DescriptorHeap& source,
                                    uint32_t sourceIndex) {
    Descriptor copy = source.at(sourceIndex);
    set(index, source.type(), std::move(copy));
}

RootSignature::RootSignature(RootSignatureDesc parameters) : parameters_(std::move(parameters)) {
    if (parameters_.size() > kMaxRootParameters) {
        throw UnimplementedGpuFeature("root signatures with more than 16 parameters");
    }
    uint32_t cost = 0; // In DWORDs, as Direct3D counts it.
    for (const RootParameter& parameter : parameters_) {
        switch (parameter.type) {
        case RootParameter::Type::Constants: cost += parameter.count; break;
        case RootParameter::Type::DescriptorTable: cost += 1; break;
        case RootParameter::Type::Cbv:
        case RootParameter::Type::Srv: cost += 2; break;
        }
        const bool counted = parameter.type == RootParameter::Type::Constants ||
                             parameter.type == RootParameter::Type::DescriptorTable;
        if (counted && parameter.count == 0) {
            throw GpuError("root parameter with a count of zero");
        }
        if (cost > kMaxRootConstants) {
            throw GpuError("root signature exceeds 64 DWORDs");
        }
    }
}

void validateResourceDesc(HeapType heap, const ResourceDesc& desc) {
    if (desc.dimension == ResourceDimension::Buffer) {
        if (desc.width == 0) {
            throw GpuError("buffer of size zero");
        }
        return;
    }
    if (heap != HeapType::Default) {
        throw GpuError("textures must be in the default heap");
    }
    constexpr uint32_t kMaxDimension = 16384;
    if (desc.width == 0 || desc.height == 0 || desc.width > kMaxDimension ||
        desc.height > kMaxDimension) {
        throw GpuError("bad texture dimensions");
    }
    const auto largest = static_cast<uint32_t>(
        desc.width > desc.height ? desc.width : uint64_t{desc.height});
    if (desc.mipLevels == 0 || desc.mipLevels > std::bit_width(largest)) {
        throw GpuError("bad mip level count");
    }
    bytesPerTexel(desc.format); // Rejects unknown formats.
    if (desc.format == Format::R32G32B32_Float) {
        throw UnimplementedGpuFeature("96-bit texture formats");
    }
    const bool depth = (desc.flags & resource_flag::kAllowDepthStencil) != 0;
    if (depth != (desc.format == Format::D32_Float)) {
        throw GpuError("ALLOW_DEPTH_STENCIL and a depth format go together");
    }
}

void validatePipelineDesc(const GraphicsPipelineDesc& desc) {
    if (!desc.vs.dxil.empty() || !desc.ps.dxil.empty()) {
        throw UnimplementedGpuFeature("DXIL shader translation");
    }
    if (desc.vs.msl.empty() || desc.vs.entryPoint.empty()) {
        throw GpuError("pipeline without a vertex shader");
    }
    if (desc.rtvFormats.size() > kMaxRenderTargets) {
        throw GpuError("more than 8 render targets");
    }
    for (const InputElement& element : desc.inputLayout) {
        if (element.inputSlot >= kMaxVertexBuffers) {
            throw UnimplementedGpuFeature("vertex buffer slots above 14");
        }
    }
    if (desc.dsvFormat != Format::Unknown && desc.dsvFormat != Format::D32_Float) {
        throw UnimplementedGpuFeature("depth formats other than D32_FLOAT");
    }
    if (desc.depthEnable && desc.dsvFormat == Format::Unknown) {
        throw GpuError("depth test enabled without a depth format");
    }
}

} // namespace macx::gpu
