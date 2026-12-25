// Drives Direct3D 12 through its guest COM interfaces, on any device. Every call goes through the
// interpreter and a guest vtable; memory is only touched through guest addresses.
#pragma once

#include "gpu_dx12_metal/command_list.hpp"
#include "gpu_dx12_metal/d3d12_abi.hpp"
#include "gpu_dx12_metal/d3d12_com.hpp"
#include "os_hle/com.hpp"
#include "tests/check.hpp"
#include "tests/container_builder.hpp"
#include "tests/guest_caller.hpp"
#include "tests/image_builder.hpp"

#include <array>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macx::test {

namespace abi = gpu::abi;
using os::Guid;
using os::makeGuid;
using os::UnimplementedSyscallException;

inline constexpr uint32_t kInvalidArg = os::hresult::kInvalidArg;
inline constexpr uint32_t kFail = os::hresult::kFail;

inline constexpr Guid kIidResource =
    makeGuid(0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad});
inline constexpr Guid kIidCommandAllocator =
    makeGuid(0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24});
inline constexpr Guid kIidFence =
    makeGuid(0x0a753dcf, 0xc4d8, 0x4b91, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76});
inline constexpr Guid kIidPipelineState =
    makeGuid(0x765a30f3, 0xf624, 0x4c6f, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45});
inline constexpr Guid kIidRootSignature =
    makeGuid(0xc54a6b66, 0x72df, 0x4ee8, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14});
inline constexpr Guid kIidDescriptorHeap =
    makeGuid(0x8efb471d, 0x616c, 0x4f49, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51});
inline constexpr Guid kIidGraphicsCommandList =
    makeGuid(0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55});
inline constexpr Guid kIidCommandQueue =
    makeGuid(0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed});
inline constexpr Guid kIidDevice =
    makeGuid(0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7});

// Vtable positions, from the public d3d12.h.
namespace device_slot {
enum : size_t {
    CreateCommandQueue = 8, CreateCommandAllocator = 9, CreateGraphicsPipelineState = 10,
    CreateComputePipelineState = 11, CreateCommandList = 12, CheckFeatureSupport = 13,
    CreateDescriptorHeap = 14, GetDescriptorHandleIncrementSize = 15, CreateRootSignature = 16,
    CreateConstantBufferView = 17, CreateShaderResourceView = 18, CreateRenderTargetView = 20,
    CreateDepthStencilView = 21, CreateSampler = 22, CopyDescriptorsSimple = 24,
    CreateCommittedResource = 27, CreateFence = 36, GetDeviceRemovedReason = 37,
    GetCopyableFootprints = 38, GetResourceTiling = 42, GetAdapterLuid = 43,
};
}
namespace queue_slot {
enum : size_t { ExecuteCommandLists = 10, Signal = 14, Wait = 15, GetDesc = 18 };
}
namespace list_slot {
enum : size_t {
    Close = 9, Reset = 10, DrawInstanced = 12, CopyBufferRegion = 15, CopyTextureRegion = 16,
    CopyResource = 17, IASetPrimitiveTopology = 20, RSSetViewports = 21, RSSetScissorRects = 22,
    SetPipelineState = 25, ResourceBarrier = 26, SetDescriptorHeaps = 28,
    SetGraphicsRootSignature = 30, SetGraphicsRootDescriptorTable = 32,
    SetGraphicsRoot32BitConstant = 34, SetGraphicsRoot32BitConstants = 36, OMSetRenderTargets = 46,
    ClearDepthStencilView = 47, ClearRenderTargetView = 48, ExecuteIndirect = 59,
};
}

class D3D12GuestSuite {
public:
    explicit D3D12GuestSuite(std::shared_ptr<gpu::Device> device) : device_(std::move(device)) {}

    void run() {
        testCreation();
        testClearAndReadBack();
        testBuffers();
        testLifetimes();
        testFences();
        testRecordingErrors();
        testDeviceRemoval();
        testUnimplemented();
        testPipelineWithoutTranslator();
        if (device_->supportsDescriptorTables()) {
            testDescriptors();
        }
    }

    // Draws a triangle covering the target's left half through a guest pipeline. The pixels are
    // checked if the device rasterizes. The shaders reach it by a translator that only knows them.
    void testDraw(bool rasterizes);

private:
    static constexpr uint32_t kSize = 64;

