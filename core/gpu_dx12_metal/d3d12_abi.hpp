// Direct3D 12 structures exactly as x64 guests lay them out, written from the public API
// documentation. Pointers are guest addresses, and enumerations and BOOLs are plain uint32_t since
// the guest may store anything in them.
#pragma once

#include "common/guest_memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace macx::gpu::abi {

struct HeapProperties {
    uint32_t type, cpuPageProperty, memoryPoolPreference, creationNodeMask, visibleNodeMask;
};
struct SampleDesc {
    uint32_t count, quality;
};
struct ResourceDesc {
    uint32_t dimension, padding;
    uint64_t alignment, width;
    uint32_t height;
    uint16_t depthOrArraySize, mipLevels;
    uint32_t format;
    SampleDesc sample;
    uint32_t layout, flags, padding2;
};
struct CommandQueueDesc {
    uint32_t type;
    int32_t priority;
    uint32_t flags, nodeMask;
};
struct DescriptorHeapDesc {
    uint32_t type, count, flags, nodeMask;
};

struct ConstantBufferViewDesc {
    uint64_t bufferLocation;
    uint32_t size, padding;
};
struct BufferSrv {
    uint64_t firstElement;
    uint32_t elementCount, structureStride, flags, padding;
};
struct Texture2DSrv {
    uint32_t mostDetailedMip, mipLevels, planeSlice;
    float minLodClamp;
};
struct ShaderResourceViewDesc {
    uint32_t format, dimension, componentMapping, padding;
    union {
        BufferSrv buffer;
        Texture2DSrv texture2D;
    };
};
struct RenderTargetViewDesc {
    uint32_t format, dimension, mipSlice, planeSlice;
    uint64_t unusedByTexture2D;
};
struct DepthStencilViewDesc {
    uint32_t format, dimension, flags, mipSlice, unusedByTexture2D[2];
};
struct SamplerDesc {
    uint32_t filter, addressU, addressV, addressW;
    float mipLodBias;
    uint32_t maxAnisotropy, comparison;
    std::array<float, 4> borderColor;
    float minLod, maxLod;
};

struct ResourceBarrier {
    uint32_t type, flags;
    GuestAddr resource; // Of a transition, as are the rest.
    uint32_t subresource, stateBefore, stateAfter, padding;
};
struct SubresourceFootprint {
    uint32_t format, width, height, depth, rowPitch;
};
struct PlacedFootprint {
    uint64_t offset;
    SubresourceFootprint footprint;
    uint32_t padding;
};
struct TextureCopyLocation {
    GuestAddr resource;
    uint32_t type, padding;
    union {
        PlacedFootprint placed;
        uint32_t subresource;
    };
};

struct ShaderBytecode {
    GuestAddr data;
    uint64_t size;
};
struct StreamOutputDesc {
    GuestAddr declaration;
    uint32_t entryCount, padding;
    GuestAddr bufferStrides;
    uint32_t strideCount, rasterizedStream;
};
struct RenderTargetBlendDesc {
    uint32_t blendEnable, logicOpEnable, srcBlend, destBlend, blendOp, srcBlendAlpha,
        destBlendAlpha, blendOpAlpha, logicOp;
    uint8_t writeMask, padding[3];
};
struct BlendDesc {
    uint32_t alphaToCoverageEnable, independentBlendEnable;
    std::array<RenderTargetBlendDesc, 8> renderTargets;
};
struct RasterizerDesc {
    uint32_t fillMode, cullMode, frontCounterClockwise;
    int32_t depthBias;
    float depthBiasClamp, slopeScaledDepthBias;
    uint32_t depthClipEnable, multisampleEnable, antialiasedLineEnable, forcedSampleCount,
        conservativeRaster;
};
struct StencilOpDesc {
    uint32_t failOp, depthFailOp, passOp, func;
};
struct DepthStencilDesc {
    uint32_t depthEnable, depthWriteMask, depthFunc, stencilEnable;
    uint8_t stencilReadMask, stencilWriteMask, padding[2];
    StencilOpDesc frontFace, backFace;
};
struct InputElementDesc {
    GuestAddr semanticName;
    uint32_t semanticIndex, format, inputSlot, alignedByteOffset, inputSlotClass,
        instanceStepRate;
};
struct InputLayoutDesc {
    GuestAddr elements;
    uint32_t count, padding;
};
struct GraphicsPipelineStateDesc {
    GuestAddr rootSignature;
    ShaderBytecode vs, ps, ds, hs, gs;
    StreamOutputDesc streamOutput;
    BlendDesc blend;
    uint32_t sampleMask;
    RasterizerDesc rasterizer;
    DepthStencilDesc depthStencil;
    uint32_t padding;
    InputLayoutDesc inputLayout;
    uint32_t indexBufferStripCutValue, primitiveTopologyType, renderTargetCount;
    std::array<uint32_t, 8> rtvFormats;
    uint32_t dsvFormat;
    SampleDesc sample;
    uint32_t nodeMask, padding2;
    ShaderBytecode cachedPso;
    uint32_t flags, padding3;
};

