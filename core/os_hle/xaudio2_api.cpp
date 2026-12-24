#include "os_hle/xaudio2_api.hpp"

#include "common/log.hpp"
#include "io_audio_input/audio_mixer.hpp"
#include "os_hle/com.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace macx::os {
namespace {

constexpr uint32_t kInvalidCall = 0x88960001;       // XAUDIO2_E_INVALID_CALL
constexpr uint32_t kDeviceInvalidated = 0x88960004; // XAUDIO2_E_DEVICE_INVALIDATED

constexpr Guid kIidXAudio2_8 =
    makeGuid(0x60d8dac8, 0x5aa1, 0x4e8e, {0xb5, 0x97, 0x2f, 0x5e, 0x28, 0x83, 0xd4, 0x84});
constexpr Guid kIidXAudio2_9 =
    makeGuid(0x2b02e3cf, 0x2e0b, 0x4ec3, {0xbe, 0x45, 0x1b, 0x2a, 0x3f, 0xe7, 0x21, 0x0d});

constexpr uint32_t kMinSampleRate = 1000;
constexpr uint32_t kMaxSampleRate = 200000;
constexpr uint32_t kMaxQueuedBuffers = 64;
constexpr uint32_t kMaxBufferBytes = 0x80000000;
constexpr uint32_t kLoopInfinite = 255;
constexpr float kMaxVolume = 16777216.0f;
constexpr float kMinFrequencyRatio = 1.0f / 1024;
constexpr float kMaxFrequencyRatio = 1024.0f;

// xaudio2.h packs its structures to single bytes.
#pragma pack(push, 1)
struct WaveFormat { // WAVEFORMATEX
    uint16_t tag, channels;
    uint32_t samplesPerSecond, bytesPerSecond;
    uint16_t blockAlign, bitsPerSample, extraSize;
};
struct WaveFormatExtensible {
    WaveFormat format;
    uint16_t validBitsPerSample;
    uint32_t channelMask;
    Guid subFormat;
};
struct Buffer { // XAUDIO2_BUFFER
    uint32_t flags, audioBytes;
    GuestAddr audioData;
    uint32_t playBegin, playLength, loopBegin, loopLength, loopCount;
    uint64_t context;
};
struct VoiceState { // XAUDIO2_VOICE_STATE
    uint64_t currentContext;
    uint32_t buffersQueued;
    uint64_t samplesPlayed;
};
struct VoiceDetails { // XAUDIO2_VOICE_DETAILS
    uint32_t creationFlags, activeFlags, inputChannels, inputSampleRate;
};
struct VoiceSends { // XAUDIO2_VOICE_SENDS
    uint32_t count;
    GuestAddr sends;
};
struct SendDescriptor { // XAUDIO2_SEND_DESCRIPTOR
    uint32_t flags;
    GuestAddr voice;
};
#pragma pack(pop)
static_assert(sizeof(WaveFormat) == 18 && sizeof(WaveFormatExtensible) == 40);
static_assert(sizeof(Buffer) == 44 && offsetof(Buffer, playBegin) == 16 &&
              offsetof(Buffer, context) == 36);
static_assert(sizeof(VoiceState) == 20 && sizeof(VoiceDetails) == 16);
static_assert(sizeof(VoiceSends) == 12 && sizeof(SendDescriptor) == 12);

// Unlike most COM children, voices do not keep the engine alive: releasing it destroys them.
struct EngineObject final : ComObject {
    explicit EngineObject(ComRuntime& runtime) : com(runtime) {}
    ComRuntime& com;
    std::shared_ptr<audio::Mixer> mixer; // Exists while there is a mastering voice.
    std::unique_ptr<audio::MixerThread> thread;
    bool running = true;
    GuestAddr masteringVoice = 0;
    std::vector<GuestAddr> sourceVoices;

    void released() override {
        thread.reset();
        for (const GuestAddr voice : sourceVoices) {
            com.release(voice);
        }
        if (masteringVoice != 0) {
            com.release(masteringVoice);
        }
    }
};
struct VoiceObject : ComObject {
    GuestAddr engine = 0;
    VoiceDetails details{};
};
struct MasteringVoiceObject final : VoiceObject {};
struct SourceVoiceObject final : VoiceObject {
    std::shared_ptr<audio::SourceVoice> voice;
    float maxFrequencyRatio = 2;
};

void requireNow(uint32_t operationSet) {
    if (operationSet != 0) {
        throw UnimplementedSyscallException("deferred XAudio2 operation sets");
    }
}

class XAudio2 {
public:
    XAudio2(GuestProcess& process, const std::string& module, AudioOutputFactory openOutput)
        : com_(process, module), memory_(process.memory()), openOutput_(std::move(openOutput)) {
        defineEngine();
        defineVoices();
    }

