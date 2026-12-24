#include "gpu_dx12_metal/test_scene.hpp"

#include <cmath>
#include <cstring>

namespace macx::gpu {
namespace {

constexpr const char* kShader = R"(
#include <metal_stdlib>
using namespace metal;
struct Constants { float cosine, sine, halfSize, depth, aspect, brightness; };
struct TextureEntry { ulong address; texture2d<float> image; ulong metadata; };
struct SamplerEntry { sampler state; ulong textureId; ulong metadata; };
struct VertexIn { float2 position [[attribute(0)]]; float2 uv [[attribute(1)]]; };
struct Varyings { float4 position [[position]]; float2 uv; };

vertex Varyings sceneVertex(VertexIn in [[stage_in]], constant Constants& c [[buffer(0)]]) {
    const float2 p = in.position * c.halfSize;
    const float2 turned = float2(p.x * c.cosine - p.y * c.sine, p.x * c.sine + p.y * c.cosine);
    return {float4(turned.x / c.aspect, turned.y, c.depth, 1), in.uv};
}
fragment float4 sceneFragment(Varyings in [[stage_in]], constant Constants& c [[buffer(0)]],
                              constant TextureEntry* textures [[buffer(1)]],
                              constant SamplerEntry* samplers [[buffer(2)]]) {
    return float4(textures[0].image.sample(samplers[0].state, in.uv).rgb * c.brightness, 1);
}
)";

struct Vertex {
    float x, y, u, v;
};
constexpr Vertex kVertices[4] = {{-1, 1, 0, 0}, {1, 1, 1, 0}, {1, -1, 1, 1}, {-1, -1, 0, 1}};
constexpr uint16_t kIndices[6] = {0, 1, 2, 0, 2, 3}; // Clockwise: front-facing by default.
constexpr uint8_t kTexels[2][8] = {{255, 0, 0, 255, 0, 255, 0, 255},      // Red, green
                                   {0, 0, 255, 255, 255, 255, 255, 255}}; // Blue, white
constexpr uint32_t kRowPitch = 256;

struct Constants {
    float cosine, sine, halfSize, depth, aspect, brightness;
};
constexpr uint32_t kConstantCount = sizeof(Constants) / 4;

} // namespace

TestScene::TestScene(Device& device, Format targetFormat, uint32_t width, uint32_t height)
    : width_(width), height_(height) {
    geometry_ = device.createResource(
        HeapType::Upload, ResourceDesc::buffer(sizeof(kVertices) + sizeof(kIndices)),
        ResourceState::GenericRead);
    auto* bytes = static_cast<uint8_t*>(geometry_->map());
    std::memcpy(bytes, kVertices, sizeof(kVertices));
    std::memcpy(bytes + sizeof(kVertices), kIndices, sizeof(kIndices));

    textureUpload_ = device.createResource(HeapType::Upload, ResourceDesc::buffer(kRowPitch * 2),
                                           ResourceState::GenericRead);
    auto* texels = static_cast<uint8_t*>(textureUpload_->map());
    std::memcpy(texels, kTexels[0], sizeof(kTexels[0]));
    std::memcpy(texels + kRowPitch, kTexels[1], sizeof(kTexels[1]));
    texture_ = device.createResource(HeapType::Default,
                                     ResourceDesc::texture2D(Format::R8G8B8A8_Unorm, 2, 2),
                                     ResourceState::CopyDest);
    depth_ = device.createResource(HeapType::Default,
                                   ResourceDesc::texture2D(Format::D32_Float, width, height,
                                                           resource_flag::kAllowDepthStencil),
                                   ResourceState::DepthWrite);

    textures_ = device.createDescriptorHeap(DescriptorHeapType::CbvSrvUav, 1, true);
    textures_->createTextureView(0, texture_);
    samplers_ = device.createDescriptorHeap(DescriptorHeapType::Sampler, 1, true);
    SamplerDesc nearest;
    nearest.filter = 0;
    samplers_->createSampler(0, nearest);
    dsv_ = device.createDescriptorHeap(DescriptorHeapType::Dsv, 1, false);
    dsv_->createDepthStencilView(0, depth_);

    using Type = RootParameter::Type;
    rootSignature_ = std::make_shared<RootSignature>(
        RootSignatureDesc{{Type::Constants, kConstantCount},
                          {Type::DescriptorTable, 1, DescriptorHeapType::CbvSrvUav},
                          {Type::DescriptorTable, 1, DescriptorHeapType::Sampler}});

    GraphicsPipelineDesc pipeline;
    pipeline.vs = {kShader, "sceneVertex", {}};
    pipeline.ps = {kShader, "sceneFragment", {}};
    pipeline.inputLayout = {{Format::R32G32_Float, 0, 0}, {Format::R32G32_Float, 0, 8}};
    pipeline.depthEnable = true;
    pipeline.rtvFormats = {targetFormat};
    pipeline.dsvFormat = Format::D32_Float;
    pipeline_ = device.createGraphicsPipeline(pipeline, rootSignature_);
}

void TestScene::record(CommandList& list, const DescriptorHeap& rtvHeap, uint32_t rtv,
                       float angle) {
    if (!uploaded_) {
        list.copyBufferToTexture(texture_, 0, textureUpload_, {0, kRowPitch});
        list.resourceBarrier(texture_, ResourceState::CopyDest,
                             ResourceState::PixelShaderResource);
        uploaded_ = true;
    }
    list.setGraphicsRootSignature(rootSignature_);
    list.setPipelineState(pipeline_);
    list.setGraphicsRootDescriptorTable(1, textures_, 0);
    list.setGraphicsRootDescriptorTable(2, samplers_, 0);
    list.omSetRenderTargets(&rtvHeap, rtv, 1, dsv_.get(), 0);
    list.clearRenderTargetView(rtvHeap, rtv, kClearColor);
    list.clearDepthStencilView(*dsv_, 0, 1.0f);
    list.rsSetViewport({0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1});
    list.rsSetScissorRect({0, 0, static_cast<int32_t>(width_), static_cast<int32_t>(height_)});
    list.iaSetPrimitiveTopology(PrimitiveTopology::TriangleList);
    const uint64_t address = geometry_->gpuAddress();
    list.iaSetVertexBuffer(0, {address, sizeof(kVertices), sizeof(Vertex)});
    list.iaSetIndexBuffer({address + sizeof(kVertices), sizeof(kIndices), Format::R16_Uint});

    drawSquare(list, angle, 0.5f, 0.25f, 1.0f);
    drawSquare(list, 0, 0.75f, 0.75f, 0.25f); // Farther, so hidden where they overlap.
}

void TestScene::drawSquare(CommandList& list, float angle, float halfSize, float depth,
                           float brightness) {
    const Constants constants{std::cos(angle), std::sin(angle), halfSize, depth,
                              static_cast<float>(width_) / static_cast<float>(height_),
                              brightness};
    std::array<uint32_t, kConstantCount> words;
    std::memcpy(words.data(), &constants, sizeof(constants));
    list.setGraphicsRoot32BitConstants(0, words);
    list.drawIndexedInstanced(6, 1, 0, 0, 0);
}

} // namespace macx::gpu