// Measured with the public headers compiled for the Windows x64 ABI.
static_assert(sizeof(HeapProperties) == 20 && sizeof(CommandQueueDesc) == 16 &&
              sizeof(DescriptorHeapDesc) == 16);
static_assert(sizeof(ResourceDesc) == 56 && offsetof(ResourceDesc, width) == 16 &&
              offsetof(ResourceDesc, format) == 32 && offsetof(ResourceDesc, flags) == 48);
static_assert(sizeof(ConstantBufferViewDesc) == 16 && sizeof(SamplerDesc) == 52 &&
              offsetof(SamplerDesc, minLod) == 44);
static_assert(sizeof(ShaderResourceViewDesc) == 40 &&
              offsetof(ShaderResourceViewDesc, buffer) == 16);
static_assert(sizeof(RenderTargetViewDesc) == 24 && offsetof(RenderTargetViewDesc, mipSlice) == 8);
static_assert(sizeof(DepthStencilViewDesc) == 24 &&
              offsetof(DepthStencilViewDesc, mipSlice) == 12);
static_assert(sizeof(ResourceBarrier) == 32 && offsetof(ResourceBarrier, resource) == 8);
static_assert(sizeof(PlacedFootprint) == 32 && sizeof(TextureCopyLocation) == 48 &&
              offsetof(TextureCopyLocation, placed) == 16);
static_assert(sizeof(StreamOutputDesc) == 32 && sizeof(RenderTargetBlendDesc) == 40 &&
              sizeof(RasterizerDesc) == 44 && sizeof(DepthStencilDesc) == 52 &&
              sizeof(InputElementDesc) == 32);
static_assert(sizeof(GraphicsPipelineStateDesc) == 656 &&
              offsetof(GraphicsPipelineStateDesc, ps) == 24 &&
              offsetof(GraphicsPipelineStateDesc, streamOutput) == 88 &&
              offsetof(GraphicsPipelineStateDesc, blend) == 120 &&
              offsetof(GraphicsPipelineStateDesc, sampleMask) == 448 &&
              offsetof(GraphicsPipelineStateDesc, rasterizer) == 452 &&
              offsetof(GraphicsPipelineStateDesc, depthStencil) == 496 &&
              offsetof(GraphicsPipelineStateDesc, inputLayout) == 552 &&
              offsetof(GraphicsPipelineStateDesc, primitiveTopologyType) == 572 &&
              offsetof(GraphicsPipelineStateDesc, rtvFormats) == 580 &&
              offsetof(GraphicsPipelineStateDesc, sample) == 616 &&
              offsetof(GraphicsPipelineStateDesc, cachedPso) == 632 &&
              offsetof(GraphicsPipelineStateDesc, flags) == 648);

} // namespace macx::gpu::abi