    struct Guest {
        os::GuestProcess process;
        GuestCaller call{process};
        GuestMemory& memory = process.memory();
        GuestAddr out = call.reserve(8);
        GuestAddr device = 0;
        GuestAddr queue = 0;
        GuestAddr allocator = 0;
        GuestAddr list = 0;
        GuestAddr fence = 0;
        uint64_t submitted = 0;

        Guest(const std::shared_ptr<gpu::Device>& host,
              std::shared_ptr<gpu::IShaderTranslator> translator) {
            gpu::registerD3D12(process, host, std::move(translator));
            CHECK(create(kIidDevice) == 0);
            device = result();
            CHECK(make(device_slot::CreateCommandQueue, {call.put(abi::CommandQueueDesc{})},
                       kIidCommandQueue) == 0);
            queue = result();
            CHECK(make(device_slot::CreateCommandAllocator, {0}, kIidCommandAllocator) == 0);
            allocator = result();
            CHECK(make(device_slot::CreateCommandList, {0, 0, allocator, 0},
                       kIidGraphicsCommandList) == 0);
            list = result();
            CHECK(make(device_slot::CreateFence, {0, 0}, kIidFence) == 0);
            fence = result();
        }

        GuestAddr result() { return memory.read<GuestAddr>(out); }
        uint32_t create(const Guid& iid, uint32_t level = 0xC000) {
            return call.import("d3d12.dll", "D3D12CreateDevice", {0, level, call.put(iid), out});
        }
        // A creation method of the device: its own arguments, then an IID and an out pointer.
        uint32_t make(size_t slot, std::vector<uint64_t> args, const Guid& iid) {
            args.insert(args.begin(), device);
            args.push_back(call.put(iid));
            args.push_back(out);
            args.resize(8);
            return call.hresult(slot, {args[0], args[1], args[2], args[3], args[4], args[5],
                                       args[6], args[7]});
        }
        GuestAddr resource(gpu::HeapType heap, const abi::ResourceDesc& desc,
                           gpu::ResourceState state) {
            abi::HeapProperties properties{};
            properties.type = static_cast<uint32_t>(heap);
            const uint32_t result32 =
                make(device_slot::CreateCommittedResource,
                     {call.put(properties), 0, call.put(desc), static_cast<uint32_t>(state), 0},
                     kIidResource);
            CHECK(result32 == 0);
            return result();
        }
        GuestAddr heap(gpu::DescriptorHeapType type, uint32_t count, bool visible) {
            const abi::DescriptorHeapDesc desc{static_cast<uint32_t>(type), count, visible, 0};
            CHECK(make(device_slot::CreateDescriptorHeap, {call.put(desc)}, kIidDescriptorHeap) ==
                  0);
            return result();
        }
        // The handle getters return through a hidden pointer.
        uint64_t handle(GuestAddr heapObject, bool gpuHandle = false) {
            const GuestAddr hidden = call.reserve(8);
            CHECK(call.method(gpuHandle ? 10 : 9, {heapObject, hidden}) == hidden);
            return memory.read<uint64_t>(hidden);
        }
        GuestAddr map(GuestAddr object) {
            CHECK(call.hresult(8, {object, 0, 0, out}) == 0);
            return result();
        }
        void barrier(GuestAddr object, gpu::ResourceState before, gpu::ResourceState after) {
            abi::ResourceBarrier desc{};
            desc.resource = object;
            desc.subresource = 0xFFFFFFFF;
            desc.stateBefore = static_cast<uint32_t>(before);
            desc.stateAfter = static_cast<uint32_t>(after);
            call.method(list_slot::ResourceBarrier, {list, 1, call.put(desc)});
        }
        void submit() {
            call.method(queue_slot::ExecuteCommandLists, {queue, 1, call.put(list)});
        }
        void closeAndRun() {
            CHECK(call.hresult(list_slot::Close, {list}) == 0);
            submit();
            CHECK(call.hresult(queue_slot::Signal, {queue, fence, ++submitted}) == 0);
            CHECK(call.hresult(9, {fence, submitted, 0}) == 0); // SetEventOnCompletion
            CHECK(call.method(8, {fence}) == submitted);        // GetCompletedValue
            CHECK(call.hresult(device_slot::GetDeviceRemovedReason, {device}) == 0);
        }
        void reopen() {
            CHECK(call.hresult(8, {allocator}) == 0);
            CHECK(call.hresult(list_slot::Reset, {list, allocator, 0}) == 0);
        }

