// Command list recording: how Direct3D 12 command streams become Metal-shaped passes.
#include "gpu_dx12_metal/command_list.hpp"
#include "tests/check.hpp"

#include <vector>

using namespace macx::gpu;

namespace {

class HostResource final : public Resource {
public:
    HostResource(HeapType heap, const ResourceDesc& desc, uint64_t address)
        : Resource(heap, desc, ResourceState::Common), address_(address) {}
    uint64_t gpuAddress() const override { return address_; }
    void* map() override { throw GpuError("not mappable"); }

private:
    uint64_t address_;
};

class RecordingHeap final : public DescriptorHeap {
public:
    using DescriptorHeap::DescriptorHeap;
    std::vector<uint32_t> updates;

private:
    void updated(uint32_t index, const Descriptor&) override { updates.push_back(index); }
};

ResourcePtr texture(Format format, uint32_t flags, uint32_t size = 64) {
    return std::make_shared<HostResource>(
        HeapType::Default, ResourceDesc::texture2D(format, size, size, flags), 0);
}
ResourcePtr buffer(uint64_t size, uint64_t address = 0x10000) {
    return std::make_shared<HostResource>(HeapType::Upload, ResourceDesc::buffer(size), address);
}

constexpr std::array<float, 4> kRed = {1, 0, 0, 1};
constexpr std::array<float, 4> kBlue = {0, 0, 1, 1};

struct Fixture {
    ResourcePtr color = texture(Format::B8G8R8A8_Unorm, resource_flag::kAllowRenderTarget);
    ResourcePtr other = texture(Format::B8G8R8A8_Unorm, resource_flag::kAllowRenderTarget);
    ResourcePtr depth = texture(Format::D32_Float, resource_flag::kAllowDepthStencil);
    RecordingHeap rtvs{DescriptorHeapType::Rtv, 2, false};
    RecordingHeap dsvs{DescriptorHeapType::Dsv, 1, false};
    RootSignaturePtr rootSignature = std::make_shared<RootSignature>(
        RootSignatureDesc{{RootParameter::Type::Constants, 4}});
    PipelineStatePtr pipeline;
    CommandList list;

