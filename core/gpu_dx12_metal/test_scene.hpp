// A host-side scene that exercises the graphics layer end to end: texture upload, vertex and index
// buffers, root constants, descriptor tables, depth testing. It is a self-test, run by the test
// suite and the app's Debug menu. It does not involve the guest.
#pragma once

#include "gpu_dx12_metal/command_list.hpp"

namespace macx::gpu {

class TestScene {
public:
    static constexpr std::array<float, 4> kClearColor = {0.2f, 0.4f, 0.6f, 1.0f};

    TestScene(Device& device, Format targetFormat, uint32_t width, uint32_t height);

    // Records one frame into an open list: a textured square turned by `angle` radians in front of
    // a larger, darker one that stays still. The target must be in RENDER_TARGET state.
    void record(CommandList& list, const DescriptorHeap& rtvHeap, uint32_t rtv, float angle);

private:
    void drawSquare(CommandList& list, float angle, float halfSize, float depth, float brightness);

    uint32_t width_;
    uint32_t height_;
    ResourcePtr geometry_; // Four vertices, then six 16-bit indices.
    ResourcePtr texture_;
    ResourcePtr textureUpload_;
    ResourcePtr depth_;
    DescriptorHeapPtr textures_;
    DescriptorHeapPtr samplers_;
    DescriptorHeapPtr dsv_;
    RootSignaturePtr rootSignature_;
    PipelineStatePtr pipeline_;
    bool uploaded_ = false;
};

} // namespace macx::gpu
