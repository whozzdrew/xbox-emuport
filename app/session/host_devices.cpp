#include "app/session/host_devices.hpp"

#include "common/log.hpp"
#include "gpu_dx12_metal/d3d12_com.hpp"
#include "io_audio_input/audio_sink.hpp"
#include "os_hle/user32_api.hpp"
#include "os_hle/xaudio2_api.hpp"

#include <utility>

namespace macx::app {

std::shared_ptr<gpu::Device> openMetalDevice() {
    try {
        std::shared_ptr<gpu::Device> device = gpu::createMetalDevice();
        log(LogChannel::Gpu, LogLevel::Info, "Metal device: " + device->name());
        return device;
    } catch (const gpu::GpuError& error) {
        log(LogChannel::Gpu, LogLevel::Error, error.what());
        return nullptr;
    }
}

void addHostDevices(os::GuestProcess& process, std::shared_ptr<gpu::Device> device,
                    gpu::SurfaceProvider openSurface, std::shared_ptr<os::InputQueue> input) {
    const auto windows = os::registerUser32(process, std::move(input));
    if (device) {
        const auto d3d12 = gpu::registerD3D12(process, device, gpu::makeShaderTranslator());
        gpu::registerDxgi(process, device, d3d12, windows, std::move(openSurface));
    }
    os::registerXAudio2(process, [](uint32_t sampleRate, uint32_t channels) {
        auto sink = std::make_unique<audio::AudioSink>(audio::AudioSink::Options{
            .sampleRate = static_cast<double>(sampleRate), .channels = channels});
        sink->start();
        return sink;
    });
}

} // namespace macx::app
