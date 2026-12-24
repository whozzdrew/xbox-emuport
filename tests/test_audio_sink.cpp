// Pulls audio through the real AVAudioEngine graph in offline mode, so no output device is needed.
#include "io_audio_input/audio_sink.hpp"
#include "tests/check.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

using macx::audio::AudioSink;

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
    return macx::test::testResult();
}