    // HRESULT XAudio2Create(IXAudio2** out, UINT32 flags, XAUDIO2_PROCESSOR processor)
    void create(HleCall& call) {
        if (call.arg(0) == 0) {
            call.setReturn(hresult::kInvalidArg);
            return;
        }
        memory_.write<GuestAddr>(call.arg(0), 0); // Faults before anything is created.
        memory_.write(call.arg(0), com_.create("IXAudio2", std::make_unique<EngineObject>(com_)));
        call.setReturn(hresult::kOk);
    }

private:
    ComMethod method(const char* name, uint32_t (XAudio2::*body)(HleCall&)) {
        return {name, [this, body](HleCall& call) { call.setReturn((this->*body)(call)); }};
    }
    static ComMethod unimplemented(const char* name) { return {name, {}}; }

    void defineEngine() {
        com_.define({"IXAudio2",
                     {kIidXAudio2_8, kIidXAudio2_9},
                     {unimplemented("RegisterForCallbacks"),
                      unimplemented("UnregisterForCallbacks"),
                      method("CreateSourceVoice", &XAudio2::createSourceVoice),
                      unimplemented("CreateSubmixVoice"),
                      method("CreateMasteringVoice", &XAudio2::createMasteringVoice),
                      method("StartEngine", &XAudio2::startEngine),
                      {"StopEngine", [this](HleCall& call) { setRunning(call, false); }},
                      unimplemented("CommitChanges"),
                      unimplemented("GetPerformanceData"),
                      // Controls debug output only.
                      {"SetDebugConfiguration",
                       [this](HleCall& call) { com_.self<EngineObject>(call); }}}});
    }

    void defineVoices() {
        const auto voiceMethods = [this] { // IXAudio2Voice, which both kinds inherit
            return std::vector<ComMethod>{
                {"GetVoiceDetails",
                 [this](HleCall& call) {
                     memory_.write(call.arg(1), com_.self<VoiceObject>(call).details);
                 }},
                unimplemented("SetOutputVoices"),
                unimplemented("SetEffectChain"),
                unimplemented("EnableEffect"),
                unimplemented("DisableEffect"),
                unimplemented("GetEffectState"),
                unimplemented("SetEffectParameters"),
                unimplemented("GetEffectParameters"),
                unimplemented("SetFilterParameters"),
                unimplemented("GetFilterParameters"),
                unimplemented("SetOutputFilterParameters"),
                unimplemented("GetOutputFilterParameters"),
                method("SetVolume", &XAudio2::setVolume),
                {"GetVolume",
                 [this](HleCall& call) { memory_.write(call.arg(1), volumeOf(call.arg(0))); }},
                unimplemented("SetChannelVolumes"),
                unimplemented("GetChannelVolumes"),
                unimplemented("SetOutputMatrix"),
                unimplemented("GetOutputMatrix"),
                {"DestroyVoice", [this](HleCall& call) { destroyVoice(call); }},
            };
        };
        ComInterface source{"IXAudio2SourceVoice", {}, voiceMethods(), false};
        source.methods.insert(
            source.methods.end(),
            {method("Start", &XAudio2::start), method("Stop", &XAudio2::stop),
             method("SubmitSourceBuffer", &XAudio2::submitSourceBuffer),
             method("FlushSourceBuffers", &XAudio2::flushSourceBuffers),
             unimplemented("Discontinuity"), method("ExitLoop", &XAudio2::exitLoop),
             {"GetState", [this](HleCall& call) { getState(call); }},
             method("SetFrequencyRatio", &XAudio2::setFrequencyRatio),
             {"GetFrequencyRatio",
              [this](HleCall& call) {
                  memory_.write(call.arg(1), voice(call).voice->frequencyRatio());
              }},
             unimplemented("SetSourceSampleRate")});
        com_.define(std::move(source));

        ComInterface mastering{"IXAudio2MasteringVoice", {}, voiceMethods(), false};
        mastering.methods.push_back(unimplemented("GetChannelMask"));
        com_.define(std::move(mastering));
    }

