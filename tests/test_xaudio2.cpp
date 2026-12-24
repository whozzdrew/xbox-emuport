// Drives XAudio2 through its guest vtables, down to samples in the ring buffer.
#include "common/log.hpp"
#include "io_audio_input/audio_ring_buffer.hpp"
#include "os_hle/com.hpp"
#include "os_hle/xaudio2_api.hpp"
#include "tests/check.hpp"
#include "tests/guest_caller.hpp"

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

using namespace macx;
using namespace macx::os;

namespace {

constexpr uint32_t kInvalidCall = 0x88960001;
constexpr uint32_t kDeviceInvalidated = 0x88960004;

// Vtable positions, from the public xaudio2.h.
namespace engine {
enum : size_t { CreateSourceVoice = 5, CreateSubmixVoice, CreateMasteringVoice, StartEngine, StopEngine };
}
namespace voice {
enum : size_t {
    GetVoiceDetails = 0, SetVolume = 12, GetVolume = 13, DestroyVoice = 18, Start = 19, Stop,
    SubmitSourceBuffer, FlushSourceBuffers, Discontinuity, ExitLoop, GetState, SetFrequencyRatio,
    GetFrequencyRatio,
};
}

struct RingOutput final : audio::AudioOutput {
    explicit RingOutput(std::shared_ptr<audio::AudioRingBuffer> r) : ring(std::move(r)) {}
    std::shared_ptr<audio::AudioRingBuffer> ring;
    size_t write(const float* samples, size_t frames) override {
        return ring->write(samples, frames);
    }
    size_t freeFrames() const override { return ring->capacity() - ring->queued(); }
};

struct Fixture {
    GuestProcess process;
    test::GuestCaller guest{process};
    std::shared_ptr<audio::AudioRingBuffer> ring;
    bool noDevice = false;
    GuestAddr out = guest.reserve(8);
    GuestAddr xaudio = 0;

