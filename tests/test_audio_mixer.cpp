#include "io_audio_input/audio_mixer.hpp"
#include "io_audio_input/audio_ring_buffer.hpp"
#include "tests/check.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <thread>

using namespace macx::audio;

namespace {

using Encoding = PcmFormat::Encoding;
constexpr PcmFormat kMono{Encoding::Float32, 1, 48000};
constexpr PcmFormat kStereo{Encoding::Float32, 2, 48000};

bool near(float a, float b) { return std::abs(a - b) < 1e-6f; }

VoiceBuffer whole(std::vector<float> samples, uint32_t channels = 1) {
    VoiceBuffer buffer;
    buffer.playEnd = static_cast<uint32_t>(samples.size() / channels);
    buffer.samples = std::move(samples);
    return buffer;
}
std::vector<float> render(SourceVoice& voice, size_t frames, uint32_t rate = 48000,
                          uint32_t channels = 1, float gain = 1) {
    std::vector<float> out(frames * channels);
    voice.mixInto(out.data(), frames, channels, rate, gain);
    return out;
}
using Samples = std::vector<float>;

void testDecode() {
    const uint8_t bytes[] = {0x00, 0x80, 0xFF, 0x7F, 0x00, 0x00, 0x00, 0x40};
    CHECK(decodePcm(Encoding::Unsigned8, std::span(bytes).first(2)) == (Samples{-1, 0}));
    CHECK(decodePcm(Encoding::Signed16, std::span(bytes).first(5)) ==
          (Samples{-1, 32767.0f / 32768.0f}));
    const uint8_t s24[] = {0, 0, 0x80, 0, 0, 0x40, 0xFF, 0xFF, 0xFF};
    const Samples d24 = decodePcm(Encoding::Signed24, s24);
    CHECK(d24[0] == -1 && near(d24[1], 0.5f) && d24[2] < 0 && d24[2] > -1e-6f);
    CHECK(decodePcm(Encoding::Signed32, std::span(bytes).subspan(4, 4)) == Samples{0.5f});
    CHECK(decodePcm(Encoding::Float32, std::span(bytes).subspan(4, 4)) == Samples{2});
}

void testQueue() {
    SourceVoice voice(kMono);
    VoiceBuffer first = whole({1, 2, 3});
    first.context = 11;
    VoiceBuffer second = whole({4, 5});
    second.context = 22;
    second.endOfStream = true;
    voice.submit(first);
    voice.submit(second);
    CHECK(render(voice, 2) == (Samples{0, 0})); // Not started
    CHECK(voice.status().buffersQueued == 2 && voice.status().currentContext == 11);
    voice.start();
    CHECK(render(voice, 4) == (Samples{1, 2, 3, 4})); // No gap
    CHECK(voice.status().buffersQueued == 1 && voice.status().currentContext == 22);
    voice.stop();
    CHECK(render(voice, 1) == Samples{0});
    voice.start();
    CHECK(render(voice, 3) == (Samples{5, 0, 0}));
    CHECK(voice.status().buffersQueued == 0 && voice.status().samplesPlayed == 0); // End of stream
    voice.submit(whole({6}));
    CHECK(render(voice, 2) == (Samples{6, 0}));
    CHECK(voice.status().samplesPlayed == 1);

    // Flushing spares the playing buffer only while the voice runs.
    voice.submit(whole({1, 2, 3, 4}));
    voice.submit(whole({9, 9}));
    render(voice, 1);
    voice.flush();
    CHECK(voice.status().buffersQueued == 1);
    voice.stop();
    voice.flush();
    CHECK(voice.status().buffersQueued == 0);
}

void testRangesAndLoops() {
    SourceVoice voice(kMono);
    voice.start();
    VoiceBuffer loop = whole({0, 1, 2, 3, 4, 5});
    loop.playBegin = 1;
    loop.playEnd = 5;
    loop.loopBegin = 2;
    loop.loopEnd = 4;
    loop.loopCount = 2;
    voice.submit(loop);
    CHECK(render(voice, 10) == (Samples{1, 2, 3, 2, 3, 2, 3, 4, 0, 0}));

    loop.loopCount = VoiceBuffer::kLoopForever;
    voice.submit(loop);
    render(voice, 1000);
    CHECK(voice.status().buffersQueued == 1);
    voice.exitLoop();
    CHECK(render(voice, 4) == (Samples{3, 4, 0, 0})); // The last frame rendered was a 2.
    CHECK(voice.status().buffersQueued == 0);
}

void testResampling() {
    SourceVoice half(PcmFormat{Encoding::Float32, 1, 24000});
    half.start();
    half.submit(whole({0, 2, 4}));
    CHECK(render(half, 7) == (Samples{0, 1, 2, 3, 4, 4, 0})); // Holds the last sample.

    SourceVoice fast(kMono);
    fast.setFrequencyRatio(2);
    fast.start();
    fast.submit(whole({0, 1, 2, 3, 4, 5}));
    CHECK(render(fast, 4) == (Samples{0, 2, 4, 0}));

    // 44.1 to 48 kHz: pitch and level survive, across buffer boundaries.
    SourceVoice sine(PcmFormat{Encoding::Float32, 1, 44100});
    sine.start();
    const auto at = [](double t) { return static_cast<float>(std::sin(2 * 3.14159265358979 * 440 * t)); };
    for (size_t start = 0; start < 44100; start += 1000) {
        Samples block(std::min<size_t>(1000, 44100 - start));
        for (size_t i = 0; i < block.size(); ++i) {
            block[i] = at(static_cast<double>(start + i) / 44100);
        }
        sine.submit(whole(block));
    }
    const Samples out = render(sine, 47000);
    float worst = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        worst = std::max(worst, std::abs(out[i] - at(static_cast<double>(i) / 48000)));
    }
    std::printf("44.1 kHz sine: largest error %g\n", static_cast<double>(worst));
    CHECK(worst < 1e-3f);
}