        // Copies mip 0 of a texture in COPY_SOURCE into a readback buffer, laid out as
        // GetCopyableFootprints says, and returns the buffer.
        GuestAddr readBack(GuestAddr texture, const abi::ResourceDesc& desc) {
            const GuestAddr layout = call.reserve(sizeof(abi::PlacedFootprint));
            const GuestAddr sizes = call.reserve(24);
            call.method(device_slot::GetCopyableFootprints,
                        {device, call.put(desc), 0, 1, 0, layout, sizes, sizes + 8, sizes + 16});
            CHECK(memory.read<uint32_t>(sizes) == desc.height);
            CHECK(memory.read<uint64_t>(sizes + 8) == desc.width * 4);
            const GuestAddr buffer =
                resource(gpu::HeapType::Readback, bufferDesc(memory.read<uint64_t>(sizes + 16)),
                         gpu::ResourceState::CopyDest);
            abi::TextureCopyLocation dest{};
            dest.resource = buffer;
            dest.type = 1;
            dest.placed = memory.read<abi::PlacedFootprint>(layout);
            CHECK(dest.placed.footprint.rowPitch == 256);
            abi::TextureCopyLocation source{};
            source.resource = texture;
            call.method(list_slot::CopyTextureRegion,
                        {list, call.put(dest), 0, 0, 0, call.put(source), 0});
            return buffer;
        }
        bool pixelIs(GuestAddr pixels, uint32_t x, uint32_t y, std::array<int, 4> expected) {
            const auto got =
                memory.read<std::array<uint8_t, 4>>(pixels + uint64_t{y} * 256 + x * 4);
            for (size_t i = 0; i < 4; ++i) {
                if (std::abs(got[i] - expected[i]) > 1) {
                    std::fprintf(stderr, "pixel (%u, %u) is %d %d %d %d\n", x, y, got[0], got[1],
                                 got[2], got[3]);
                    return false;
                }
            }
            return true;
        }
    };

    static abi::ResourceDesc bufferDesc(uint64_t size) {
        abi::ResourceDesc desc{};
        desc.dimension = 1;
        desc.width = size;
        desc.height = desc.depthOrArraySize = desc.mipLevels = 1;
        desc.sample.count = 1;
        desc.layout = 1;
        return desc;
    }
    static abi::ResourceDesc textureDesc(gpu::Format format, uint32_t flags) {
        abi::ResourceDesc desc{};
        desc.dimension = 3;
        desc.width = desc.height = kSize;
        desc.depthOrArraySize = desc.mipLevels = 1;
        desc.format = static_cast<uint32_t>(format);
        desc.sample.count = 1;
        desc.flags = flags;
        return desc;
    }
    Guest guest() { return {device_, gpu::makeShaderTranslator()}; }

    // The message of the UnimplementedSyscallException that `body` must raise.
    static std::string boundary(const std::function<void()>& body) {
        try {
            body();
        } catch (const UnimplementedSyscallException& error) {
            return error.function();
        }
        return {};
    }
    static bool contains(const std::string& text, std::string_view part) {
        return text.find(part) != std::string::npos;
    }

