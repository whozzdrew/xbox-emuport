// Where mixed audio goes: a queue that something else drains in real time.
#pragma once

#include <cstddef>

namespace macx::audio {

class AudioOutput {
public:
    virtual ~AudioOutput() = default;
    // Appends interleaved frames without blocking, returning how many fitted.
    virtual size_t write(const float* interleaved, size_t frames) = 0;
    virtual size_t freeFrames() const = 0;
};

} // namespace macx::audio
