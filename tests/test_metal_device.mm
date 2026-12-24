// The graphics layer and the guest Direct3D 12 interfaces on the real GPU, checked by reading back
// pixels. Without descriptor tables, the parts that need them are reported and left out.
#include "common/log.hpp"
#include "gpu_dx12_metal/test_scene.hpp"
#include "tests/check.hpp"
#include "tests/d3d12_guest_suite.hpp"
#include "tests/dxgi_guest_suite.hpp"
#include "tests/recording_layer.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>

using namespace macx;
using namespace macx::gpu;

namespace {

constexpr uint32_t kSize = 64;
constexpr uint32_t kRowPitch = 256;
constexpr int kSkipped = 77; // ctest's SKIP_RETURN_CODE for this test.

std::atomic<int> problems{0};

struct Harness {
    Device& device;
    std::unique_ptr<CommandQueue> queue = device.createCommandQueue();
    std::unique_ptr<Fence> fence = device.createFence(0);
    ResourcePtr readback = device.createResource(
        HeapType::Readback, ResourceDesc::buffer(kRowPitch * kSize), ResourceState::CopyDest);
    uint64_t submitted = 0;

    explicit Harness(Device& d) : device(d) {}

    void run(CommandList& list) {
        list.close();
        queue->execute(list);
        queue->signal(*fence, ++submitted);
        CHECK(fence->wait(submitted, 10000));
        CHECK(fence->completedValue() == submitted);
    }
    bool pixelIs(uint32_t x, uint32_t y, int r, int g, int b) const {
        const auto* p = static_cast<const uint8_t*>(readback->map()) + y * kRowPitch + x * 4;
        const bool matches = std::abs(p[0] - r) <= 1 && std::abs(p[1] - g) <= 1 &&
                             std::abs(p[2] - b) <= 1 && p[3] == 255;
        if (!matches) {
            std::fprintf(stderr, "pixel (%u, %u) is %d %d %d %d, expected %d %d %d\n", x, y, p[0],
                         p[1], p[2], p[3], r, g, b);
        }
        return matches;
    }
};

void testScene(Device& device) {
    Harness h(device);
    const ResourcePtr target = device.createResource(
        HeapType::Default,
        ResourceDesc::texture2D(Format::R8G8B8A8_Unorm, kSize, kSize,
                                resource_flag::kAllowRenderTarget),
        ResourceState::RenderTarget);
    const auto rtvs = device.createDescriptorHeap(DescriptorHeapType::Rtv, 2, false);
    rtvs->createRenderTargetView(0, target);
    rtvs->createRenderTargetView(1, target, Format::R8G8B8A8_Unorm_Srgb);
    TestScene scene(device, Format::R8G8B8A8_Unorm, kSize, kSize);

    CommandList list;
    scene.record(list, *rtvs, 0, 0);
    list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource);
    list.copyTextureToBuffer(h.readback, {0, kRowPitch}, target, 0);
    h.run(list);
    CHECK(target->state() == ResourceState::CopySource);
    CHECK(h.pixelIs(1, 1, 51, 102, 153)); // Clear color
    CHECK(h.pixelIs(24, 24, 255, 0, 0));  // The near square's four texels, unhidden by the
    CHECK(h.pixelIs(40, 24, 0, 255, 0));  // far square drawn after it.
    CHECK(h.pixelIs(24, 40, 0, 0, 255));
    CHECK(h.pixelIs(40, 40, 255, 255, 255));
    CHECK(h.pixelIs(11, 24, 64, 0, 0));   // The far square's visible border.
    CHECK(h.pixelIs(52, 40, 64, 64, 64));

    // A quarter turn moves the top-left texel to the bottom left. The texture is already uploaded.
    list.reset();
    list.resourceBarrier(target, ResourceState::CopySource, ResourceState::RenderTarget);
    scene.record(list, *rtvs, 0, std::acos(-1.0f) / 2);
    list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource);
    list.copyTextureToBuffer(h.readback, {0, kRowPitch}, target, 0);
    h.run(list);
    CHECK(h.pixelIs(24, 40, 255, 0, 0));
    CHECK(h.pixelIs(24, 24, 0, 255, 0));

    // Clearing through an sRGB view of a UNORM texture encodes the color.
    list.reset();
    list.resourceBarrier(target, ResourceState::CopySource, ResourceState::RenderTarget);
    list.clearRenderTargetView(*rtvs, 1, {0.5f, 0, 1, 1});
    list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource);
    list.copyTextureToBuffer(h.readback, {0, kRowPitch}, target, 0);
    h.run(list);
    CHECK(h.pixelIs(5, 5, 188, 0, 255));
}