    void testCreation() {
        Guest g = guest();
        const GuestAddr iid = g.call.put(kIidDevice);
        const auto create = [&](uint64_t adapter, uint32_t level, GuestAddr wanted, GuestAddr out) {
            return g.call.import("d3d12.dll", "D3D12CreateDevice", {adapter, level, wanted, out});
        };
        CHECK(create(0, 0xB000, iid, 0) == os::hresult::kFalse);
        CHECK(create(0, 0x9100, iid, g.out) == kInvalidArg);
        CHECK(create(0, 0xC100, g.call.put(kIidFence), g.out) == os::hresult::kNoInterface);
        CHECK(g.result() == 0);
        CHECK(create(0x1000, 0xC000, iid, g.out) == kInvalidArg); // Not a DXGI adapter
        CHECK(g.call.import("d3d12.dll", "D3D12GetDebugInterface", {iid, g.out}) == 0x887A002D);

        CHECK(g.call.method(7, {g.device}) == 1); // GetNodeCount
        CHECK(g.call.method(device_slot::GetDescriptorHandleIncrementSize, {g.device, 0}) == 32);
        const GuestAddr version = g.call.put(uint32_t{3});
        CHECK(g.call.hresult(device_slot::CheckFeatureSupport, {g.device, 12, version, 4}) == 0);
        CHECK(g.memory.read<uint32_t>(version) == 2);
        CHECK(g.call.hresult(device_slot::CheckFeatureSupport, {g.device, 12, version, 8}) ==
              kInvalidArg);

        const GuestAddr queueDesc = g.call.reserve(sizeof(abi::CommandQueueDesc));
        CHECK(g.call.method(queue_slot::GetDesc, {g.queue, queueDesc}) == queueDesc);
        CHECK(g.memory.read<uint32_t>(queueDesc) == 0);
        CHECK(g.call.hresult(7, {g.queue, iid, g.out}) == 0 && g.result() == g.device);

        // Upload heaps must start in GENERIC_READ.
        abi::HeapProperties upload{};
        upload.type = 2;
        CHECK(g.make(device_slot::CreateCommittedResource,
                     {g.call.put(upload), 0, g.call.put(bufferDesc(64)), 0, 0},
                     kIidResource) == kInvalidArg);
    }

    void testClearAndReadBack() {
        Guest g = guest();
        const abi::ResourceDesc color = textureDesc(gpu::Format::R8G8B8A8_Unorm, 1);
        const GuestAddr texture =
            g.resource(gpu::HeapType::Default, color, gpu::ResourceState::RenderTarget);
        const GuestAddr depth =
            g.resource(gpu::HeapType::Default, textureDesc(gpu::Format::D32_Float, 2),
                       gpu::ResourceState::DepthWrite);
        const uint64_t rtv = g.handle(g.heap(gpu::DescriptorHeapType::Rtv, 4, false)) + 32;
        const uint64_t dsv = g.handle(g.heap(gpu::DescriptorHeapType::Dsv, 1, false));
        g.call.method(device_slot::CreateRenderTargetView, {g.device, texture, 0, rtv});
        g.call.method(device_slot::CreateDepthStencilView, {g.device, depth, 0, dsv});

        const std::array<float, 4> clear = {0.2f, 0.4f, 0.6f, 1.0f};
        g.call.method(list_slot::OMSetRenderTargets,
                      {g.list, 1, g.call.put(rtv), 1, g.call.put(dsv)});
        g.call.method(list_slot::ClearRenderTargetView, {g.list, rtv, g.call.put(clear), 0, 0});
        g.call.method(list_slot::ClearDepthStencilView, {g.list, dsv, 1, 0.25f, 0, 0, 0});
        g.barrier(texture, gpu::ResourceState::RenderTarget, gpu::ResourceState::CopySource);
        g.barrier(depth, gpu::ResourceState::DepthWrite, gpu::ResourceState::CopySource);
        const GuestAddr colors = g.readBack(texture, color);
        g.closeAndRun();
        const GuestAddr pixels = g.map(colors);
        CHECK(g.pixelIs(pixels, 0, 0, {51, 102, 153, 255}));
        CHECK(g.pixelIs(pixels, kSize - 1, kSize - 1, {51, 102, 153, 255}));
    }

    void testBuffers() {
        Guest g = guest();
        constexpr uint64_t kBytes = 10000; // Not a whole number of pages.
        const GuestAddr upload = g.resource(gpu::HeapType::Upload, bufferDesc(kBytes),
                                            gpu::ResourceState::GenericRead);
        const GuestAddr local = g.resource(gpu::HeapType::Default, bufferDesc(kBytes),
                                           gpu::ResourceState::Common);
        const GuestAddr readback = g.resource(gpu::HeapType::Readback, bufferDesc(kBytes),
                                              gpu::ResourceState::CopyDest);
        const uint64_t address = g.call.method(11, {upload}); // GetGPUVirtualAddress
        CHECK(address != 0 && address != g.call.method(11, {local}));

        const GuestAddr source = g.map(upload);
        CHECK(g.map(upload) == source); // Mapping is stable.
        CHECK(g.call.hresult(8, {local, 0, 0, g.out}) == kInvalidArg);
        for (uint32_t i = 0; i < kBytes / 4; ++i) {
            g.memory.write<uint32_t>(source + i * 4, i * 0x01000193);
        }
        g.call.method(9, {upload, 0, 0}); // Unmap
        g.call.method(list_slot::CopyResource, {g.list, local, upload});
        g.call.method(list_slot::CopyBufferRegion, {g.list, readback, 4, local, 0, kBytes - 4});
        g.closeAndRun();
        const GuestAddr dest = g.map(readback);
        bool same = true;
        for (uint32_t i = 0; i < kBytes / 4 - 1; ++i) {
            same = same && g.memory.read<uint32_t>(dest + 4 + i * 4) == i * 0x01000193;
        }
        CHECK(same);

        const GuestAddr desc = g.call.reserve(sizeof(abi::ResourceDesc));
        CHECK(g.call.method(10, {upload, desc}) == desc);
        CHECK(g.memory.read<abi::ResourceDesc>(desc).width == kBytes);
    }