    Fixture() {
        rtvs.createRenderTargetView(0, color);
        rtvs.createRenderTargetView(1, other);
        dsvs.createDepthStencilView(0, depth);
        GraphicsPipelineDesc desc;
        desc.rtvFormats = {Format::B8G8R8A8_Unorm};
        desc.dsvFormat = Format::D32_Float;
        pipeline = std::make_shared<PipelineState>(desc, rootSignature);
        bind();
    }
    void bind() {
        list.setGraphicsRootSignature(rootSignature);
        list.setPipelineState(pipeline);
        list.setGraphicsRoot32BitConstants(0, std::array<uint32_t, 4>{1, 2, 3, 4});
        list.rsSetViewport({0, 0, 64, 64, 0, 1});
        list.rsSetScissorRect({0, 0, 64, 64});
        list.iaSetPrimitiveTopology(PrimitiveTopology::TriangleList);
        list.omSetRenderTargets(&rtvs, 0, 1, &dsvs, 0);
    }
    std::vector<Pass> finish() {
        list.close();
        return *list.passes();
    }
};

const RenderPass& render(const Pass& pass) { return std::get<RenderPass>(pass); }

void testClearsBecomeLoadActions() {
    Fixture f;
    f.list.clearRenderTargetView(f.rtvs, 0, kRed);
    f.list.clearDepthStencilView(f.dsvs, 0, 0.5f);
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.drawInstanced(3, 1, 3, 0);
    auto passes = f.finish();
    CHECK(passes.size() == 1);
    CHECK(render(passes[0]).draws.size() == 2);
    CHECK(render(passes[0]).colors[0].clear == kRed);
    CHECK(render(passes[0]).depth->clear == 0.5f);

    // Drawing without a clear keeps the contents.
    Fixture keep;
    keep.list.drawInstanced(3, 1, 0, 0);
    passes = keep.finish();
    CHECK(passes.size() == 1 && !render(passes[0]).colors[0].clear);

    // A clear between draws starts a new pass; the last of repeated clears wins.
    Fixture split;
    split.list.drawInstanced(3, 1, 0, 0);
    split.list.clearRenderTargetView(split.rtvs, 0, kRed);
    split.list.clearRenderTargetView(split.rtvs, 0, kBlue);
    split.list.drawInstanced(3, 1, 0, 0);
    passes = split.finish();
    CHECK(passes.size() == 2);
    CHECK(render(passes[1]).colors[0].clear == kBlue && !render(passes[1]).depth->clear);
}

void testUnusedClearsStillHappen() {
    Fixture f; // Only cleared.
    f.list.clearRenderTargetView(f.rtvs, 0, kRed);
    auto passes = f.finish();
    CHECK(passes.size() == 1 && render(passes[0]).draws.empty());
    CHECK(render(passes[0]).colors[0].clear == kRed);

    Fixture g; // A clear of a target the draw does not use comes first.
    g.list.clearRenderTargetView(g.rtvs, 1, kBlue);
    g.list.drawInstanced(3, 1, 0, 0);
    passes = g.finish();
    CHECK(passes.size() == 2);
    CHECK(render(passes[0]).colors[0].resource == g.other && render(passes[0]).draws.empty());
    CHECK(render(passes[1]).colors[0].resource == g.color);

    Fixture h; // A clear is visible to a following copy, and precedes the barrier after it.
    h.list.clearRenderTargetView(h.rtvs, 0, kRed);
    h.list.resourceBarrier(h.color, ResourceState::RenderTarget, ResourceState::CopySource);
    h.list.copyTextureToBuffer(buffer(65536), {0, 256}, h.color, 0);
    passes = h.finish();
    CHECK(passes.size() == 3);
    CHECK(std::holds_alternative<RenderPass>(passes[0]));
    CHECK(std::holds_alternative<ResourceBarrier>(passes[1]));
    CHECK(std::holds_alternative<CopyPass>(passes[2]));
}

void testPassBoundaries() {
    Fixture f;
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.omSetRenderTargets(&f.rtvs, 0, 1, &f.dsvs, 0); // Unchanged: same pass.
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.omSetRenderTargets(&f.rtvs, 1, 1, &f.dsvs, 0);
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.copyBufferRegion(buffer(64), 0, buffer(64), 0, 64);
    f.list.copyBufferRegion(buffer(64), 0, buffer(64), 0, 32);
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.drawInstanced(0, 1, 0, 0); // Empty draws vanish.
    const auto passes = f.finish();
    CHECK(passes.size() == 4);
    CHECK(render(passes[0]).draws.size() == 2);
    CHECK(render(passes[1]).draws.size() == 1);
    CHECK(std::get<CopyPass>(passes[2]).copies.size() == 2);
    CHECK(render(passes[3]).draws.size() == 1);
}

void testStateCapture() {
    Fixture f;
    f.list.drawInstanced(3, 1, 0, 0);
    f.list.setGraphicsRoot32BitConstants(0, std::array<uint32_t, 1>{9}, 2);
    f.list.setGraphicsRootSignature(f.rootSignature); // Same one: arguments survive.
    f.list.drawInstanced(3, 1, 0, 0);
    f.rtvs.createRenderTargetView(0, f.other); // Read at record time, so no effect on the list.
    const auto passes = f.finish();
    const auto& draws = render(passes[0]).draws;
    using Words = std::vector<uint32_t>;
    CHECK((std::get<RootConstants>(draws[0].rootArguments[0]).values == Words{1, 2, 3, 4}));
    CHECK((std::get<RootConstants>(draws[1].rootArguments[0]).values == Words{1, 2, 9, 4}));
    CHECK(render(passes[0]).colors[0].resource == f.color);

    // Submitted passes survive a reset, which also clears all bindings.
    const auto submitted = f.list.passes();
    f.list.reset();
    CHECK(submitted->size() == 1);
    CHECK_THROWS(f.list.drawInstanced(3, 1, 0, 0), GpuError);
}

void testMisuse() {
    Fixture f;
    CHECK_THROWS(f.list.passes(), GpuError);
    CHECK_THROWS(f.list.drawIndexedInstanced(3, 1, 0, 0, 0), GpuError);
    f.list.iaSetIndexBuffer({0x10000, 6, Format::R16_Uint});
    CHECK_THROWS(f.list.drawIndexedInstanced(3, 1, 1, 0, 0), GpuError);
    f.list.drawIndexedInstanced(3, 1, 0, 0, 0);
    f.list.iaSetPrimitiveTopology(PrimitiveTopology::LineList);
    CHECK_THROWS(f.list.drawInstanced(3, 1, 0, 0), GpuError);
    f.list.iaSetPrimitiveTopology(PrimitiveTopology::TriangleStrip);
    f.list.omSetRenderTargets(&f.rtvs, 0, 1); // The pipeline expects depth.
    CHECK_THROWS(f.list.drawInstanced(3, 1, 0, 0), GpuError);
    CHECK_THROWS(f.list.setGraphicsRootBufferView(0, 1), GpuError);
    CHECK_THROWS(f.list.setGraphicsRoot32BitConstants(0, std::array<uint32_t, 2>{}, 3), GpuError);
    CHECK_THROWS(f.list.resourceBarrier(f.color, ResourceState::Common, ResourceState::Common),
                 GpuError);
    const ResourcePtr small = buffer(256 * 63 + 255);
    CHECK_THROWS(f.list.copyTextureToBuffer(small, {0, 256}, f.color, 0), GpuError);
    CHECK_THROWS(f.list.copyTextureToBuffer(buffer(65536), {0, 100}, f.color, 0), GpuError);
    f.list.copyTextureToBuffer(buffer(256 * 64), {0, 256}, f.color, 0); // Exactly fits.
    f.list.close();
    CHECK_THROWS(f.list.close(), GpuError);
}

void testDescriptorsAndRootSignatures() {
    RecordingHeap heap(DescriptorHeapType::CbvSrvUav, 4, true);
    const ResourcePtr srgb = texture(Format::R8G8B8A8_Unorm_Srgb, 0);
    heap.createTextureView(2, srgb, Format::R8G8B8A8_Unorm);
    heap.createConstantBufferView(3, buffer(1024), 256, 256);
    CHECK((heap.updates == std::vector<uint32_t>{2, 3}));
    CHECK(heap.at(2).kind == Descriptor::Kind::TextureSrv);
    CHECK_THROWS(heap.createTextureView(4, srgb), GpuError);
    CHECK_THROWS(heap.createTextureView(0, srgb, Format::R32_Float), UnimplementedGpuFeature);
    CHECK_THROWS(heap.createConstantBufferView(0, buffer(1024), 128, 256), GpuError);
    CHECK_THROWS(heap.createBufferView(0, buffer(1024), 1020, 8), GpuError);
    CHECK_THROWS(heap.createRenderTargetView(0, srgb), GpuError);
    CHECK_THROWS(heap.createSampler(0, {}), GpuError);
    CHECK_THROWS(RecordingHeap(DescriptorHeapType::Rtv, 1, true), GpuError);

    using Type = RootParameter::Type;
    CHECK_THROWS(RootSignature({{Type::Constants, 64}, {Type::Cbv}}), GpuError);
    CHECK(RootSignature({{Type::Constants, 62}, {Type::Cbv}}).parameters().size() == 2);

    GraphicsPipelineDesc dxil;
    dxil.vs.dxil = {1};
    CHECK_THROWS(validatePipelineDesc(dxil), UnimplementedGpuFeature);
}

void testAddressMap() {
    GpuAddressMap map;
    HostResource a(HeapType::Upload, ResourceDesc::buffer(0x100), 0x1000);
    HostResource b(HeapType::Upload, ResourceDesc::buffer(0x100), 0x2000);
    map.add(a);
    map.add(b);
    CHECK(map.resolve(0x1080, 0x80).resource == &a);
    CHECK(map.resolve(0x20FF, 1).offset == 0xFF);
    CHECK_THROWS(map.resolve(0x1080, 0x81), GpuError);
    CHECK_THROWS(map.resolve(0x1100, 1), GpuError);
    CHECK_THROWS(map.resolve(0xFFF, 1), GpuError);
    map.remove(a);
    CHECK_THROWS(map.resolve(0x1000, 1), GpuError);
}

} // namespace

int main() {
    testClearsBecomeLoadActions();
    testUnusedClearsStillHappen();
    testPassBoundaries();
    testStateCapture();
    testMisuse();
    testDescriptorsAndRootSignatures();
    testAddressMap();
    return macx::test::testResult();
}
