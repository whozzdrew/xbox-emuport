#include "io_audio_input/audio_mixer.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

namespace macx::audio {
namespace {

template <typename Convert>
std::vector<float> decode(std::span<const uint8_t> bytes, size_t sampleSize, Convert convert) {
    std::vector<float> out(bytes.size() / sampleSize);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = convert(bytes.data() + i * sampleSize);
    }
    return out;
}

template <typename T>
T load(const uint8_t* bytes) {
    T value;
    std::memcpy(&value, bytes, sizeof(T));
    return value;
}

} // namespace

uint32_t PcmFormat::bytesPerSample() const {
    switch (encoding) {
    case Encoding::Unsigned8: return 1;
    case Encoding::Signed16: return 2;
    case Encoding::Signed24: return 3;
    case Encoding::Signed32:
    case Encoding::Float32: return 4;
    }
    return 1;
}

std::vector<float> decodePcm(PcmFormat::Encoding encoding, std::span<const uint8_t> bytes) {
    constexpr float kScale32 = 1.0f / 2147483648.0f;
    switch (encoding) {
    case PcmFormat::Encoding::Unsigned8:
        return decode(bytes, 1, [](const uint8_t* p) {
            return static_cast<float>(int{*p} - 128) / 128.0f;
        });
    case PcmFormat::Encoding::Signed16:
        return decode(bytes, 2, [](const uint8_t* p) {
            return static_cast<float>(load<int16_t>(p)) / 32768.0f;
        });
    case PcmFormat::Encoding::Signed24:
        return decode(bytes, 3, [](const uint8_t* p) {
            // Placed in the top three bytes, so that the sign bit is in the right position.
            const uint32_t raw = uint32_t{p[0]} << 8 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 24;
            return static_cast<float>(static_cast<int32_t>(raw)) * kScale32;
        });
    case PcmFormat::Encoding::Signed32:
        return decode(bytes, 4, [](const uint8_t* p) {
            return static_cast<float>(load<int32_t>(p)) * kScale32;
        });
    case PcmFormat::Encoding::Float32: return decode(bytes, 4, load<float>);
    }
    return {};
}

// --- SourceVoice ----------------------------------------------------------------------------------

SourceVoice::SourceVoice(const PcmFormat& format) : format_(format) {}

void SourceVoice::start() {
    std::lock_guard lock(mutex_);
    running_ = true;
}

void SourceVoice::stop() {
    std::lock_guard lock(mutex_);
    running_ = false;
}

void SourceVoice::submit(VoiceBuffer buffer) {
    std::lock_guard lock(mutex_);
    queue_.push_back(std::move(buffer));
}

void SourceVoice::flush() {
    std::lock_guard lock(mutex_);
    if (running_ && frontStarted_) {
        queue_.erase(queue_.begin() + 1, queue_.end());
    } else {
        queue_.clear();
        frontStarted_ = false;
    }
}

void SourceVoice::exitLoop() {
    std::lock_guard lock(mutex_);
    if (!queue_.empty()) {
        queue_.front().loopCount = 0;
    }
}

void SourceVoice::setVolume(float volume) {
    std::lock_guard lock(mutex_);
    volume_ = volume;
}

void SourceVoice::setFrequencyRatio(float ratio) {
    std::lock_guard lock(mutex_);
    ratio_ = ratio;
}

float SourceVoice::volume() const {
    std::lock_guard lock(mutex_);
    return volume_;
}

float SourceVoice::frequencyRatio() const {
    std::lock_guard lock(mutex_);
    return ratio_;
}

SourceVoice::Status SourceVoice::status() const {
    std::lock_guard lock(mutex_);
    return {queue_.empty() ? 0 : queue_.front().context, static_cast<uint32_t>(queue_.size()),
            samplesPlayed_};
}

// Takes one frame from the queue. Buffers follow each other without a gap.
bool SourceVoice::nextFrame(Frame& frame) {
    if (queue_.empty()) {
        return false;
    }
    VoiceBuffer& buffer = queue_.front();
    if (!frontStarted_) {
        frontStarted_ = true;
        position_ = buffer.playBegin;
    }
    const float* source = buffer.samples.data() + size_t{position_} * format_.channels;
    frame = {source[0], source[format_.channels - 1]}; // Mono goes to both sides.
    ++samplesPlayed_;
    ++position_;
    if (buffer.loopCount != 0 && position_ == buffer.loopEnd) {
        position_ = buffer.loopBegin;
        if (buffer.loopCount != VoiceBuffer::kLoopForever) {
            --buffer.loopCount;
        }
    } else if (position_ == buffer.playEnd) {
        if (buffer.endOfStream) {
            samplesPlayed_ = 0;
        }
        queue_.pop_front();
        frontStarted_ = false;
    }
    return true;
}