    void testLifetimes() {
        Guest g = guest();
        const GuestAddr buffer = g.resource(gpu::HeapType::Upload, bufferDesc(4096),
                                            gpu::ResourceState::GenericRead);
        const GuestAddr mapped = g.map(buffer);
        CHECK(g.memory.query(mapped).has_value());
        CHECK(g.call.release(buffer) == 0);
        CHECK(!g.memory.query(mapped).has_value());

        const GuestAddr heap = g.heap(gpu::DescriptorHeapType::Rtv, 1, false);
        const uint64_t handle = g.handle(heap);
        CHECK_THROWS(g.memory.read<uint8_t>(handle), GuestFault); // Not memory
        CHECK(g.call.release(heap) == 0);
        CHECK(!g.memory.query(handle).has_value());

        // Children keep the device alive.
        CHECK(g.call.release(g.device) == 4);
        CHECK(g.call.release(g.queue) == 0 && g.call.release(g.list) == 0);
        CHECK(g.call.release(g.allocator) == 0);
        CHECK(g.call.method(7, {g.device}) == 1);
        CHECK(g.call.release(g.fence) == 0);
        const auto method = g.process.hle().resolve("d3d12.dll", "ID3D12Device::GetDeviceRemovedReason");
        CHECK_THROWS(g.call.call(method, {g.device}), std::runtime_error);
    }

    void testFences() {
        Guest g = guest();
        CHECK(g.call.hresult(10, {g.fence, 5}) == 0); // Signal from the CPU
        CHECK(g.call.method(8, {g.fence}) == 5);
        CHECK(g.call.hresult(9, {g.fence, 5, 0}) == 0);
        CHECK(g.call.hresult(queue_slot::Wait, {g.queue, g.fence, 5}) == 0);
        CHECK(contains(boundary([&] { g.call.hresult(9, {g.fence, 6, 0}); }), "nothing will signal"));
        CHECK(g.call.hresult(9, {g.fence, 5, 0x9999}) == kInvalidArg); // Not an event

        // For the thread's last error, which CreateEvent sets.
        g.process.load(os::PeFile::parse(test::helloImage().build(), "test.exe"));
        // Events, set by the GPU. An auto-reset one is set again by each completion.
        const auto kernel = [&](const char* name,
                                std::initializer_list<test::GuestCaller::Arg> args) {
            return g.call.import("kernel32.dll", name, args);
        };
        constexpr uint32_t kInfinite = 0xFFFFFFFF;
        const uint32_t event = kernel("CreateEventA", {0, 0, 0, 0});
        CHECK(g.call.hresult(9, {g.fence, 3, event}) == 0); // Completed long ago
        CHECK(kernel("WaitForSingleObject", {event, kInfinite}) == 0);
        for (uint64_t value = 6; value < 26; ++value) {
            CHECK(g.call.hresult(queue_slot::Signal, {g.queue, g.fence, value}) == 0);
            CHECK(g.call.hresult(9, {g.fence, value, event}) == 0);
            CHECK(kernel("WaitForSingleObject", {event, kInfinite}) == 0);
            CHECK(g.call.method(8, {g.fence}) == value);
        }
        // Asking before the signal, which does not count as something to wait for.
        CHECK(g.call.hresult(9, {g.fence, 27, event}) == 0);
        CHECK(contains(boundary([&] { kernel("WaitForSingleObject", {event, kInfinite}); }),
                       "nothing will set"));
        CHECK(g.call.hresult(queue_slot::Signal, {g.queue, g.fence, 26}) == 0);
        CHECK(kernel("WaitForSingleObject", {event, 20}) == 0x102); // WAIT_TIMEOUT
        CHECK(g.call.hresult(queue_slot::Signal, {g.queue, g.fence, 27}) == 0);
        CHECK(kernel("WaitForSingleObject", {event, kInfinite}) == 0);
    }