    SourceVoiceObject& voice(const HleCall& call) const {
        return com_.self<SourceVoiceObject>(call);
    }

    // --- IXAudio2

    // (out, inputChannels, inputSampleRate, flags, deviceId, effectChain, category)
    uint32_t createMasteringVoice(HleCall& call) {
        constexpr uint32_t kDefaultRate = 48000;
        auto& engine = com_.self<EngineObject>(call);
        const uint32_t channels = call.arg32(2) != 0 ? call.arg32(2) : 2;
        const uint32_t rate = call.arg32(3) != 0 ? call.arg32(3) : kDefaultRate;
        if (call.arg(5) != 0 || call.arg(6) != 0) {
            throw UnimplementedSyscallException("choosing an audio device or adding effects");
        }
        if (channels > 2) {
            throw UnimplementedSyscallException("surround sound");
        }
        if (engine.masteringVoice != 0 || rate < kMinSampleRate || rate > kMaxSampleRate) {
            return kInvalidCall;
        }
        const GuestAddr out = call.arg(1);
        memory_.write<GuestAddr>(out, 0);

        std::unique_ptr<audio::AudioOutput> output;
        try {
            output = openOutput_(rate, channels);
        } catch (const std::runtime_error& error) {
            log(LogChannel::Audio, LogLevel::Error, error.what());
            return kDeviceInvalidated;
        }
        engine.mixer = std::make_shared<audio::Mixer>(rate, channels);
        engine.mixer->setRunning(engine.running);
        engine.thread = std::make_unique<audio::MixerThread>(engine.mixer, std::move(output));

        auto object = std::make_unique<MasteringVoiceObject>();
        object->engine = call.arg(0);
        object->details = {call.arg32(4), call.arg32(4), channels, rate};
        engine.masteringVoice =
            com_.create("IXAudio2MasteringVoice", std::move(object));
        memory_.write(out, engine.masteringVoice);
        return hresult::kOk;
    }

    std::optional<audio::PcmFormat> readFormat(GuestAddr address) const {
        constexpr uint16_t kPcm = 1;
        constexpr uint16_t kFloat = 3;
        constexpr uint16_t kExtensible = 0xFFFE;
        const auto format = memory_.read<WaveFormat>(address);
        uint32_t tag = format.tag;
        if (tag == kExtensible) {
            // The subformat of plain formats is their tag in a fixed GUID.
            const auto full = memory_.read<WaveFormatExtensible>(address);
            tag = full.subFormat.bytes[0];
            if (full.subFormat != makeGuid(tag, 0, 0x10, {0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71}) ||
                full.validBitsPerSample != format.bitsPerSample) {
                throw UnimplementedSyscallException("this WAVEFORMATEXTENSIBLE subformat");
            }
        }
        if (tag != kPcm && tag != kFloat) {
            throw UnimplementedSyscallException(strf("audio format tag 0x%x", tag));
        }
        if (format.channels > 2) {
            throw UnimplementedSyscallException("source voices with more than two channels");
        }
        using Encoding = audio::PcmFormat::Encoding;
        audio::PcmFormat out;
        out.channels = format.channels;
        out.sampleRate = format.samplesPerSecond;
        if (tag == kFloat && format.bitsPerSample == 32) {
            out.encoding = Encoding::Float32;
        } else if (tag == kPcm && format.bitsPerSample == 8) {
            out.encoding = Encoding::Unsigned8;
        } else if (tag == kPcm && format.bitsPerSample == 16) {
            out.encoding = Encoding::Signed16;
        } else if (tag == kPcm && format.bitsPerSample == 24) {
            out.encoding = Encoding::Signed24;
        } else if (tag == kPcm && format.bitsPerSample == 32) {
            out.encoding = Encoding::Signed32;
        } else {
            return std::nullopt;
        }
        if (out.channels == 0 || out.sampleRate < kMinSampleRate ||
            out.sampleRate > kMaxSampleRate || format.blockAlign != out.bytesPerFrame()) {
            return std::nullopt;
        }
        return out;
    }

