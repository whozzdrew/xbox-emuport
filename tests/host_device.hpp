// A device for tests that needs no GPU. Clears, copies, barriers and fences really happen, on host
// memory and synchronously, except for signals if signalDelay is set. Draws are validated and
// recorded, but not rasterized.
#pragma once

#include "gpu_dx12_metal/command_list.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#include <vector>

namespace macx::test {

class HostResource final : public gpu::Resource {
public:
    HostResource(gpu::HeapType heap, const gpu::ResourceDesc& desc, gpu::ResourceState state)
        : Resource(heap, desc, state) {
        if (isTexture()) {
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
                mips_.emplace_back(size_t{rowBytes(mip)} * height(mip));
            }
            return;
        }
        static std::atomic<uint64_t> next{0x1'0000'0000};
        address_ = next.fetch_add((desc.width + 0xFFFF) & ~uint64_t{0xFFFF});
        const size_t size = static_cast<size_t>(mappedSize());
        memory_.reset(static_cast<uint8_t*>(::operator new(size, kPage)));
        std::memset(memory_.get(), 0, size);
    }

    uint64_t gpuAddress() const override { return address_; }
    void* map() override {
        if (heap() == gpu::HeapType::Default) {
            throw gpu::GpuError("Map called on a default-heap resource");
        }
        return memory_.get();
    }

    uint8_t* bytes() const { return memory_.get(); }
    std::vector<uint8_t>& mip(uint32_t level) { return mips_[level]; }
    uint32_t rowBytes(uint32_t level) const {
        return std::max(static_cast<uint32_t>(desc().width) >> level, 1u) *
               gpu::bytesPerTexel(desc().format);
    }
    uint32_t height(uint32_t level) const { return std::max(desc().height >> level, 1u); }

private:
    static constexpr std::align_val_t kPage{4096};
    struct Free {
        void operator()(uint8_t* memory) const { ::operator delete(memory, kPage); }
    };
    uint64_t address_ = 0;
    std::unique_ptr<uint8_t, Free> memory_;
    std::vector<std::vector<uint8_t>> mips_;
};

class HostDescriptorHeap final : public gpu::DescriptorHeap {
    using DescriptorHeap::DescriptorHeap;
    void updated(uint32_t, const gpu::Descriptor&) override {}
};

