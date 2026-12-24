// Guest XAudio2: the audio API of the Xbox GDK and of Windows homebrew.
#pragma once

#include "io_audio_input/audio_output.hpp"
#include "os_hle/guest_process.hpp"

#include <cstdint>
#include <functional>
#include <memory>

namespace macx::os {

// Opens and starts an output. Throws std::runtime_error if there is no usable device.
using AudioOutputFactory = std::function<std::unique_ptr<audio::AudioOutput>(
    uint32_t sampleRate, uint32_t channels)>;

// Adds XAudio2Create, for XAudio2 2.8 and 2.9. Call before loading the image.
void registerXAudio2(GuestProcess& process, AudioOutputFactory openOutput);

} // namespace macx::os
