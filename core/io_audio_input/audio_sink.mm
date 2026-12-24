#include "io_audio_input/audio_sink.hpp"

#include "common/log.hpp"
#include "io_audio_input/audio_ring_buffer.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>

#if !__has_feature(objc_arc)
#error "audio_sink.mm requires ARC (-fobjc-arc)"
#endif

namespace macx::audio {
namespace {

constexpr uint32_t kMaxChannels = 8;
constexpr AVAudioFrameCount kOfflineChunk = 512;

// What the render callback touches. Owned jointly with the callback block.
struct Stream {
    Stream(size_t frames, size_t channels) : ring(frames, channels) {}
    AudioRingBuffer ring;
    std::atomic<uint64_t> underrun{0};
};

// Real-time thread: no locks, allocation, logging or Objective-C messages.
OSStatus render(Stream& stream, BOOL* isSilence, AVAudioFrameCount frames,
                AudioBufferList* output) {
    std::array<float*, kMaxChannels> channels{};
    const size_t count = std::min<size_t>(output->mNumberBuffers, stream.ring.channels());
    for (size_t i = 0; i < count; ++i) {
        channels[i] = static_cast<float*>(output->mBuffers[i].mData);
    }
    const size_t got = stream.ring.readPlanar(channels.data(), frames);
    for (size_t i = 0; i < count; ++i) {
        std::fill(channels[i] + got, channels[i] + frames, 0.0f);
    }
    if (got < frames) {
        stream.underrun.fetch_add(frames - got, std::memory_order_relaxed);
    }
    *isSilence = got == 0;
    return noErr;
}

[[noreturn]] void fail(const char* what, NSError* error) {
    throw std::runtime_error(std::string(what) + ": " +
                             (error != nil ? error.localizedDescription.UTF8String : "unknown"));
}

} // namespace

struct AudioSink::Impl : std::enable_shared_from_this<AudioSink::Impl> {
    explicit Impl(const Options& options)
        : stream(std::make_shared<Stream>(options.bufferFrames, options.channels)),
          offline(options.offline) {
        format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:options.sampleRate
                                                                channels:options.channels];
        engine = [[AVAudioEngine alloc] init];
        if (offline) {
            NSError* error = nil;
            if (![engine enableManualRenderingMode:AVAudioEngineManualRenderingModeOffline
                                            format:format
                                 maximumFrameCount:kOfflineChunk
                                             error:&error]) {
                fail("cannot enable offline rendering", error);
            }
        }
        const std::shared_ptr<Stream> shared = stream;
        source = [[AVAudioSourceNode alloc]
            initWithFormat:format
               renderBlock:^OSStatus(BOOL* isSilence, const AudioTimeStamp*,
                                     AVAudioFrameCount frames, AudioBufferList* output) {
                 return render(*shared, isSilence, frames, output);
               }];
        [engine attachNode:source];
        [engine connect:source to:engine.mainMixerNode format:format];
    }

    void observeConfigurationChanges() {
        // Plugging in headphones, for instance, stops the engine. Restart it on the new device.
        const std::weak_ptr<Impl> weak = weak_from_this();
        observer = [NSNotificationCenter.defaultCenter
            addObserverForName:AVAudioEngineConfigurationChangeNotification
                        object:engine
                         queue:NSOperationQueue.mainQueue
                    usingBlock:^(NSNotification*) {
                      const auto self = weak.lock();
                      if (!self || !self->running) {
                          return;
                      }
                      [self->engine connect:self->source
                                         to:self->engine.mainMixerNode
                                     format:self->format];
                      NSError* error = nil;
                      if (![self->engine startAndReturnError:&error]) {
                          log(LogChannel::Audio, LogLevel::Error,
                              strf("cannot restart audio after a device change: %s",
                                   error.localizedDescription.UTF8String));
                      }
                    }];
    }

    std::shared_ptr<Stream> stream;
    bool offline;
    std::atomic<bool> running{false};
    AVAudioFormat* format = nil;
    AVAudioEngine* engine = nil;
    AVAudioSourceNode* source = nil;
    id observer = nil;
};

AudioSink::AudioSink(const Options& options) {
    if (options.channels == 0 || options.channels > 2) {
        // More channels need an explicit speaker layout.
        throw std::runtime_error("only mono and stereo audio are implemented");
    }
    impl_ = std::make_shared<Impl>(options);
    impl_->observeConfigurationChanges();
}

AudioSink::~AudioSink() {
    stop();
    [NSNotificationCenter.defaultCenter removeObserver:impl_->observer];
}

void AudioSink::start() {
    NSError* error = nil;
    if (![impl_->engine startAndReturnError:&error]) {
        fail("cannot start audio", error);
    }
    impl_->running = true;
}

void AudioSink::stop() {
    impl_->running = false;
    [impl_->engine stop];
}

size_t AudioSink::write(const float* interleaved, size_t frames) {
    return impl_->stream->ring.write(interleaved, frames);
}

size_t AudioSink::write(const int16_t* interleaved, size_t frames) {
    return impl_->stream->ring.write(interleaved, frames, [](int16_t sample) {
        return static_cast<float>(sample) / 32768.0f;
    });
}

size_t AudioSink::queuedFrames() const {
    return impl_->stream->ring.queued();
}

size_t AudioSink::freeFrames() const {
    return impl_->stream->ring.capacity() - impl_->stream->ring.queued();
}

uint64_t AudioSink::underrunFrames() const {
    return impl_->stream->underrun.load(std::memory_order_relaxed);
}

void AudioSink::renderOffline(float* interleaved, size_t frames) {
    if (!impl_->offline) {
        throw std::logic_error("renderOffline needs an offline sink");
    }
    AVAudioPCMBuffer* buffer =
        [[AVAudioPCMBuffer alloc] initWithPCMFormat:impl_->engine.manualRenderingFormat
                                      frameCapacity:kOfflineChunk];
    const size_t channels = impl_->stream->ring.channels();
    for (size_t done = 0; done < frames;) {
        const auto chunk = static_cast<AVAudioFrameCount>(
            std::min<size_t>(frames - done, kOfflineChunk));
        NSError* error = nil;
        const AVAudioEngineManualRenderingStatus status =
            [impl_->engine renderOffline:chunk toBuffer:buffer error:&error];
        if (status != AVAudioEngineManualRenderingStatusSuccess || buffer.frameLength == 0) {
            fail("offline rendering failed", error);
        }
        for (size_t frame = 0; frame < buffer.frameLength; ++frame) {
            for (size_t channel = 0; channel < channels; ++channel) {
                interleaved[(done + frame) * channels + channel] =
                    buffer.floatChannelData[channel][frame];
            }
        }
        done += buffer.frameLength;
    }
}

} // namespace macx::audio
