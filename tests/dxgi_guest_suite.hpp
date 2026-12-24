// Drives DXGI swap chains through their guest interfaces, on any device: a guest window, a Direct3D
// 12 queue, and frames cleared to different colors.
#pragma once

#include "gpu_dx12_metal/dxgi_abi.hpp"
#include "gpu_dx12_metal/dxgi_com.hpp"
#include "os_hle/user32_api.hpp"
#include "tests/d3d12_guest_suite.hpp"
#include "tests/image_builder.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace macx::test {

namespace factory_slot {
enum : size_t {
    EnumAdapters = 7, MakeWindowAssociation = 8, CreateSwapChain = 10,
    EnumAdapters1 = 12, CreateSwapChainForHwnd = 15, CreateSwapChainForComposition = 24,
    EnumAdapterByLuid = 26, CheckFeatureSupport = 28, EnumAdapterByGpuPreference = 29,
};
}
namespace adapter_slot {
enum : size_t { GetParent = 6, GetDesc = 8, GetDesc1 = 10 };
}
namespace swap_slot {
enum : size_t {
    GetParent = 6, GetDevice = 7, Present = 8, GetBuffer = 9, SetFullscreenState = 10,
    GetFullscreenState = 11, GetDesc = 12, ResizeBuffers = 13, GetLastPresentCount = 17,
    GetDesc1 = 18, GetHwnd = 20, Present1 = 22, GetCurrentBackBufferIndex = 36,
    CheckColorSpaceSupport = 37, SetColorSpace1 = 38,
};
}

class DxgiGuestSuite {
public:
    // `presented` is told about each frame that reached the screen, with its color.
    using Presented = std::function<void(const std::array<float, 4>& color)>;

    DxgiGuestSuite(std::shared_ptr<gpu::Device> device, gpu::SurfaceProvider openSurface,
                   Presented presented)
        : device_(std::move(device)), openSurface_(std::move(openSurface)),
          presented_(std::move(presented)) {}