void testBuffers(Device& device) {
    Harness h(device);
    const ResourcePtr upload = device.createResource(
        HeapType::Upload, ResourceDesc::buffer(64), ResourceState::GenericRead);
    const ResourcePtr local = device.createResource(HeapType::Default, ResourceDesc::buffer(64),
                                                    ResourceState::Common);
    CHECK_THROWS(local->map(), GpuError);
    CHECK(upload->gpuAddress() != 0 && upload->gpuAddress() != local->gpuAddress());
    static_cast<uint32_t*>(upload->map())[3] = 0xCAFEF00D;
    CommandList list;
    list.copyBufferRegion(local, 4, upload, 12, 4);
    list.copyBufferRegion(h.readback, 0, local, 4, 4);
    h.run(list);
    CHECK(static_cast<const uint32_t*>(h.readback->map())[0] == 0xCAFEF00D);
}

// Clears, mip levels and copies in both directions: everything but draws.
void testClears(Device& device) {
    Harness h(device);
    const ResourcePtr target = device.createResource(
        HeapType::Default,
        ResourceDesc::texture2D(Format::R8G8B8A8_Unorm, kSize, kSize,
                                resource_flag::kAllowRenderTarget),
        ResourceState::RenderTarget);
    const auto rtvs = device.createDescriptorHeap(DescriptorHeapType::Rtv, 2, false);
    rtvs->createRenderTargetView(0, target);
    rtvs->createRenderTargetView(1, target, Format::R8G8B8A8_Unorm_Srgb);
    CommandList list;
    for (const uint32_t rtv : {0u, 1u}) {
        list.clearRenderTargetView(*rtvs, rtv, {0.5f, 0, 1, 1});
        list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource);
        list.copyTextureToBuffer(h.readback, {0, kRowPitch}, target, 0);
        list.resourceBarrier(target, ResourceState::CopySource, ResourceState::RenderTarget);
        h.run(list);
        CHECK(h.pixelIs(5, 5, rtv == 0 ? 128 : 188, 0, 255)); // An sRGB view encodes the color.
        list.reset();
    }

    const ResourcePtr upload = device.createResource(
        HeapType::Upload, ResourceDesc::buffer(kRowPitch * kSize), ResourceState::GenericRead);
    auto* texels = static_cast<uint8_t*>(upload->map());
    for (uint32_t i = 0; i < kRowPitch * kSize; ++i) {
        texels[i] = i % 4 == 3 ? 255 : static_cast<uint8_t>(i / 4 + i / kRowPitch);
    }
    list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::CopyDest);
    list.copyBufferToTexture(target, 0, upload, {0, kRowPitch});
    list.resourceBarrier(target, ResourceState::CopyDest, ResourceState::CopySource);
    list.copyTextureToBuffer(h.readback, {0, kRowPitch}, target, 0);
    h.run(list);
    CHECK(std::memcmp(h.readback->map(), texels, kRowPitch * kSize) == 0);
}

void testErrors(Device& device) {
    const auto rootSignature = std::make_shared<RootSignature>(RootSignatureDesc{});
    GraphicsPipelineDesc desc;
    desc.vs = {"this is not Metal", "main0", {}};
    CHECK_THROWS(device.createGraphicsPipeline(desc, rootSignature), GpuError);
    const auto queue = device.createCommandQueue();
    CommandList open;
    CHECK_THROWS(queue->execute(open), GpuError);
}

void testSwapChain(Device& device) {
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(320, 200);
    const auto queue = device.createCommandQueue();
    const auto swapChain =
        device.createSwapChain(*queue, (__bridge void*)layer,
                               {.width = kSize, .height = kSize, .bufferCount = 3});
    const auto rtvs = device.createDescriptorHeap(DescriptorHeapType::Rtv, 3, false);
    std::optional<TestScene> scene;
    if (device.supportsDescriptorTables()) {
        scene.emplace(device, Format::R8G8B8A8_Unorm, kSize, kSize);
    }
    CommandList list;
    int shown = 0;
    for (uint32_t frame = 0; frame < 6; ++frame) {
        const uint32_t index = swapChain->currentBackBufferIndex();
        CHECK(index == frame % 3);
        const ResourcePtr& target = swapChain->backBuffer(index);
        rtvs->createRenderTargetView(index, target);
        list.reset();
        list.resourceBarrier(target, ResourceState::Common, ResourceState::RenderTarget);
        if (scene) {
            scene->record(list, *rtvs, index, 0.1f * static_cast<float>(frame));
        } else {
            list.clearRenderTargetView(*rtvs, index, TestScene::kClearColor);
        }
        list.resourceBarrier(target, ResourceState::RenderTarget, ResourceState::Common);
        list.close();
        queue->execute(list);
        shown += swapChain->present(true) ? 1 : 0;
    }
    std::printf("swap chain: %d of 6 frames presented\n", shown);
    CHECK(shown > 0);
    const auto fence = device.createFence(0);
    queue->signal(*fence, 1);
    CHECK(fence->wait(1, 10000));
}