    void testRecordingErrors() {
        Guest g = guest();
        CHECK(g.call.hresult(list_slot::Reset, {g.list, g.allocator, 0}) == kFail); // Still open
        CHECK(g.call.hresult(8, {g.allocator}) == kFail);                           // In use
        CHECK(g.make(device_slot::CreateCommandList, {0, 0, g.allocator, 0},
                     kIidGraphicsCommandList) == kInvalidArg);
        g.call.method(list_slot::DrawInstanced, {g.list, 3, 1, 0, 0}); // Nothing is bound.
        CHECK(g.call.hresult(list_slot::Close, {g.list}) == kFail);
        CHECK(g.call.hresult(list_slot::Close, {g.list}) == kFail);
        g.reopen(); // Clears the error.
        g.closeAndRun();

        g.reopen();
        g.call.method(list_slot::ClearRenderTargetView,
                      {g.list, 0x1234, g.call.put(std::array<float, 4>{}), 0, 0});
        CHECK(g.call.hresult(list_slot::Close, {g.list}) == kFail);
        CHECK_THROWS(g.call.method(list_slot::CopyResource, {g.list, g.fence, g.fence}),
                     std::runtime_error); // Not resources: a guest fault
    }

    void testDeviceRemoval() {
        Guest g = guest();
        g.submit(); // Still open
        CHECK(g.call.hresult(device_slot::GetDeviceRemovedReason, {g.device}) == 0x887A0001);
    }

    void testUnimplemented() {
        Guest g = guest();
        CHECK(contains(boundary([&] {
                           g.call.method(device_slot::CreateComputePipelineState, {g.device});
                       }),
                       "ID3D12Device::CreateComputePipelineState"));
        CHECK(contains(boundary([&] { g.call.method(device_slot::GetResourceTiling, {g.device}); }),
                       "ID3D12Device::GetResourceTiling"));
        CHECK(g.call.method(device_slot::GetAdapterLuid, {g.device, g.out}) == g.out);
        CHECK(g.memory.read<uint64_t>(g.out) == device_->adapter().id);
        CHECK(contains(boundary([&] { g.call.method(list_slot::ExecuteIndirect, {g.list}); }),
                       "ID3D12GraphicsCommandList::ExecuteIndirect"));
        abi::ResourceDesc desc = textureDesc(gpu::Format::R8G8B8A8_Unorm, 0);
        desc.sample.count = 4;
        abi::HeapProperties properties{};
        properties.type = 1;
        CHECK(contains(boundary([&] {
                           g.make(device_slot::CreateCommittedResource,
                                  {g.call.put(properties), 0, g.call.put(desc), 0, 0},
                                  kIidResource);
                       }),
                       "multisampled"));
    }

