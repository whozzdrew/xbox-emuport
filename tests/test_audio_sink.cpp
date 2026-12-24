// Pulls audio through the real AVAudioEngine graph in offline mode, so no output device is needed:
// first written directly, then played by a guest through XAudio2.
#include "io_audio_input/audio_sink.hpp"
#include "os_hle/xaudio2_api.hpp"
#include "tests/check.hpp"
#include "tests/guest_caller.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using namespace macx;
using macx::audio::AudioSink;

namespace {

// Lets the test render from a sink that the guest's engine owns.
class SharedSink final : public audio::AudioOutput {
public:
    explicit SharedSink(std::shared_ptr<AudioSink> sink) : sink_(std::move(sink)) {}
    size_t write(const float* samples, size_t frames) override {
        return sink_->write(samples, frames);
    }
    size_t freeFrames() const override { return sink_->freeFrames(); }

private:
    std::shared_ptr<AudioSink> sink_;
};

void testGuestAudio() {
    std::shared_ptr<AudioSink> sink;
    os::GuestProcess process;
    test::GuestCaller guest(process);
    os::registerXAudio2(process, [&](uint32_t sampleRate, uint32_t channels) {
        sink = std::make_shared<AudioSink>(
            AudioSink::Options{.sampleRate = static_cast<double>(sampleRate),
                               .channels = channels,
                               .bufferFrames = 2048,
                               .offline = true});
        sink->start();
        return std::make_unique<SharedSink>(sink);
    });
    const GuestAddr out = guest.reserve(8);
    const auto result = [&] { return guest.memory().read<GuestAddr>(out); };
    CHECK(guest.import("xaudio2_9.dll", "XAudio2Create", {out, 0, 1}) == 0);
    const GuestAddr engine = result();
    CHECK(guest.hresult(7, {engine, out, 2, 48000, 0, 0, 0, 0}) == 0); // CreateMasteringVoice
    // WAVEFORMATEX: 16-bit mono PCM at 48 kHz
    const GuestAddr format =
        guest.put(std::array<uint32_t, 5>{0x00010001, 48000, 96000, 0x00100002, 0});
    CHECK(guest.hresult(5, {engine, out, format, 0, 2.0f, 0, 0, 0}) == 0); // CreateSourceVoice
    const GuestAddr voice = result();

    constexpr uint32_t kFrames = 5000;
    const GuestAddr data = guest.reserve(kFrames * 2);
    for (uint32_t i = 0; i < kFrames; ++i) {
        guest.memory().write(data + i * 2, static_cast<int16_t>(i + 1));
    }
    const GuestAddr buffer = guest.reserve(44); // XAUDIO2_BUFFER
    guest.memory().write<uint32_t>(buffer + 4, kFrames * 2);
    guest.memory().write<GuestAddr>(buffer + 8, data);
    CHECK(guest.hresult(21, {voice, buffer, 0}) == 0); // SubmitSourceBuffer
    CHECK(guest.hresult(19, {voice, 0, 0}) == 0);      // Start

    // Render only what is queued, so that there are no underruns and every sample must match.
    std::vector<float> heard;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (heard.size() < kFrames && std::chrono::steady_clock::now() < deadline) {
        if (sink->queuedFrames() < 256) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        std::array<float, 512> block;
        sink->renderOffline(block.data(), 256);
        for (size_t i = 0; i < 256; ++i) {
            if (block[i * 2] > 1e-6f) {
                heard.push_back(block[i * 2]);
            }
        }
    }
    float worst = heard.size() == kFrames ? 0.0f : 1.0f;
    for (size_t i = 0; i < std::min<size_t>(heard.size(), kFrames); ++i) {
        worst = std::max(worst, std::abs(heard[i] - static_cast<float>(i + 1) / 32768.0f));
    }
    std::printf("guest audio: %zu samples, largest error %g\n", heard.size(),
                static_cast<double>(worst));
    CHECK(worst < 1e-4f);
    CHECK(sink->underrunFrames() == 0);
}

} // namespace

int main() {
    AudioSink sink({.bufferFrames = 2048, .offline = true});
    sink.start();
    std::vector<int16_t> input(1000 * 2);
    for (size_t i = 0; i < 1000; ++i) {
        input[i * 2] = static_cast<int16_t>(i * 16);
        input[i * 2 + 1] = static_cast<int16_t>(-static_cast<int>(i) * 16);
    }
    CHECK(sink.write(input.data(), 1000) == 1000);
    CHECK(sink.queuedFrames() == 1000);

    std::vector<float> output(1536 * 2, -1.0f);
    sink.renderOffline(output.data(), 1536);
    float worst = 0;
    for (size_t i = 0; i < 1536; ++i) {
        const float expected = i < 1000 ? static_cast<float>(i * 16) / 32768.0f : 0.0f;
        worst = std::max({worst, std::abs(output[i * 2] - expected),
                          std::abs(output[i * 2 + 1] + expected)});
    }
    std::printf("largest sample error: %g\n", static_cast<double>(worst));
    CHECK(worst < 1e-4f);
    CHECK(sink.queuedFrames() == 0);
    CHECK(sink.underrunFrames() == 536);
    sink.stop();
    CHECK_THROWS(AudioSink({.channels = 6}), std::runtime_error);
    testGuestAudio();
    return macx::test::testResult();
}