void SourceVoice::mixInto(float* out, size_t frames, uint32_t channels, uint32_t rate,
                          float gain) {
    std::lock_guard lock(mutex_);
    if (!running_) {
        return;
    }
    const float scale = gain * volume_;
    const double step = static_cast<double>(format_.sampleRate) * static_cast<double>(ratio_) /
                        static_cast<double>(rate);
    for (size_t i = 0; i < frames; ++i) {
        // Advance only now, not after the previous frame, so that status() never counts source
        // frames that have not been heard.
        while (haveCurrent_ && phase_ >= 1) {
            phase_ -= 1;
            if (haveNext_) {
                current_ = next_;
                haveNext_ = false;
            } else {
                haveCurrent_ = nextFrame(current_);
            }
        }
        if (!haveCurrent_) {
            phase_ = 0;
            haveCurrent_ = nextFrame(current_);
            if (!haveCurrent_) {
                return; // Starved: silence until more is submitted.
            }
        }
        if (phase_ > 0 && !haveNext_) {
            haveNext_ = nextFrame(next_);
        }
        // Past the last frame there is nothing to interpolate towards, so hold it.
        const Frame& target = haveNext_ ? next_ : current_;
        const auto blend = static_cast<float>(phase_);
        const float left = (current_[0] + (target[0] - current_[0]) * blend) * scale;
        const float right = (current_[1] + (target[1] - current_[1]) * blend) * scale;
        if (channels == 2) {
            out[i * 2] += left;
            out[i * 2 + 1] += right;
        } else {
            out[i] += (left + right) * 0.5f;
        }
        phase_ += step;
    }
}

// --- Mixer ----------------------------------------------------------------------------------------

Mixer::Mixer(uint32_t sampleRate, uint32_t channels)
    : sampleRate_(sampleRate), channels_(channels) {}

void Mixer::add(std::shared_ptr<SourceVoice> voice) {
    std::lock_guard lock(mutex_);
    voices_.push_back(std::move(voice));
}

void Mixer::remove(const SourceVoice& voice) {
    std::lock_guard lock(mutex_);
    std::erase_if(voices_, [&](const auto& candidate) { return candidate.get() == &voice; });
}

void Mixer::setVolume(float volume) {
    std::lock_guard lock(mutex_);
    volume_ = volume;
}

float Mixer::volume() const {
    std::lock_guard lock(mutex_);
    return volume_;
}

void Mixer::setRunning(bool running) {
    std::lock_guard lock(mutex_);
    running_ = running;
}

void Mixer::mix(float* out, size_t frames) {
    std::fill(out, out + frames * channels_, 0.0f);
    std::lock_guard lock(mutex_);
    if (running_) {
        for (const auto& voice : voices_) {
            voice->mixInto(out, frames, channels_, sampleRate_, volume_);
        }
    }
}

// --- MixerThread ----------------------------------------------------------------------------------

MixerThread::MixerThread(std::shared_ptr<Mixer> mixer, std::unique_ptr<AudioOutput> output)
    : mixer_(std::move(mixer)), output_(std::move(output)) {
    thread_ = std::thread([this] { run(); });
}

MixerThread::~MixerThread() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void MixerThread::run() {
    // The output drains in real time and cannot notify anyone, as its consumer may not block. Half
    // a quantum between checks keeps it full to within one.
    const std::chrono::duration<double> interval(static_cast<double>(kQuantum) / 2 /
                                                 mixer_->sampleRate());
    std::vector<float> block(kQuantum * mixer_->channels());
    std::unique_lock lock(mutex_);
    while (!quit_) {
        lock.unlock();
        while (output_->freeFrames() >= kQuantum) {
            mixer_->mix(block.data(), kQuantum);
            output_->write(block.data(), kQuantum);
        }
        lock.lock();
        wake_.wait_for(lock, interval, [this] { return quit_; });
    }
}

} // namespace macx::audio
