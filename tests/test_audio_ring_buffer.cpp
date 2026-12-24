#include "io_audio_input/audio_ring_buffer.hpp"
#include "tests/check.hpp"

#include <thread>
#include <vector>

using macx::audio::AudioRingBuffer;

int main() {
    AudioRingBuffer ring(3, 2);
    CHECK(ring.capacity() == 4);
    const float input[10] = {0, 10, 1, 11, 2, 12, 3, 13, 4, 14};
    CHECK(ring.write(input, 5) == 4); // Full
    CHECK(ring.write(input, 1) == 0);
    float left[4] = {-1, -1, -1, -1};
    float right[4] = {-1, -1, -1, -1};
    float* outputs[2] = {left, right};
    CHECK(ring.readPlanar(outputs, 3) == 3);
    CHECK(left[2] == 2 && right[2] == 12 && left[3] == -1);
    CHECK(ring.write(input + 8, 1) == 1); // Wraps around.
    CHECK(ring.queued() == 2);
    CHECK(ring.readPlanar(outputs, 4) == 2);
    CHECK(left[0] == 3 && right[1] == 14);
    CHECK(ring.readPlanar(outputs, 4) == 0);

    // Every frame crosses between threads once, in order.
    constexpr size_t kFrames = 200000;
    AudioRingBuffer shared(64, 1);
    std::thread producer([&] {
        for (size_t sent = 0; sent < kFrames;) {
            float block[17];
            const size_t count = std::min<size_t>(17, kFrames - sent);
            for (size_t i = 0; i < count; ++i) {
                block[i] = static_cast<float>(sent + i);
            }
            const size_t written = shared.write(block, count);
            sent += written;
            if (written == 0) {
                std::this_thread::yield();
            }
        }
    });
    bool inOrder = true;
    for (size_t received = 0; received < kFrames;) {
        float block[23];
        float* const channels[1] = {block};
        const size_t count = shared.readPlanar(channels, 23);
        for (size_t i = 0; i < count; ++i) {
            inOrder = inOrder && block[i] == static_cast<float>(received + i);
        }
        received += count;
        if (count == 0) {
            std::this_thread::yield();
        }
    }
    producer.join();
    CHECK(inOrder);
    return macx::test::testResult();
}
