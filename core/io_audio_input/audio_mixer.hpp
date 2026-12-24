// Mixes any number of PCM voices into one stream. The voices behave like XAudio2 source voices:
// each has a queue of buffers with optional loops, a volume and a playback rate.
#pragma once

#include "io_audio_input/audio_output.hpp"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace macx::audio {

struct PcmFormat {
    enum class Encoding { Unsigned8, Signed16, Signed24, Signed32, Float32 };
    Encoding encoding = Encoding::Signed16;
    uint32_t channels = 2; // 1 or 2
    uint32_t sampleRate = 48000;

    uint32_t bytesPerSample() const;
    uint32_t bytesPerFrame() const { return bytesPerSample() * channels; }
};

// Whole samples only; a partial one at the end is ignored.
std::vector<float> decodePcm(PcmFormat::Encoding encoding, std::span<const uint8_t> bytes);

// Positions are in frames. A valid buffer satisfies
//   playBegin < playEnd <= the number of frames, and
//   loopBegin < loopEnd <= playEnd, and loopEnd > playBegin, if loopCount is not zero.
struct VoiceBuffer {
    static constexpr uint32_t kLoopForever = 0xFFFFFFFF;

    std::vector<float> samples; // Interleaved
    uint32_t playBegin = 0;
    uint32_t playEnd = 0;
    uint32_t loopBegin = 0;
    uint32_t loopEnd = 0;
    uint32_t loopCount = 0; // Times to go back from loopEnd to loopBegin.
    uint64_t context = 0;   // For the caller.
    bool endOfStream = false; // Resets the count of samples played once finished.
};

// Thread-safe.
class SourceVoice {
public:
    explicit SourceVoice(const PcmFormat& format);

    struct Status {
        uint64_t currentContext = 0; // Of the buffer being played, or 0.
        uint32_t buffersQueued = 0;  // Including the one being played.
        uint64_t samplesPlayed = 0;
    };

    void start();
    void stop(); // Keeps the position.
    void submit(VoiceBuffer buffer);
    // Drops queued buffers, except the one being played if the voice is running.
    void flush();
    void exitLoop(); // Finishes the current loop region and carries on past it.
    void setVolume(float volume);
    void setFrequencyRatio(float ratio);
    float volume() const;
    float frequencyRatio() const;
    Status status() const;
    const PcmFormat& format() const { return format_; }

    // Adds up to `frames` frames, resampled to `rate`, to stereo or mono interleaved `out`.
    void mixInto(float* out, size_t frames, uint32_t channels, uint32_t rate, float gain);

private:
    using Frame = std::array<float, 2>;
    bool nextFrame(Frame& frame);

    const PcmFormat format_;
    mutable std::mutex mutex_;
    std::deque<VoiceBuffer> queue_;
    uint32_t position_ = 0; // In the front buffer, once it has started.
    bool frontStarted_ = false;
    bool running_ = false;
    float volume_ = 1;
    float ratio_ = 1;
    uint64_t samplesPlayed_ = 0;
    // Linear interpolation between two neighbouring source frames.
    Frame current_{};
    Frame next_{};
    bool haveCurrent_ = false;
    bool haveNext_ = false;
    double phase_ = 0; // Of the next output frame, in source frames after current_.
};

// Thread-safe.
class Mixer {
public:
    Mixer(uint32_t sampleRate, uint32_t channels); // 1 or 2 channels

    uint32_t sampleRate() const { return sampleRate_; }
    uint32_t channels() const { return channels_; }

    void add(std::shared_ptr<SourceVoice> voice);
    void remove(const SourceVoice& voice);
    void setVolume(float volume);
    float volume() const;
    // While stopped, the output is silent and no voice advances.
    void setRunning(bool running);

    void mix(float* out, size_t frames); // Overwrites `out`.

private:
    const uint32_t sampleRate_;
    const uint32_t channels_;
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<SourceVoice>> voices_;
    float volume_ = 1;
    bool running_ = true;
};

// Keeps an output topped up from a mixer, on a thread of its own.
class MixerThread {
public:
    static constexpr size_t kQuantum = 480; // Frames mixed at a time: 10 ms at 48 kHz.

    MixerThread(std::shared_ptr<Mixer> mixer, std::unique_ptr<AudioOutput> output);
    ~MixerThread();
    MixerThread(const MixerThread&) = delete;
    MixerThread& operator=(const MixerThread&) = delete;

private:
    void run();

    std::shared_ptr<Mixer> mixer_;
    std::unique_ptr<AudioOutput> output_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool quit_ = false;
    std::thread thread_;
};

} // namespace macx::audio