    // (out, format, flags, maxFrequencyRatio, callback, sends, effectChain)
    uint32_t createSourceVoice(HleCall& call) {
        constexpr uint32_t kUseFilter = 0x8;
        auto& engine = com_.self<EngineObject>(call);
        if (call.arg(5) != 0) {
            throw UnimplementedSyscallException("XAudio2 voice callbacks");
        }
        if (call.arg(7) != 0 || (call.arg32(3) & kUseFilter) != 0) {
            throw UnimplementedSyscallException("XAudio2 effects and filters");
        }
        const float maxRatio = call.argFloat(4);
        const auto format = readFormat(call.arg(2));
        if (!engine.mixer || !format ||
            !(maxRatio >= kMinFrequencyRatio && maxRatio <= kMaxFrequencyRatio)) {
            return kInvalidCall;
        }
        if (call.arg(6) != 0) { // Sending to the mastering voice alone is also the default.
            const auto sends = memory_.read<VoiceSends>(call.arg(6));
            const auto send =
                sends.count == 1 ? memory_.read<SendDescriptor>(sends.sends) : SendDescriptor{};
            if (send.voice != engine.masteringVoice || send.flags != 0) {
                throw UnimplementedSyscallException("XAudio2 voice sends");
            }
        }
        const GuestAddr out = call.arg(1);
        memory_.write<GuestAddr>(out, 0);

        auto object = std::make_unique<SourceVoiceObject>();
        object->engine = call.arg(0);
        object->details = {call.arg32(3), call.arg32(3), format->channels, format->sampleRate};
        object->voice = std::make_shared<audio::SourceVoice>(*format);
        object->maxFrequencyRatio = maxRatio;
        engine.mixer->add(object->voice);
        const GuestAddr created = com_.create("IXAudio2SourceVoice", std::move(object));
        engine.sourceVoices.push_back(created);
        memory_.write(out, created);
        return hresult::kOk;
    }

    void setRunning(HleCall& call, bool running) {
        auto& engine = com_.self<EngineObject>(call);
        engine.running = running;
        if (engine.mixer) {
            engine.mixer->setRunning(running);
        }
    }
    uint32_t startEngine(HleCall& call) {
        setRunning(call, true);
        return hresult::kOk;
    }

    // --- Voices

    void destroyVoice(HleCall& call) {
        const GuestAddr address = call.arg(0);
        auto& object = com_.self<VoiceObject>(call);
        auto& engine = com_.get<EngineObject>(object.engine);
        if (address == engine.masteringVoice) {
            if (!engine.sourceVoices.empty()) {
                // XAudio2 refuses this too, and has no way to say so.
                log(LogChannel::Audio, LogLevel::Error,
                    "DestroyVoice on a mastering voice that source voices still use");
                return;
            }
            engine.thread.reset();
            engine.mixer.reset();
            engine.masteringVoice = 0;
        } else {
            engine.mixer->remove(*com_.get<SourceVoiceObject>(address).voice);
            std::erase(engine.sourceVoices, address);
        }
        com_.release(address);
    }

    float volumeOf(GuestAddr address) const {
        const auto& object = com_.get<VoiceObject>(address);
        const auto* source = dynamic_cast<const SourceVoiceObject*>(&object);
        return source != nullptr ? source->voice->volume()
                                 : com_.get<EngineObject>(object.engine).mixer->volume();
    }

    uint32_t setVolume(HleCall& call) { // (volume, operationSet)
        auto& object = com_.self<VoiceObject>(call);
        const float volume = call.argFloat(1);
        requireNow(call.arg32(2));
        if (!(volume >= -kMaxVolume && volume <= kMaxVolume)) {
            return kInvalidCall;
        }
        if (auto* source = dynamic_cast<SourceVoiceObject*>(&object)) {
            source->voice->setVolume(volume);
        } else {
            com_.get<EngineObject>(object.engine).mixer->setVolume(volume);
        }
        return hresult::kOk;
    }

    uint32_t start(HleCall& call) { // (flags, operationSet)
        requireNow(call.arg32(2));
        voice(call).voice->start();
        return hresult::kOk;
    }
    uint32_t stop(HleCall& call) { // (flags, operationSet). Without effects there are no tails.
        requireNow(call.arg32(2));
        voice(call).voice->stop();
        return hresult::kOk;
    }