class HostFence final : public gpu::Fence {
public:
    explicit HostFence(uint64_t value) : state_(std::make_shared<State>()) {
        state_->value = value;
    }
    uint64_t completedValue() const override {
        const std::lock_guard lock(state_->mutex);
        return state_->value;
    }
    bool wait(uint64_t value, uint64_t timeoutMs) override {
        std::unique_lock lock(state_->mutex);
        // Bounded, so that a wait for a signal that never comes fails its test.
        const std::chrono::milliseconds timeout(std::min<uint64_t>(timeoutMs, 10'000));
        return state_->changed.wait_for(lock, timeout, [&] { return state_->value >= value; });
    }
    void signal(uint64_t value) override { signaller()(value); }
    void onCompletion(uint64_t value, std::function<void()> callback) override {
        {
            const std::lock_guard lock(state_->mutex);
            if (state_->value < value) {
                state_->callbacks.emplace(value, std::move(callback));
                return;
            }
        }
        callback();
    }
    // Signals the fence, even after its release by the guest.
    std::function<void(uint64_t)> signaller() const {
        return [state = state_](uint64_t value) {
            std::vector<std::function<void()>> due;
            {
                const std::lock_guard lock(state->mutex);
                state->value = value;
                const auto end = state->callbacks.upper_bound(value);
                for (auto it = state->callbacks.begin(); it != end; ++it) {
                    due.push_back(std::move(it->second));
                }
                state->callbacks.erase(state->callbacks.begin(), end);
            }
            state->changed.notify_all();
            for (const auto& callback : due) {
                callback();
            }
        };
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        uint64_t value = 0;
        std::multimap<uint64_t, std::function<void()>> callbacks;
    };
    std::shared_ptr<State> state_;
};

class HostQueue final : public gpu::CommandQueue {
public:
    HostQueue(std::vector<gpu::DrawCall>& draws, std::chrono::milliseconds signalDelay)
        : draws_(draws), signalDelay_(signalDelay) {}
    ~HostQueue() override {
        if (signalling_.joinable()) {
            signalling_.join();
        }
    }

    using CommandQueue::execute;
    void execute(std::span<gpu::CommandList* const> lists) override {
        for (const gpu::CommandList* list : lists) {
            for (const gpu::Pass& pass : *list->passes()) {
                std::visit([this](const auto& p) { run(p); }, pass);
            }
        }
    }
    void signal(gpu::Fence& fence, uint64_t value) override {
        if (signalDelay_.count() == 0) {
            fence.signal(value);
            return;
        }
        // In order: each signal waits for the one before.
        signalling_ = std::thread([previous = std::move(signalling_), delay = signalDelay_, value,
                                   signal = static_cast<HostFence&>(fence).signaller()]() mutable {
            if (previous.joinable()) {
                previous.join();
            }
            std::this_thread::sleep_for(delay);
            signal(value);
        });
    }
    void wait(gpu::Fence& fence, uint64_t value) override {
        if (fence.completedValue() < value) {
            throw gpu::GpuError("this synchronous queue would wait forever");
        }
    }

private:
    static HostResource& host(const gpu::ResourcePtr& resource) {
        return static_cast<HostResource&>(*resource);
    }
    void run(const gpu::ResourceBarrier& barrier) {
        if (barrier.resource->isTexture() && barrier.resource->state() != barrier.before &&
            barrier.resource->state() != gpu::ResourceState::Common) {
            throw gpu::GpuError("barrier from the wrong state");
        }
        barrier.resource->setState(barrier.after);
    }
    void run(const gpu::RenderPass& pass) {
        for (const gpu::ColorAttachment& color : pass.colors) {
            if (!color.clear) {
                continue;
            }
            if (color.format != gpu::Format::R8G8B8A8_Unorm) {
                throw gpu::UnimplementedGpuFeature("clearing this format on the test device");
            }
            std::vector<uint8_t>& texels = host(color.resource).mip(color.mip);
            for (size_t i = 0; i < texels.size(); ++i) {
                const float value = std::clamp((*color.clear)[i % 4], 0.0f, 1.0f);
                texels[i] = static_cast<uint8_t>(std::lround(value * 255));
            }
        }
        if (pass.depth && pass.depth->clear) {
            std::vector<uint8_t>& texels = host(pass.depth->resource).mip(0);
            for (size_t i = 0; i < texels.size(); i += sizeof(float)) {
                std::memcpy(texels.data() + i, &*pass.depth->clear, sizeof(float));
            }
        }
        draws_.insert(draws_.end(), pass.draws.begin(), pass.draws.end());
    }
    void run(const gpu::CopyPass& pass) {
        for (const auto& copy : pass.copies) {
            if (const auto* buffer = std::get_if<gpu::BufferCopy>(&copy)) {
                std::memcpy(host(buffer->dest).bytes() + buffer->destOffset,
                            host(buffer->source).bytes() + buffer->sourceOffset,
                            static_cast<size_t>(buffer->size));
                continue;
            }
            const auto& texture = std::get<gpu::TextureCopy>(copy);
            HostResource& image = host(texture.texture);
            const uint32_t row = image.rowBytes(texture.mip);
            for (uint32_t y = 0; y < image.height(texture.mip); ++y) {
                uint8_t* texels = image.mip(texture.mip).data() + size_t{y} * row;
                uint8_t* linear = host(texture.buffer).bytes() + texture.footprint.offset +
                                  size_t{y} * texture.footprint.rowPitch;
                std::memcpy(texture.toTexture ? texels : linear,
                            texture.toTexture ? linear : texels, row);
            }
        }
    }

    std::vector<gpu::DrawCall>& draws_;
    const std::chrono::milliseconds signalDelay_;
    std::thread signalling_;
};

// What a window shows: the last buffer presented, not scaled.
struct HostScreen {
    int frames = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;
};

class HostSwapChain final : public gpu::SwapChain {
public:
    HostSwapChain(std::shared_ptr<HostScreen> screen, std::vector<gpu::ResourcePtr> buffers)
        : screen_(std::move(screen)), buffers_(std::move(buffers)) {}
    uint32_t bufferCount() const override { return static_cast<uint32_t>(buffers_.size()); }
    uint32_t currentBackBufferIndex() const override { return current_; }
    const gpu::ResourcePtr& backBuffer(uint32_t index) const override { return buffers_.at(index); }
    bool present(bool visible) override {
        auto& buffer = static_cast<HostResource&>(*buffers_[current_]);
        current_ = (current_ + 1) % bufferCount();
        if (visible) {
            ++screen_->frames;
            screen_->width = static_cast<uint32_t>(buffer.desc().width);
            screen_->height = buffer.desc().height;
            screen_->pixels = buffer.mip(0);
        }
        return visible;
    }

private:
    std::shared_ptr<HostScreen> screen_;
    std::vector<gpu::ResourcePtr> buffers_;
    uint32_t current_ = 0;
};

class HostDevice final : public gpu::Device {
public:
    static constexpr gpu::AdapterInfo kAdapter{0x1'2345'6789, 8ull << 30};
    const std::shared_ptr<HostScreen> screen = std::make_shared<HostScreen>();
    std::vector<gpu::DrawCall> draws; // Every draw executed so far.
    // If not zero, queues created from now on signal fences from another thread, this much later.
    std::chrono::milliseconds signalDelay{0};

    std::string name() const override { return "test device"; }
    gpu::AdapterInfo adapter() const override { return kAdapter; }
    gpu::ResourcePtr createResource(gpu::HeapType heap, const gpu::ResourceDesc& desc,
                                    gpu::ResourceState state) override {
        gpu::validateResourceDesc(heap, desc);
        return std::make_shared<HostResource>(heap, desc, state);
    }
    gpu::DescriptorHeapPtr createDescriptorHeap(gpu::DescriptorHeapType type, uint32_t count,
                                                bool shaderVisible) override {
        return std::make_shared<HostDescriptorHeap>(type, count, shaderVisible);
    }
    gpu::PipelineStatePtr createGraphicsPipeline(const gpu::GraphicsPipelineDesc& desc,
                                                 gpu::RootSignaturePtr rootSignature) override {
        gpu::validatePipelineDesc(desc);
        return std::make_shared<gpu::PipelineState>(desc, std::move(rootSignature));
    }
    std::unique_ptr<gpu::Fence> createFence(uint64_t value) override {
        return std::make_unique<HostFence>(value);
    }
    std::unique_ptr<gpu::CommandQueue> createCommandQueue() override {
        return std::make_unique<HostQueue>(draws, signalDelay);
    }
    std::unique_ptr<gpu::SwapChain> createSwapChain(gpu::CommandQueue&, void*,
                                                    const gpu::SwapChainDesc& desc) override {
        if (desc.format != gpu::Format::R8G8B8A8_Unorm) {
            throw gpu::UnimplementedGpuFeature("this swap chain format on the test device");
        }
        std::vector<gpu::ResourcePtr> buffers;
        for (uint32_t i = 0; i < desc.bufferCount; ++i) {
            buffers.push_back(createResource(
                gpu::HeapType::Default,
                gpu::ResourceDesc::texture2D(desc.format, desc.width, desc.height,
                                             gpu::resource_flag::kAllowRenderTarget),
                gpu::ResourceState::Common));
        }
        return std::make_unique<HostSwapChain>(screen, std::move(buffers));
    }
    bool supportsDescriptorTables() const override { return true; }
    void* nativeDevice() const override { return nullptr; }
    void setCommandLogging(bool) override {}
};

} // namespace macx::test