void testMixing() {
    Mixer mixer(48000, 2);
    const auto mono = std::make_shared<SourceVoice>(kMono);
    const auto stereo = std::make_shared<SourceVoice>(kStereo);
    mixer.add(mono);
    mixer.add(stereo);
    mono->submit(whole({0.5f, 0.5f, 0.5f}));
    stereo->submit(whole({0.25f, -0.25f, 0.25f, -0.25f, 0.25f, -0.25f}, 2));
    mono->setVolume(0.5f);
    mono->start();
    stereo->start();
    Samples out(2, 9.0f);
    mixer.mix(out.data(), 1);
    CHECK(out == (Samples{0.5f, 0}));
    mixer.setRunning(false);
    mixer.mix(out.data(), 1);
    CHECK(out == (Samples{0, 0}) && mono->status().samplesPlayed == 1);
    mixer.setRunning(true);
    mixer.setVolume(2);
    mixer.remove(*mono);
    mixer.mix(out.data(), 1);
    CHECK(out == (Samples{0.5f, -0.5f}));
    CHECK(render(*stereo, 1) == Samples{0}); // Left and right cancel in a mono mix.
}

struct RingOutput final : AudioOutput {
    std::shared_ptr<AudioRingBuffer> ring = std::make_shared<AudioRingBuffer>(1024, 1);
    size_t write(const float* samples, size_t frames) override {
        return ring->write(samples, frames);
    }
    size_t freeFrames() const override { return ring->capacity() - ring->queued(); }
};

void testThread() {
    const auto mixer = std::make_shared<Mixer>(48000, 1);
    const auto voice = std::make_shared<SourceVoice>(kMono);
    Samples ramp(20000);
    std::iota(ramp.begin(), ramp.end(), 1.0f);
    voice->submit(whole(ramp));
    voice->start();
    mixer->add(voice);
    auto output = std::make_unique<RingOutput>();
    const auto ring = output->ring;
    const MixerThread thread(mixer, std::move(output));

    // Consume as an audio callback would. Everything must arrive, in order, exactly once.
    Samples got;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (got.size() < ramp.size() && std::chrono::steady_clock::now() < deadline) {
        float block[256];
        float* planes[] = {block};
        const size_t count = ring->readPlanar(planes, 256);
        got.insert(got.end(), block, block + count);
        if (count == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }
    got.resize(std::min(got.size(), ramp.size()));
    CHECK(got == ramp);
}

} // namespace

int main() {
    testDecode();
    testQueue();
    testRangesAndLoops();
    testResampling();
    testMixing();
    testThread();
    return macx::test::testResult();
}