    uint32_t submitSourceBuffer(HleCall& call) { // (buffer, wmaBuffer)
        constexpr uint32_t kEndOfStream = 0x40;
        audio::SourceVoice& target = *voice(call).voice;
        if (call.arg(2) != 0) {
            throw UnimplementedSyscallException("xWMA buffers");
        }
        const auto source = memory_.read<Buffer>(call.arg(1));
        const uint32_t frameSize = target.format().bytesPerFrame();
        if (source.audioBytes == 0 || source.audioBytes > kMaxBufferBytes ||
            source.audioBytes % frameSize != 0 ||
            target.status().buffersQueued >= kMaxQueuedBuffers) {
            return kInvalidCall;
        }

        const uint32_t frames = source.audioBytes / frameSize;
        audio::VoiceBuffer buffer;
        buffer.context = source.context;
        buffer.endOfStream = (source.flags & kEndOfStream) != 0;
        buffer.playBegin = source.playBegin;
        if (source.playBegin >= frames || source.playLength > frames - source.playBegin) {
            return kInvalidCall;
        }
        buffer.playEnd = source.playLength != 0 ? source.playBegin + source.playLength : frames;
        if (source.loopCount == 0) {
            if (source.loopBegin != 0 || source.loopLength != 0) {
                return kInvalidCall;
            }
        } else {
            if (source.loopCount > kLoopInfinite || source.loopBegin >= buffer.playEnd ||
                source.loopLength > buffer.playEnd - source.loopBegin) {
                return kInvalidCall;
            }
            buffer.loopBegin = source.loopBegin;
            buffer.loopEnd =
                source.loopLength != 0 ? source.loopBegin + source.loopLength : buffer.playEnd;
            if (buffer.loopEnd <= buffer.playBegin) {
                return kInvalidCall;
            }
            buffer.loopCount = source.loopCount == kLoopInfinite
                                   ? audio::VoiceBuffer::kLoopForever
                                   : source.loopCount;
        }

        // Copied, because the mixer runs while the guest does and must not touch its page tables.
        // XAudio2 forbids changing a queued buffer, so a program cannot tell the difference. In
        // chunks, so that a bogus size faults instead of allocating gigabytes first.
        constexpr uint32_t kChunk = 65536 / 12 * 12; // Whole samples in every encoding.
        std::vector<uint8_t> chunk;
        for (uint32_t done = 0; done < source.audioBytes; done += kChunk) {
            chunk.resize(std::min(kChunk, source.audioBytes - done));
            memory_.readBytes(source.audioData + done, chunk.data(), chunk.size());
            const std::vector<float> samples =
                audio::decodePcm(target.format().encoding, chunk);
            buffer.samples.insert(buffer.samples.end(), samples.begin(), samples.end());
        }
        target.submit(std::move(buffer));
        return hresult::kOk;
    }

    uint32_t flushSourceBuffers(HleCall& call) {
        voice(call).voice->flush();
        return hresult::kOk;
    }
    uint32_t exitLoop(HleCall& call) { // (operationSet)
        requireNow(call.arg32(1));
        voice(call).voice->exitLoop();
        return hresult::kOk;
    }

    void getState(HleCall& call) { // (state, flags)
        constexpr uint32_t kNoSamplesPlayed = 0x100;
        const audio::SourceVoice::Status status = voice(call).voice->status();
        const bool skipSamples = (call.arg32(2) & kNoSamplesPlayed) != 0;
        memory_.write(call.arg(1), VoiceState{status.currentContext, status.buffersQueued,
                                              skipSamples ? 0 : status.samplesPlayed});
    }

    uint32_t setFrequencyRatio(HleCall& call) { // (ratio, operationSet)
        auto& object = voice(call);
        const float ratio = call.argFloat(1);
        requireNow(call.arg32(2));
        if (!(ratio > 0)) {
            return kInvalidCall;
        }
        object.voice->setFrequencyRatio(
            std::clamp(ratio, kMinFrequencyRatio, object.maxFrequencyRatio));
        return hresult::kOk;
    }

    ComRuntime com_;
    GuestMemory& memory_;
    AudioOutputFactory openOutput_;
};

} // namespace

void registerXAudio2(GuestProcess& process, AudioOutputFactory openOutput) {
    for (const char* module : {"xaudio2_9.dll", "xaudio2_9redist.dll", "xaudio2_8.dll"}) {
        // Owned by the dispatch table through this closure, and so destroyed with the process.
        const auto xaudio2 = std::make_shared<XAudio2>(process, module, openOutput);
        process.hle().add(module, "XAudio2Create",
                          [xaudio2](HleCall& call) { xaudio2->create(call); });
    }
}

} // namespace macx::os