    void run() {
        testAdapters();
        testFrames();
        testResize();
        testRules();
        testLifetimes();
    }

private:
    static constexpr uint32_t kWidth = 320;
    static constexpr uint32_t kHeight = 180;
    static constexpr uint32_t kInvalidCall = 0x887A0001;
    static constexpr uint32_t kNotFound = 0x887A0002;
    static constexpr uint32_t kOccluded = 0x087A0001;
    static constexpr uint32_t kDeviceRemoved = 0x887A0005;
    static constexpr Guid kIidFactory4 =
        makeGuid(0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a});
    static constexpr Guid kIidAdapter1 =
        makeGuid(0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05});
    static constexpr Guid kIidSwapChain3 =
        makeGuid(0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1});

    struct Guest {
        os::GuestProcess process;
        GuestCaller call{process};
        GuestMemory& memory = process.memory();
        GuestAddr out = call.reserve(8);
        GuestAddr factory = 0;
        GuestAddr device = 0;
        GuestAddr queue = 0;
        GuestAddr allocator = 0;
        GuestAddr list = 0;
        GuestAddr fence = 0;
        GuestAddr rtvs = 0;
        uint64_t window = 0;
        uint64_t fenceValue = 0;

        explicit Guest(const DxgiGuestSuite& suite) {
            const auto windows = os::registerUser32(process);
            const auto d3d12 =
                gpu::registerD3D12(process, suite.device_, gpu::makeShaderTranslator());
            gpu::registerDxgi(process, suite.device_, d3d12, windows, suite.openSurface_);
            process.load(os::PeFile::parse(helloImage().build(), "test.exe"));

            CHECK(call.import("dxgi.dll", "CreateDXGIFactory2", {0, iid(kIidFactory4), out}) == 0);
            factory = taken();
            CHECK(call.import("d3d12.dll", "D3D12CreateDevice",
                              {0, 0xC000, iid(kIidDevice), out}) == 0);
            device = taken();
            queue = make(device_slot::CreateCommandQueue,
                         {device, call.put(abi::CommandQueueDesc{}), iid(kIidCommandQueue), out});
            allocator = make(device_slot::CreateCommandAllocator,
                             {device, 0, iid(kIidCommandAllocator), out});
            list = make(device_slot::CreateCommandList,
                        {device, 0, 0, allocator, 0, iid(kIidGraphicsCommandList), out});
            CHECK(call.hresult(list_slot::Close, {list}) == 0);
            fence = make(device_slot::CreateFence, {device, 0, 0, iid(kIidFence), out});
            constexpr uint32_t kRtvHeap = 2;
            const GuestAddr heap =
                make(device_slot::CreateDescriptorHeap,
                     {device, call.put(abi::DescriptorHeapDesc{kRtvHeap, 16, 0, 0}),
                      iid(kIidDescriptorHeap), out});
            constexpr size_t kGetCpuHandle = 9;
            call.method(kGetCpuHandle, {heap, out});
            rtvs = taken();
            window = makeWindow();
        }

        GuestAddr iid(const Guid& guid) { return call.put(guid); }
        GuestAddr taken() { return memory.read<GuestAddr>(out); }
        GuestAddr make(size_t slot, std::initializer_list<GuestCaller::Arg> args) {
            CHECK(call.hresult(slot, args) == 0);
            return taken();
        }
        uint64_t makeWindow(bool visible = true) {
            const std::array<char, 8> name = {"window"};
            const GuestAddr className = call.put(name);
            const GuestAddr desc = call.reserve(72); // WNDCLASSA
            memory.write<uint64_t>(desc + 8, process.hle().resolve("user32.dll", "DefWindowProcA"));
            memory.write<uint64_t>(desc + 64, className);
            call.import("user32.dll", "RegisterClassA", {desc});
            const uint64_t created = call.import(
                "user32.dll", "CreateWindowExA",
                {0, className, 0, visible ? 0x10000000 : 0, 0, 0, kWidth, kHeight, 0, 0, 0, 0});
            CHECK(created != 0);
            return created;
        }
        static abi::DxgiSwapChainDesc1 desc() {
            constexpr uint32_t kRgba8 = 28;
            constexpr uint32_t kRenderTargetOutput = 0x20;
            constexpr uint32_t kFlipDiscard = 4;
            return {0, 0, kRgba8, 0, {1, 0}, kRenderTargetOutput, 3, 0, kFlipDiscard, 0, 0};
        }
        uint32_t createSwapChain(const abi::DxgiSwapChainDesc1& d, uint64_t target) {
            return call.hresult(factory_slot::CreateSwapChainForHwnd,
                                {factory, queue, target, call.put(d), 0, 0, out});
        }
        GuestAddr swapChain() {
            CHECK(createSwapChain(desc(), window) == 0);
            return taken();
        }
        GuestAddr buffer(GuestAddr chain, uint32_t index) {
            return make(swap_slot::GetBuffer, {chain, index, iid(kIidResource), out});
        }
        uint32_t index(GuestAddr chain) {
            return call.hresult(swap_slot::GetCurrentBackBufferIndex, {chain});
        }

        // Clears the current back buffer, ending in `finalState`.
        void draw(GuestAddr chain, const std::array<float, 4>& color, uint32_t finalState = 0) {
            constexpr uint32_t kRenderTarget = 4;
            const GuestAddr target = buffer(chain, index(chain));
            call.method(device_slot::CreateRenderTargetView, {device, target, 0, rtvs});
            CHECK(call.hresult(list_slot::Reset, {list, allocator, 0}) == 0);
            transition(target, 0, kRenderTarget);
            call.method(list_slot::ClearRenderTargetView, {list, rtvs, call.put(color), 0, 0});
            if (finalState != kRenderTarget) {
                transition(target, kRenderTarget, finalState);
            }
            CHECK(call.hresult(list_slot::Close, {list}) == 0);
            call.method(queue_slot::ExecuteCommandLists, {queue, 1, call.put(list)});
            call.release(target);
        }
        void transition(GuestAddr resource, uint32_t before, uint32_t after) {
            const abi::ResourceBarrier barrier{0, 0, resource, 0xFFFFFFFF, before, after, 0};
            call.method(list_slot::ResourceBarrier, {list, 1, call.put(barrier)});
        }
        void finish() { // Waits for the GPU.
            constexpr size_t kSetEventOnCompletion = 9;
            CHECK(call.hresult(queue_slot::Signal, {queue, fence, ++fenceValue}) == 0);
            CHECK(call.hresult(kSetEventOnCompletion, {fence, fenceValue, 0}) == 0);
        }
        uint32_t present(GuestAddr chain, uint32_t interval = 1, uint32_t flags = 0) {
            return call.hresult(swap_slot::Present, {chain, interval, flags});
        }
    };

    template <typename Body>
    static std::string boundary(Body body) {
        try {
            body();
        } catch (const UnimplementedSyscallException& error) {
            return error.what();
        }
        return {};
    }
    static bool contains(const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    }

    void testAdapters() {
        Guest g(*this);
        CHECK(g.call.hresult(factory_slot::EnumAdapters1, {g.factory, 1, g.out}) == kNotFound);
        CHECK(g.taken() == 0);
        const GuestAddr adapter = g.make(factory_slot::EnumAdapters1, {g.factory, 0, g.out});
        const GuestAddr address = g.call.reserve(sizeof(abi::AdapterDesc1));
        CHECK(g.call.hresult(adapter_slot::GetDesc1, {adapter, address}) == 0);
        const auto desc = g.memory.read<abi::AdapterDesc1>(address);
        std::string name;
        for (size_t i = 0; desc.base.description[i] != 0; ++i) {
            name += static_cast<char>(desc.base.description[i]);
        }
        CHECK(name == device_->name());
        CHECK(desc.base.luid == device_->adapter().id && desc.flags == 0);
        CHECK(desc.base.sharedSystemMemory == device_->adapter().memory);
        CHECK(desc.base.sharedSystemMemory != 0);

        const GuestAddr same = g.make(factory_slot::EnumAdapterByLuid,
                                      {g.factory, desc.base.luid, g.iid(kIidAdapter1), g.out});
        g.call.release(same);
        CHECK(g.call.hresult(factory_slot::EnumAdapterByLuid,
                             {g.factory, desc.base.luid + 1, g.iid(kIidAdapter1), g.out}) ==
              kNotFound);
        g.call.release(g.make(factory_slot::EnumAdapterByGpuPreference,
                              {g.factory, 0, 2, g.iid(kIidAdapter1), g.out}));

        // How programs pick an adapter: ask, then create.
        CHECK(g.call.import("d3d12.dll", "D3D12CreateDevice",
                            {adapter, 0xC000, g.iid(kIidDevice), 0}) == 1);
        CHECK(g.call.import("d3d12.dll", "D3D12CreateDevice",
                            {adapter, 0xC000, g.iid(kIidDevice), g.out}) == 0);
        g.call.release(g.taken());
        CHECK(g.call.import("d3d12.dll", "D3D12CreateDevice",
                            {g.factory, 0xC000, g.iid(kIidDevice), g.out}) == kInvalidArg);

        CHECK(g.make(adapter_slot::GetParent, {adapter, g.iid(kIidFactory4), g.out}) ==
              g.factory);
        CHECK(g.call.release(g.factory) == 2); // The guest's own and the adapter's.
        CHECK(g.call.release(adapter) == 0 && g.call.release(g.factory) == 0);
        CHECK(g.call.import("dxgi.dll", "CreateDXGIFactory2",
                            {1, g.iid(kIidFactory4), g.out}) == 0x887A002D); // No debug layer
        CHECK(g.call.import("dxgi.dll", "CreateDXGIFactory1", {g.iid(kIidDevice), g.out}) ==
              os::hresult::kNoInterface);
    }

    void testFrames() {
        Guest g(*this);
        const GuestAddr chain = g.swapChain();
        const GuestAddr address = g.call.reserve(sizeof(abi::DxgiSwapChainDesc));
        CHECK(g.call.hresult(swap_slot::GetDesc1, {chain, address}) == 0);
        const auto desc = g.memory.read<abi::DxgiSwapChainDesc1>(address);
        CHECK(desc.width == kWidth && desc.height == kHeight && desc.bufferCount == 3);
        CHECK(g.call.hresult(swap_slot::GetDesc, {chain, address}) == 0);
        const auto old = g.memory.read<abi::DxgiSwapChainDesc>(address);
        CHECK(old.buffer.width == kWidth && old.window == g.window && old.windowed == 1);
        CHECK(old.buffer.format == 28 && old.swapEffect == 4);

        constexpr size_t kGetResourceDesc = 10;
        const GuestAddr first = g.buffer(chain, 0);
        const GuestAddr resourceDesc = g.call.reserve(sizeof(abi::ResourceDesc));
        g.call.method(kGetResourceDesc, {first, resourceDesc});
        const auto resource = g.memory.read<abi::ResourceDesc>(resourceDesc);
        CHECK(resource.dimension == 3 && resource.width == kWidth && resource.height == kHeight);
        CHECK(resource.format == 28 && resource.flags == 1 && resource.mipLevels == 1);
        CHECK(g.buffer(chain, 0) == first); // The same object each time.
        g.call.release(first);
        g.call.release(first);

        const std::array<std::array<float, 4>, 4> colors = {
            {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 1, 1}}};
        for (uint32_t frame = 0; frame < colors.size(); ++frame) {
            CHECK(g.index(chain) == frame % 3);
            g.draw(chain, colors[frame]);
            CHECK(g.present(chain, frame % 2) == 0);
            g.finish();
            presented_(colors[frame]);
        }
        CHECK(g.call.hresult(swap_slot::GetLastPresentCount, {chain, g.out}) == 0);
        CHECK(g.memory.read<uint32_t>(g.out) == 4);

        // Hidden windows show nothing, but the buffers still rotate.
        CHECK(g.present(chain, 0, 1) == 0); // DXGI_PRESENT_TEST
        g.call.import("user32.dll", "ShowWindow", {g.window, 0});
        CHECK(g.present(chain, 0, 1) == kOccluded && g.index(chain) == 1);
        CHECK(g.present(chain) == kOccluded && g.index(chain) == 2);
        g.call.import("user32.dll", "ShowWindow", {g.window, 5});
        CHECK(g.call.hresult(swap_slot::Present1,
                             {chain, 1, 0, g.call.put(abi::PresentParameters{})}) == 0);

        CHECK(g.call.hresult(swap_slot::CheckColorSpaceSupport, {chain, 0, g.out}) == 0);
        CHECK(g.memory.read<uint32_t>(g.out) == 1);
        CHECK(g.call.hresult(swap_slot::CheckColorSpaceSupport, {chain, 12, g.out}) == 0);
        CHECK(g.memory.read<uint32_t>(g.out) == 0);
        CHECK(g.call.hresult(swap_slot::SetColorSpace1, {chain, 12}) == kInvalidCall);
        g.finish();
    }

    void testResize() {
        Guest g(*this);
        const GuestAddr chain = g.swapChain();
        const auto resize = [&](uint32_t count, uint32_t width, uint32_t height, uint32_t format) {
            return g.call.hresult(swap_slot::ResizeBuffers, {chain, count, width, height, format, 0});
        };
        const std::array<float, 4> red = {1, 0, 0, 1};
        g.draw(chain, red);
        CHECK(g.present(chain) == 0 && g.index(chain) == 1);
        const GuestAddr held = g.buffer(chain, 2);
        CHECK(resize(2, 64, 64, 0) == kInvalidCall); // A buffer is still referenced.
        g.call.release(held);
        CHECK(resize(1, 64, 64, 0) == kInvalidCall);
        CHECK(resize(2, 64, 64, 0) == 0 && g.index(chain) == 0);
        const GuestAddr address = g.call.reserve(sizeof(abi::DxgiSwapChainDesc1));
        CHECK(g.call.hresult(swap_slot::GetDesc1, {chain, address}) == 0);
        auto desc = g.memory.read<abi::DxgiSwapChainDesc1>(address);
        CHECK(desc.width == 64 && desc.height == 64 && desc.bufferCount == 2 && desc.format == 28);
        CHECK(g.call.hresult(swap_slot::GetBuffer, {chain, 2, g.iid(kIidResource), g.out}) ==
              kInvalidCall);
        const std::array<float, 4> green = {0, 1, 0, 1};
        g.draw(chain, green);
        CHECK(g.present(chain) == 0);
        g.finish();
        presented_(green); // Stretched to the window

        // A size that cannot be created leaves the old buffers working.
        CHECK(resize(0, 1 << 20, 64, 0) == kInvalidCall);
        g.draw(chain, red);
        CHECK(g.present(chain) == 0);
        g.finish();
        presented_(red);
        CHECK(resize(0, 0, 0, 0) == 0); // Back to the window's size
        CHECK(g.call.hresult(swap_slot::GetDesc1, {chain, address}) == 0);
        desc = g.memory.read<abi::DxgiSwapChainDesc1>(address);
        CHECK(desc.width == kWidth && desc.height == kHeight && desc.bufferCount == 2);
    }

    void testRules() {
        Guest g(*this);
        const auto with = [&](auto change) {
            auto desc = Guest::desc();
            change(desc);
            return g.createSwapChain(desc, g.window);
        };
        CHECK(with([](auto& d) { d.swapEffect = 0; }) == kInvalidCall); // Not a flip model
        CHECK(with([](auto& d) { d.bufferCount = 1; }) == kInvalidCall);
        CHECK(with([](auto& d) { d.sample.count = 4; }) == kInvalidCall);
        CHECK(with([](auto& d) { d.format = 29; }) == kInvalidCall); // sRGB is for the view only.
        CHECK(with([](auto& d) { d.flags = 0x800; }) == kInvalidCall);
        CHECK(g.taken() == 0);
        CHECK(contains(boundary([&] { with([](auto& d) { d.flags = 0x40; }); }), "flag"));
        CHECK(contains(boundary([&] { with([](auto& d) { d.scaling = 1, d.width = 64; }); }),
                       "scaling"));
        CHECK(contains(boundary([&] { with([](auto& d) { d.format = 10; }); }), "format"));
        CHECK(g.createSwapChain(Guest::desc(), 0x1234) == kInvalidCall);
        CHECK(g.call.hresult(factory_slot::CreateSwapChainForHwnd,
                             {g.factory, g.device, g.window, g.call.put(Guest::desc()), 0, 0,
                              g.out}) == kInvalidCall); // The device, not a queue
        CHECK(g.call.hresult(factory_slot::CheckFeatureSupport, {g.factory, 0, g.out, 4}) == 0);
        CHECK(g.memory.read<uint32_t>(g.out) == 0);
        CHECK(contains(boundary([&] {
                  g.call.method(factory_slot::CreateSwapChainForComposition, {g.factory});
              }),
                       "IDXGIFactory::CreateSwapChainForComposition"));

        // The older creation function, and one flip-model swap chain for each window.
        const auto d = Guest::desc();
        abi::DxgiSwapChainDesc old{{0, 0, {60, 1}, d.format, 0, 0}, d.sample, d.usage, 2, g.window,
                                   1, d.swapEffect, 0, 0};
        const GuestAddr chain =
            g.make(factory_slot::CreateSwapChain, {g.factory, g.queue, g.call.put(old), g.out});
        CHECK(g.createSwapChain(d, g.window) == 0x80070005);
        old.windowed = 0;
        CHECK(contains(boundary([&] {
                  g.call.method(factory_slot::CreateSwapChain,
                                {g.factory, g.queue, g.call.put(old), g.out});
              }),
                       "fullscreen"));

        constexpr uint32_t kRenderTarget = 4;
        CHECK(g.present(chain, 5) == kInvalidCall && g.present(chain, 0, 0x200) == kInvalidCall);
        CHECK(contains(boundary([&] { g.present(chain, 2); }), "sync intervals"));
        g.draw(chain, {1, 1, 0, 1}, kRenderTarget);
        CHECK(g.present(chain) == kInvalidCall && g.index(chain) == 0); // Not in PRESENT
        CHECK(g.call.hresult(swap_slot::SetFullscreenState, {chain, 0, 0}) == 0);
        CHECK(contains(boundary([&] {
                  g.call.method(swap_slot::SetFullscreenState, {chain, 1, 0});
              }),
                       "fullscreen"));

        // Executing an open list removes the device, which Present reports.
        CHECK(g.call.hresult(list_slot::Reset, {g.list, g.allocator, 0}) == 0);
        g.call.method(queue_slot::ExecuteCommandLists, {g.queue, 1, g.call.put(g.list)});
        CHECK(g.present(chain) == kDeviceRemoved);
        g.call.import("user32.dll", "DestroyWindow", {g.window});
        CHECK(g.present(chain) == kInvalidCall);
    }

    void testLifetimes() {
        Guest g(*this);
        const GuestAddr chain = g.swapChain();
        CHECK(g.make(0, {chain, g.iid(kIidSwapChain3), g.out}) == chain);
        g.call.release(chain);
        CHECK(g.make(swap_slot::GetDevice, {chain, g.iid(kIidDevice), g.out}) == g.device);
        g.call.release(g.device);
        CHECK(g.make(swap_slot::GetParent, {chain, g.iid(kIidFactory4), g.out}) == g.factory);
        g.call.release(g.factory);
        CHECK(g.call.hresult(swap_slot::GetHwnd, {chain, g.out}) == 0 && g.taken() == g.window);

        CHECK(g.call.release(g.factory) == 1); // The swap chain keeps it and the queue.
        CHECK(g.call.release(g.queue) == 1);
        const GuestAddr buffer = g.buffer(chain, 1);
        CHECK(g.call.release(chain) == 0);
        CHECK_THROWS(g.call.release(g.factory), std::runtime_error);
        CHECK_THROWS(g.call.release(g.queue), std::runtime_error);
        CHECK(g.call.release(buffer) == 0); // Outlives the swap chain while referenced.

        // The window and the screen are free again.
        CHECK(g.call.import("dxgi.dll", "CreateDXGIFactory1", {g.iid(kIidFactory4), g.out}) == 0);
        g.factory = g.taken();
        g.queue = g.make(device_slot::CreateCommandQueue,
                         {g.device, g.call.put(abi::CommandQueueDesc{}), g.iid(kIidCommandQueue),
                          g.out});
        const GuestAddr next = g.swapChain();
        g.draw(next, {0, 0, 1, 1});
        CHECK(g.present(next) == 0);
        g.finish();
        presented_({0, 0, 1, 1});
    }

    std::shared_ptr<gpu::Device> device_;
    gpu::SurfaceProvider openSurface_;
    Presented presented_;
};

} // namespace macx::test
