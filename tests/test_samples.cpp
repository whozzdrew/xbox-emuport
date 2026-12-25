// Runs the compiled samples in samples/gdk on the interpreter. They are built from the public
// mingw-w64 headers, so they check vtable orders and structure layouts independently of this code.
// Usage: test_samples d3d12_clear.exe xaudio2_tone.exe dxgi_window.exe window_input.exe
#include "common/log.hpp"
#include "gpu_dx12_metal/d3d12_com.hpp"
#include "gpu_dx12_metal/dxgi_com.hpp"
#include "io_audio_input/audio_ring_buffer.hpp"
#include "os_hle/xaudio2_api.hpp"
#include "tests/check.hpp"
#include "tests/host_device.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace macx;

namespace {

// Plays into memory: a thread drains the ring as an audio device would, only faster.
class CapturingOutput final : public audio::AudioOutput {
public:
    explicit CapturingOutput(std::vector<float>& captured)
        : captured_(captured), thread_([this] { drain(); }) {}
    ~CapturingOutput() override {
        stop_ = true;
        thread_.join();
    }
    size_t write(const float* samples, size_t frames) override {
        return ring_.write(samples, frames);
    }
    size_t freeFrames() const override { return ring_.capacity() - ring_.queued(); }

private:
    void drain() {
        for (bool last = false; !last;) {
            last = stop_; // One more pass after the last write.
            float left[512];
            float right[512];
            float* planes[] = {left, right};
            while (const size_t count = ring_.readPlanar(planes, 512)) {
                captured_.insert(captured_.end(), left, left + count);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    std::vector<float>& captured_;
    audio::AudioRingBuffer ring_{2048, 2};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Outcome {
    std::string output;
    std::optional<uint32_t> exitCode;
    std::vector<float> audio;
    test::HostScreen screen;
};

Outcome run(const char* path, std::shared_ptr<os::InputQueue> input = nullptr) {
    Outcome outcome;
    {
        os::GuestProcess process;
        process.setConsoleSink([&](std::string_view text) { outcome.output += text; });
        const auto device = std::make_shared<test::HostDevice>();
        device->signalDelay = std::chrono::milliseconds(1); // So that waits really wait.
        const auto d3d12 = gpu::registerD3D12(process, device, gpu::makeShaderTranslator());
        gpu::registerDxgi(process, device, d3d12, os::registerUser32(process, input),
                          [](uint32_t, uint32_t) { return std::make_shared<int>(); });
        os::registerXAudio2(process, [&](uint32_t, uint32_t) {
            return std::make_unique<CapturingOutput>(outcome.audio);
        });
        process.load(os::PeFile::open(path));
        const cpu::StopInfo stop = process.run();
        outcome.exitCode = process.exitCode();
        outcome.screen = *device->screen;
        std::printf("%s: %s", path, outcome.output.c_str());
        if (!outcome.exitCode) {
            std::printf("stopped: %s\n", stop.detail.c_str());
        }
    }
    return outcome;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: test_samples d3d12_clear.exe xaudio2_tone.exe dxgi_window.exe "
                             "window_input.exe\n");
        return 2;
    }
    const Outcome clear = run(argv[1]);
    CHECK(clear.exitCode == 0u);
    CHECK(clear.output.find("all pixels correct") != std::string::npos);

    const Outcome window = run(argv[3]);
    CHECK(window.exitCode == 0u);
    CHECK(window.output.find("presented every frame") != std::string::npos);
    // The last ten frames are magenta, in buffers that were resized halfway.
    CHECK(window.screen.frames == 180 && window.screen.width == 320 && window.screen.height == 180);
    const std::vector<uint8_t>& pixels = window.screen.pixels;
    CHECK(pixels.size() == 320 * 180 * 4 && pixels[0] == 255 && pixels[1] == 0 &&
          pixels[2] == 255 && pixels.back() == 255);

    // Input from another thread, after the guest has started to wait for it.
    const auto input = std::make_shared<os::InputQueue>();
    std::thread user;
    const auto script = [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        input->buttonDown(os::MouseButton::Left, {0.5, 0.25});
        input->mouseMove({0.75, 0.5});
        input->buttonUp(os::MouseButton::Left, {0.75, 0.5});
        input->wheel(-120, false, {0.75, 0.5});
        input->keyDown({0xA0, 0x2A});
        input->keyDown({'W', 0x11}, u'W');
        input->keyUp({'W', 0x11});
        input->releaseAll();
        input->keyDown({0x1B, 0x01}, 0x1B);
    };
    user = std::thread(script);
    const Outcome typed = run(argv[4], input);
    user.join();
    CHECK(typed.exitCode == 0u);
    CHECK(typed.output == "ready: click the viewport and press keys, Escape to quit\r\n"
                          "left button down at 320,90\r\ndrag at 480,180\r\n"
                          "left button up at 480,180\r\nwheel -120\r\n"
                          "key down 0x00000010 with shift\r\n"
                          "key down 0x00000057 with shift\r\ntyped W\r\n"
                          "key up 0x00000057 with shift\r\nkey up 0x00000010\r\n"
                          "key down 0x0000001b\r\nclosed\r\n");

    const Outcome tone = run(argv[2]);
    CHECK(tone.exitCode == 0u);
    // Half a second of 440 Hz at 48 kHz: 220 periods in 24000 frames, peaking at 5000/32768/2.
    size_t first = tone.audio.size();
    size_t last = 0;
    int periods = 0;
    float peak = 0;
    for (size_t i = 1; i < tone.audio.size(); ++i) {
        if (tone.audio[i] != 0) {
            first = std::min(first, i);
            last = i;
        }
        periods += tone.audio[i - 1] < 0 && tone.audio[i] >= 0 ? 1 : 0;
        peak = std::max(peak, tone.audio[i]);
    }
    std::printf("tone: %zu frames, %d periods, peak %g\n", last - first + 1, periods,
                static_cast<double>(peak));
    CHECK(last - first + 1 >= 23990 && last - first + 1 <= 24010);
    CHECK(periods >= 219 && periods <= 221);
    CHECK(std::abs(peak - 5000.0f / 65536.0f) < 1e-3f);
    return test::testResult();
}