    Fixture() {
        registerXAudio2(process, [this](uint32_t, uint32_t channels) {
            if (noDevice) {
                throw std::runtime_error("no device");
            }
            ring = std::make_shared<audio::AudioRingBuffer>(4096, channels);
            return std::make_unique<RingOutput>(ring);
        });
        CHECK(guest.import("xaudio2_9.dll", "XAudio2Create", {out, 0, 1}) == 0);
        xaudio = result();
    }
    GuestAddr result() { return guest.memory().read<GuestAddr>(out); }
    uint32_t mastering(uint32_t channels = 2, uint32_t rate = 48000) {
        return guest.hresult(engine::CreateMasteringVoice,
                             {xaudio, out, channels, rate, 0, 0, 0, 0});
    }
    GuestAddr format(uint16_t tag, uint16_t channels, uint32_t rate, uint16_t bits) {
        const GuestAddr address = guest.reserve(18);
        const auto align = static_cast<uint16_t>(channels * bits / 8);
        guest.memory().write(address, tag);
        guest.memory().write(address + 2, channels);
        guest.memory().write(address + 4, rate);
        guest.memory().write(address + 8, rate * align);
        guest.memory().write(address + 12, align);
        guest.memory().write(address + 14, bits);
        return address;
    }
    uint32_t source(GuestAddr waveFormat, float maxRatio = 2) {
        return guest.hresult(engine::CreateSourceVoice,
                             {xaudio, out, waveFormat, 0, maxRatio, 0, 0, 0});
    }
    // XAUDIO2_BUFFER
    GuestAddr buffer(GuestAddr data, uint32_t bytes, uint32_t flags = 0, uint64_t context = 0,
                     std::array<uint32_t, 5> regions = {}) {
        const GuestAddr address = guest.reserve(44);
        guest.memory().write(address, flags);
        guest.memory().write(address + 4, bytes);
        guest.memory().write(address + 8, data);
        guest.memory().write(address + 16, regions);
        guest.memory().write(address + 36, context);
        return address;
    }
    // Reads until `frames` non-silent frames have arrived.
    std::vector<std::array<float, 2>> collect(size_t frames) {
        std::vector<std::array<float, 2>> got;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (got.size() < frames && std::chrono::steady_clock::now() < deadline) {
            float left[256];
            float right[256];
            float* planes[] = {left, right};
            const size_t count = ring->readPlanar(planes, 256);
            for (size_t i = 0; i < count; ++i) {
                if (left[i] != 0 || right[i] != 0) {
                    got.push_back({left[i], right[i]});
                }
            }
            if (count == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        return got;
    }
};

void testPlayback() {
    Fixture f;
    test::GuestCaller& guest = f.guest;
    CHECK(f.mastering() == 0);
    const GuestAddr master = f.result();
    CHECK(f.source(f.format(1, 2, 48000, 16)) == 0);
    const GuestAddr voice = f.result();

    constexpr uint32_t kFrames = 6000; // More than the ring holds.
    const GuestAddr data = guest.reserve(kFrames * 4);
    for (uint32_t i = 0; i < kFrames; ++i) {
        guest.memory().write(data + i * 4, static_cast<int16_t>(i + 1));
        guest.memory().write(data + i * 4 + 2, static_cast<int16_t>(-static_cast<int>(i) - 1));
    }
    CHECK(guest.hresult(voice::SubmitSourceBuffer,
                        {voice, f.buffer(data, kFrames * 4, 0, 0x1234), 0}) == 0);
    // Submission copies, so this must not be heard.
    guest.memory().write<uint32_t>(data, 0);
    const GuestAddr state = guest.reserve(20);
    guest.method(voice::GetState, {voice, state, 0});
    CHECK(guest.memory().read<uint64_t>(state) == 0x1234);
    CHECK(guest.memory().read<uint32_t>(state + 8) == 1);
    CHECK(guest.memory().read<uint64_t>(state + 12) == 0);

    CHECK(guest.hresult(voice::SetVolume, {master, 0.5f, 0}) == 0);
    CHECK(guest.hresult(voice::Start, {voice, 0, 0}) == 0);
    const auto got = f.collect(kFrames);
    bool exact = got.size() == kFrames;
    for (size_t i = 0; exact && i < got.size(); ++i) {
        const float expected = static_cast<float>(i + 1) / 65536.0f;
        exact = got[i][0] == expected && got[i][1] == -expected;
    }
    CHECK(exact);
    guest.method(voice::GetState, {voice, state, 0});
    CHECK(guest.memory().read<uint64_t>(state) == 0);
    CHECK(guest.memory().read<uint32_t>(state + 8) == 0);
    CHECK(guest.memory().read<uint64_t>(state + 12) == kFrames);
    guest.method(voice::GetState, {voice, state, 0x100});
    CHECK(guest.memory().read<uint64_t>(state + 12) == 0);

    const GuestAddr value = guest.reserve(16);
    guest.method(voice::GetVolume, {master, value});
    CHECK(guest.memory().read<float>(value) == 0.5f);
    CHECK(guest.hresult(voice::SetFrequencyRatio, {voice, 8.0f, 0}) == 0);
    guest.method(voice::GetFrequencyRatio, {voice, value});
    CHECK(guest.memory().read<float>(value) == 2.0f); // Clamped to the maximum at creation.
    guest.method(voice::GetVoiceDetails, {voice, value});
    CHECK(guest.memory().read<uint32_t>(value + 8) == 2);
    CHECK(guest.memory().read<uint32_t>(value + 12) == 48000);

    guest.method(voice::DestroyVoice, {master}); // Refused while a voice uses it.
    CHECK(guest.hresult(voice::Stop, {voice, 0, 0}) == 0);
    guest.method(voice::DestroyVoice, {voice});
    guest.method(voice::DestroyVoice, {master});
    CHECK_THROWS(guest.method(voice::DestroyVoice, {master}), std::runtime_error);
    CHECK(f.mastering(1, 44100) == 0); // And another can replace it.
    CHECK(guest.release(f.xaudio) == 0);
}

void testLoops() {
    Fixture f;
    CHECK(f.mastering() == 0);
    CHECK(f.source(f.format(3, 1, 48000, 32)) == 0);
    const GuestAddr voice = f.result();
    const GuestAddr data = f.guest.put(std::array<float, 4>{1, 2, 3, 4});
    // Play 1..3 with 2..3 repeated once.
    CHECK(f.guest.hresult(voice::SubmitSourceBuffer,
                          {voice, f.buffer(data, 16, 0x40, 0, {0, 3, 1, 2, 1}), 0}) == 0);
    CHECK(f.guest.hresult(voice::Start, {voice, 0, 0}) == 0);
    const auto got = f.collect(5);
    CHECK(got.size() == 5 && got[0][0] == 1 && got[1][0] == 2 && got[2][0] == 3 &&
          got[3][0] == 2 && got[4][0] == 3 && got[4][1] == 3);

    // Releasing the engine destroys its voices.
    CHECK(f.guest.release(f.xaudio) == 0);
    CHECK_THROWS(f.guest.hresult(voice::Start, {voice, 0, 0}), std::runtime_error);
}

void testErrors() {
    Fixture f;
    test::GuestCaller& guest = f.guest;
    const GuestAddr good = f.format(1, 1, 48000, 16);
    CHECK(f.source(good) == kInvalidCall); // No mastering voice yet
    f.noDevice = true;
    CHECK(f.mastering() == kDeviceInvalidated);
    f.noDevice = false;
    CHECK(f.mastering() == 0);
    CHECK(f.mastering() == kInvalidCall);
    CHECK(f.source(f.format(1, 1, 48000, 12)) == kInvalidCall);
    CHECK(f.source(f.format(1, 1, 10, 16)) == kInvalidCall);
    CHECK(f.source(good, 0.0f) == kInvalidCall);
    CHECK_THROWS(f.source(f.format(2, 1, 48000, 4)), UnimplementedSyscallException); // ADPCM
    CHECK_THROWS(f.source(f.format(1, 6, 48000, 16)), UnimplementedSyscallException);
    CHECK_THROWS(guest.hresult(engine::CreateSourceVoice,
                               {f.xaudio, f.out, good, 0, 2.0f, 0x1000, 0, 0}),
                 UnimplementedSyscallException); // Callbacks
    CHECK_THROWS(guest.hresult(engine::CreateSubmixVoice, {f.xaudio}),
                 UnimplementedSyscallException);

    CHECK(f.source(good) == 0);
    const GuestAddr voice = f.result();
    const GuestAddr data = guest.reserve(64);
    const auto submit = [&](uint32_t bytes, std::array<uint32_t, 5> regions) {
        return guest.hresult(voice::SubmitSourceBuffer,
                             {voice, f.buffer(data, bytes, 0, 0, regions), 0});
    };
    CHECK(submit(0, {}) == kInvalidCall);
    CHECK(submit(3, {}) == kInvalidCall);
    CHECK(submit(64, {32, 0, 0, 0, 0}) == kInvalidCall);
    CHECK(submit(64, {1, 32, 0, 0, 0}) == kInvalidCall);
    CHECK(submit(64, {0, 0, 0, 4, 0}) == kInvalidCall);  // Loop region without a count
    CHECK(submit(64, {0, 0, 32, 0, 1}) == kInvalidCall);
    CHECK(submit(64, {8, 0, 0, 8, 1}) == kInvalidCall);  // Loop ends before the start
    CHECK(submit(64, {0, 0, 0, 0, 256}) == kInvalidCall);
    CHECK_THROWS(guest.hresult(voice::SubmitSourceBuffer,
                               {voice, f.buffer(0x10, 0x7FFFFFFE), 0}),
                 std::runtime_error); // A guest fault
    for (int i = 0; i < 64; ++i) {
        CHECK(submit(64, {}) == 0);
    }
    CHECK(submit(64, {}) == kInvalidCall);
    CHECK(guest.hresult(voice::FlushSourceBuffers, {voice}) == 0);
    CHECK(submit(64, {}) == 0);
    CHECK_THROWS(guest.hresult(voice::Start, {voice, 0, 1}), UnimplementedSyscallException);
    // The process goes away with the engine still running.
}

} // namespace

int main() {
    testPlayback();
    testLoops();
    testErrors();
    return test::testResult();
}
