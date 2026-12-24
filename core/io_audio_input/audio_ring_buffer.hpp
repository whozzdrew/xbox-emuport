// Lock-free ring of interleaved float frames for one producer thread and one consumer thread.
// Neither side blocks or allocates, so the consumer may be a real-time audio callback.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace macx::audio {

class AudioRingBuffer {
public:
    // Holds at least `minimumFrames`, rounded up to a power of two.
    AudioRingBuffer(size_t minimumFrames, size_t channels)
        : capacity_(std::bit_ceil(std::max<size_t>(minimumFrames, 1))), channels_(channels),
          samples_(capacity_ * channels) {}

    size_t capacity() const { return capacity_; }
    size_t channels() const { return channels_; }
    size_t queued() const {
        // Read before written: the other order could see a read position past the write position.
        const uint64_t read = read_.load(std::memory_order_acquire);
        return static_cast<size_t>(written_.load(std::memory_order_acquire) - read);
    }

    // Producer. Converts and appends up to `frames` frames, returning how many fitted.
    template <typename Sample, typename Convert>
    size_t write(const Sample* interleaved, size_t frames, Convert convert) {
        const uint64_t written = written_.load(std::memory_order_relaxed);
        const uint64_t read = read_.load(std::memory_order_acquire);
        const size_t count = std::min(frames, capacity_ - static_cast<size_t>(written - read));
        for (size_t frame = 0; frame < count; ++frame) {
            float* target = frameAt(written + frame);
            for (size_t channel = 0; channel < channels_; ++channel) {
                target[channel] = convert(interleaved[frame * channels_ + channel]);
            }
        }
        written_.store(written + count, std::memory_order_release);
        return count;
    }
    size_t write(const float* interleaved, size_t frames) {
        return write(interleaved, frames, [](float sample) { return sample; });
    }

    // Consumer. Removes up to `frames` frames into one array per channel, returning how many there
    // were. The rest of each array is untouched.
    size_t readPlanar(float* const* outputs, size_t frames) {
        const uint64_t read = read_.load(std::memory_order_relaxed);
        const uint64_t written = written_.load(std::memory_order_acquire);
        const size_t count = std::min(frames, static_cast<size_t>(written - read));
        for (size_t frame = 0; frame < count; ++frame) {
            const float* source = frameAt(read + frame);
            for (size_t channel = 0; channel < channels_; ++channel) {
                outputs[channel][frame] = source[channel];
            }
        }
        read_.store(read + count, std::memory_order_release);
        return count;
    }

private:
    float* frameAt(uint64_t position) {
        return samples_.data() + (position & (capacity_ - 1)) * channels_;
    }

    size_t capacity_;
    size_t channels_;
    std::vector<float> samples_;
    // Separate cache lines (128 bytes on Apple Silicon), so the threads do not contend.
    alignas(128) std::atomic<uint64_t> written_{0};
    alignas(128) std::atomic<uint64_t> read_{0};
};

} // namespace macx::audio
