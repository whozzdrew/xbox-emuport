// PCM output through AVAudioEngine. Plain C++ so that non-Objective-C code can include it.
#pragma once

#include "io_audio_input/audio_output.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace macx::audio {

class AudioSink final : public AudioOutput {
public:
    struct Options {
        double sampleRate = 48000; // Resampled to the output device's rate if they differ.
        uint32_t channels = 2;
        size_t bufferFrames = 4096; // Rounded up to a power of two. About 85 ms at 48 kHz.
        // Render on request through renderOffline() instead of to the output device.
        bool offline = false;
    };

    // Throws std::runtime_error if the audio engine cannot be set up.
    AudioSink() : AudioSink(Options{}) {}
    explicit AudioSink(const Options& options);
    ~AudioSink() override;
    AudioSink(const AudioSink&) = delete;
    AudioSink& operator=(const AudioSink&) = delete;

    void start(); // Throws std::runtime_error, for instance if there is no output device.
    void stop();

    // Queue interleaved frames, returning how many fitted. Never block. One thread at a time.
    size_t write(const float* interleaved, size_t frames) override;
    size_t write(const int16_t* interleaved, size_t frames);

    size_t queuedFrames() const;
    size_t freeFrames() const override;
    // Frames of silence played because the queue ran dry.
    uint64_t underrunFrames() const;

    // Offline mode only: pulls `frames` interleaved frames through the engine.
    void renderOffline(float* interleaved, size_t frames);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace macx::audio