    void testDescriptors() {
        Guest g = guest();
        const GuestAddr buffer = g.resource(gpu::HeapType::Upload, bufferDesc(1024),
                                            gpu::ResourceState::GenericRead);
        const GuestAddr texture =
            g.resource(gpu::HeapType::Default, textureDesc(gpu::Format::R8G8B8A8_Unorm, 0),
                       gpu::ResourceState::PixelShaderResource);
        const GuestAddr staging = g.heap(gpu::DescriptorHeapType::CbvSrvUav, 3, false);
        const GuestAddr visible = g.heap(gpu::DescriptorHeapType::CbvSrvUav, 8, true);
        CHECK(g.handle(staging, true) == 0);
        CHECK(g.handle(visible, true) != 0);
        const uint64_t cpu = g.handle(staging);

        const abi::ConstantBufferViewDesc cbv{g.call.method(11, {buffer}) + 256, 256, 0};
        g.call.method(device_slot::CreateConstantBufferView, {g.device, g.call.put(cbv), cpu});
        abi::ShaderResourceViewDesc srv{};
        srv.format = static_cast<uint32_t>(gpu::Format::R8G8B8A8_Unorm);
        srv.dimension = 4;
        srv.componentMapping = 5768;
        srv.texture2D = {0, 0xFFFFFFFF, 0, 0};
        g.call.method(device_slot::CreateShaderResourceView,
                      {g.device, texture, g.call.put(srv), cpu + 32});
        g.call.method(device_slot::CopyDescriptorsSimple,
                      {g.device, 2, g.handle(visible) + 64, cpu, 0});
        abi::SamplerDesc sampler{};
        sampler.addressU = sampler.addressV = sampler.addressW = 1;
        sampler.maxLod = 10;
        const GuestAddr samplers = g.heap(gpu::DescriptorHeapType::Sampler, 1, true);
        g.call.method(device_slot::CreateSampler,
                      {g.device, g.call.put(sampler), g.handle(samplers)});
        CHECK(g.call.hresult(device_slot::GetDeviceRemovedReason, {g.device}) == 0);

        // Tables must lie in a heap that is set on the list.
        const Bytes table = container(
            {{"RTS0", words({1, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 0, 2, 0, 0, 0xFFFFFFFF})}});
        const GuestAddr root = rootSignature(g, table);
        g.call.method(list_slot::SetGraphicsRootSignature, {g.list, root});
        g.call.method(list_slot::SetDescriptorHeaps,
                      {g.list, 2, g.call.put(std::array<GuestAddr, 2>{visible, samplers})});
        g.call.method(list_slot::SetGraphicsRootDescriptorTable,
                      {g.list, 0, g.handle(visible, true) + 64});
        g.closeAndRun();
        g.reopen();
        g.call.method(list_slot::SetGraphicsRootSignature, {g.list, root});
        g.call.method(list_slot::SetGraphicsRootDescriptorTable,
                      {g.list, 0, g.handle(visible, true)});
        CHECK(g.call.hresult(list_slot::Close, {g.list}) == kFail);

        // A descriptor from the wrong kind of heap removes the device.
        g.call.method(device_slot::CreateSampler, {g.device, g.call.put(sampler), cpu});
        CHECK(g.call.hresult(device_slot::GetDeviceRemovedReason, {g.device}) != 0);
    }

    // --- Pipelines

    static GuestAddr blob(Guest& g, const Bytes& bytes) {
        const GuestAddr address = g.call.reserve(bytes.size());
        g.memory.writeBytes(address, bytes.data(), bytes.size());
        return address;
    }
    static GuestAddr rootSignature(Guest& g, const Bytes& bytes) {
        CHECK(g.make(device_slot::CreateRootSignature, {0, blob(g, bytes), bytes.size()},
                     kIidRootSignature) == 0);
        return g.result();
    }
    static Bytes vertexShader() { return container({{"DXIL", dxilPart(1, 6, 0, 0x1111)}}); }
    static Bytes pixelShader() { return container({{"DXIL", dxilPart(0, 6, 0, 0x2222)}}); }
    // Root constants at b0: a color.
    static Bytes colorRootSignature() {
        return container({{"RTS0", words({1, 1, 24, 0, 0, 0, 1, 0, 36, 0, 0, 4})}});
    }

    static uint32_t createPipeline(Guest& g, GuestAddr root) {
        const Bytes vs = vertexShader();
        const Bytes ps = pixelShader();
        abi::GraphicsPipelineStateDesc desc{};
        desc.rootSignature = root;
        desc.vs = {blob(g, vs), vs.size()};
        desc.ps = {blob(g, ps), ps.size()};
        for (auto& target : desc.blend.renderTargets) {
            target.writeMask = 0xF;
        }
        desc.sampleMask = 0xFFFFFFFF;
        desc.rasterizer.fillMode = 3;
        desc.rasterizer.cullMode = 1;
        desc.rasterizer.depthClipEnable = 1;
        desc.primitiveTopologyType = 3;
        desc.renderTargetCount = 1;
        desc.rtvFormats[0] = static_cast<uint32_t>(gpu::Format::R8G8B8A8_Unorm);
        desc.sample.count = 1;
        return g.make(device_slot::CreateGraphicsPipelineState, {g.call.put(desc)},
                      kIidPipelineState);
    }