// Guest swap chains, checked by reading what the layer showed.
void testGuestSwapChain(const std::shared_ptr<Device>& device) {
    // Wider than the guest's 320x180 window, so 22 pixels stay black on the left and right.
    constexpr uint32_t kLayerWidth = 400;
    constexpr uint32_t kLayerHeight = 200;
    MXRecordingLayer* layer = [MXRecordingLayer layer];
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO; // To read it back.
    layer.drawableSize = CGSizeMake(kLayerWidth, kLayerHeight);
    const auto openSurface = [layer](uint32_t, uint32_t) {
        return std::shared_ptr<void>((__bridge void*)layer, [](void*) {}); // Outlives the suite.
    };
    int shown = 0;
    test::DxgiGuestSuite suite(device, openSurface, [&](const std::array<float, 4>& color) {
        ++shown;
        const std::vector<uint8_t> pixels = MXReadBack(layer.lastDrawable.texture);
        const auto is = [&](uint32_t x, uint32_t y, const std::array<float, 4>& expected) {
            const uint8_t* bgra = pixels.data() + (size_t{y} * kLayerWidth + x) * 4;
            const bool matches = bgra[0] == std::lround(expected[2] * 255) &&
                                 bgra[1] == std::lround(expected[1] * 255) &&
                                 bgra[2] == std::lround(expected[0] * 255) && bgra[3] == 255;
            if (!matches) {
                std::fprintf(stderr, "frame %d: pixel (%u, %u) is BGRA %d %d %d %d\n", shown, x, y,
                             bgra[0], bgra[1], bgra[2], bgra[3]);
            }
            return matches;
        };
        CHECK(pixels.size() == size_t{kLayerWidth} * kLayerHeight * 4);
        CHECK(is(kLayerWidth / 2, kLayerHeight / 2, color));
        CHECK(is(25, 2, color) && is(374, 197, color)); // Fills the window, whatever its size.
        CHECK(is(19, 100, {0, 0, 0, 1}) && is(380, 100, {0, 0, 0, 1}));
    });
    suite.run();
    std::printf("guest swap chain: %d frames read back from the layer\n", shown);
    CHECK(shown == 7);
}

} // namespace

int main() {
    @autoreleasepool {
        setLogSink([](LogChannel channel, LogLevel level, std::string_view text) {
            if (level >= LogLevel::Warning) {
                ++problems;
                std::fprintf(stderr, "[%s] %.*s\n", toString(channel),
                             static_cast<int>(text.size()), text.data());
            }
        });
        std::shared_ptr<Device> device;
        try {
            device = createMetalDevice();
        } catch (const GpuError& error) {
            std::printf("skipped: %s\n", error.what());
            return kSkipped;
        }
        const auto metal = (__bridge id<MTLDevice>)device->nativeDevice();
        const bool tables = device->supportsDescriptorTables();
        std::printf("Metal device: %s (Metal 3: %s, Apple 7: %s, descriptor tables: %s)\n",
                    device->name().c_str(),
                    [metal supportsFamily:MTLGPUFamilyMetal3] ? "yes" : "no",
                    [metal supportsFamily:MTLGPUFamilyApple7] ? "yes" : "no",
                    tables ? "yes" : "no");
        testClears(*device);
        testBuffers(*device);
        testErrors(*device);
        testSwapChain(*device);
        if (tables) {
            testScene(*device);
        } else {
            std::printf("NOT RUN: testScene needs descriptor tables\n");
        }
        CHECK(problems == 0); // No barrier mismatches or failed command buffers.

        // The suite provokes errors on purpose, so it is not held to that.
        test::D3D12GuestSuite suite(device);
        suite.run();
        suite.testDraw(true);
        testGuestSwapChain(device);
    }
    return test::testResult();
}