    void testPipelineWithoutTranslator() {
        Guest g = guest();
        const GuestAddr root = rootSignature(g, colorRootSignature());
        const std::string reason = boundary([&] { createPipeline(g, root); });
        CHECK(contains(reason, "ID3D12Device::CreateGraphicsPipelineState"));
        CHECK(contains(reason, "vs_6_0") && contains(reason, "DXIL 1.0"));
        const Bytes junk(64);
        CHECK(g.make(device_slot::CreateRootSignature, {0, blob(g, junk), junk.size()},
                     kIidRootSignature) == kInvalidArg);
    }

    // Recognizes this file's two placeholder shaders by their payload, and supplies the Metal code
    // that belongs to them. It tests everything around translation, not translation itself.
    class KnownShaders final : public gpu::IShaderTranslator {
    public:
        gpu::ShaderBytecode translate(const gpu::ShaderTranslationRequest& request) override {
            static constexpr const char* kSource = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 leftHalf(uint id [[vertex_id]]) {
    const float2 corners[6] = {{-1, -1}, {-1, 1}, {0, 1}, {-1, -1}, {0, 1}, {0, -1}};
    return float4(corners[id], 0, 1);
}
fragment float4 rootColor(constant float4& color [[buffer(0)]]) { return color; }
)";
            const gpu::ShaderProgram program = gpu::inspectShader(request);
            CHECK(request.rootSignature.parameters().size() == 1);
            const uint8_t payload = program.code[4];
            CHECK(payload == (request.stage == gpu::ShaderStage::Vertex ? 0x11 : 0x22));
            return {kSource, payload == 0x11 ? "leftHalf" : "rootColor", {}};
        }
    };

    std::shared_ptr<gpu::Device> device_;
};

inline void D3D12GuestSuite::testDraw(bool rasterizes) {
    Guest g(device_, std::make_shared<KnownShaders>());
    const abi::ResourceDesc desc = textureDesc(gpu::Format::R8G8B8A8_Unorm, 1);
    const GuestAddr texture =
        g.resource(gpu::HeapType::Default, desc, gpu::ResourceState::RenderTarget);
    const uint64_t rtv = g.handle(g.heap(gpu::DescriptorHeapType::Rtv, 1, false));
    g.call.method(device_slot::CreateRenderTargetView, {g.device, texture, 0, rtv});
    const GuestAddr root = rootSignature(g, colorRootSignature());
    CHECK(createPipeline(g, root) == 0);
    const GuestAddr pipeline = g.result();

    g.call.method(list_slot::SetGraphicsRootSignature, {g.list, root});
    g.call.method(list_slot::SetPipelineState, {g.list, pipeline});
    g.call.method(list_slot::OMSetRenderTargets, {g.list, 1, g.call.put(rtv), 0, 0});
    g.call.method(list_slot::ClearRenderTargetView,
                  {g.list, rtv, g.call.put(std::array<float, 4>{0, 0, 1, 1}), 0, 0});
    const float size = kSize;
    g.call.method(list_slot::RSSetViewports,
                  {g.list, 1, g.call.put(std::array<float, 6>{0, 0, size, size, 0, 1})});
    g.call.method(list_slot::RSSetScissorRects,
                  {g.list, 1, g.call.put(std::array<uint32_t, 4>{0, 0, kSize, kSize})});
    g.call.method(list_slot::IASetPrimitiveTopology, {g.list, 4});
    g.call.method(list_slot::SetGraphicsRoot32BitConstants,
                  {g.list, 0, 4, g.call.put(std::array<float, 4>{0, 0, 0, 1}), 0});
    g.call.method(list_slot::SetGraphicsRoot32BitConstant,
                  {g.list, 0, std::bit_cast<uint32_t>(1.0f), 0}); // Red
    g.call.method(list_slot::DrawInstanced, {g.list, 6, 1, 0, 0});
    g.barrier(texture, gpu::ResourceState::RenderTarget, gpu::ResourceState::CopySource);
    const GuestAddr buffer = g.readBack(texture, desc);
    g.closeAndRun();
    const GuestAddr pixels = g.map(buffer);
    CHECK(g.pixelIs(pixels, kSize - 2, 32, {0, 0, 255, 255}));
    if (rasterizes) {
        CHECK(g.pixelIs(pixels, 2, 2, {255, 0, 0, 255}));
        CHECK(g.pixelIs(pixels, 30, 60, {255, 0, 0, 255}));
        CHECK(g.pixelIs(pixels, 34, 60, {0, 0, 255, 255}));
    }
}

} // namespace macx::test
