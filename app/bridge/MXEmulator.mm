#import "MXEmulator.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "app/session/emulator_session.hpp"
#include "app/session/host_devices.hpp"
#include "app/session/log_buffer.hpp"
#include "app/session/mac_keys.hpp"
#include "app/session/viewport.hpp"
#include "common/log.hpp"
#include "gpu_dx12_metal/test_scene.hpp"
#include "io_audio_input/audio_sink.hpp"
#include "io_audio_input/xinput_bridge.hpp"
#include "os_hle/window_input.hpp"
#include "os_hle/xinput_api.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#if !__has_feature(objc_arc)
#error "MXEmulator.mm requires ARC (-fobjc-arc)"
#endif

using namespace macx;

namespace {

NSString* toNSString(const std::string& text) {
    NSString* utf8 = [[NSString alloc] initWithBytes:text.data()
                                              length:text.size()
                                            encoding:NSUTF8StringEncoding];
    if (utf8 != nil) {
        return utf8;
    }
    // Guest output can be any byte sequence. Latin-1 accepts them all.
    NSString* latin1 = [[NSString alloc] initWithBytes:text.data()
                                                length:text.size()
                                              encoding:NSISOLatin1StringEncoding];
    return latin1 != nil ? latin1 : @"";
}

// Runs C++ code at the Objective-C boundary, turning exceptions into NSError.
template <typename Body>
BOOL guarded(NSError** error, Body body) {
    try {
        body();
        return YES;
    } catch (const std::exception& exception) {
        log(LogChannel::Loader, LogLevel::Error, exception.what());
        if (error != nullptr) {
            *error = [NSError errorWithDomain:@"org.macx.emulator"
                                         code:1
                                     userInfo:@{
                                         NSLocalizedDescriptionKey : toNSString(exception.what())
                                     }];
        }
        return NO;
    }
}

// Renders the graphics layer's test scene to the viewport on its own thread, paced by the display.
// Gives the viewport up when the guest wants it.
class TestScenePlayer {
public:
    TestScenePlayer(gpu::Device& device, app::Viewport& viewport)
        : viewport_(viewport), surface_(acquire(viewport)), queue_(device.createCommandQueue()),
          swapChain_(device.createSwapChain(*queue_, surface_.get(),
                                            {.format = kFormat,
                                             .width = kWidth,
                                             .height = kHeight,
                                             .bufferCount = kBuffers})),
          rtvs_(device.createDescriptorHeap(gpu::DescriptorHeapType::Rtv, kBuffers, false)),
          scene_(device, kFormat, kWidth, kHeight) {
        for (uint32_t i = 0; i < kBuffers; ++i) {
            rtvs_->createRenderTargetView(i, swapChain_->backBuffer(i));
        }
        thread_ = std::thread([this] { loop(); });
    }
    ~TestScenePlayer() {
        stop_ = true;
        thread_.join();
    }
    TestScenePlayer(const TestScenePlayer&) = delete;
    TestScenePlayer& operator=(const TestScenePlayer&) = delete;

    bool finished() const { return finished_; }

private:
    static constexpr gpu::Format kFormat = gpu::Format::R8G8B8A8_Unorm;
    static constexpr uint32_t kWidth = 1280;
    static constexpr uint32_t kHeight = 720;
    static constexpr uint32_t kBuffers = 3;

    static std::shared_ptr<void> acquire(app::Viewport& viewport) {
        std::shared_ptr<void> surface = viewport.acquireForSelfTest();
        if (!surface) {
            throw gpu::GpuError("the guest program is using the viewport");
        }
        return surface;
    }

    void loop() {
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        try {
            while (!stop_ && !viewport_.guestWantsIt()) {
                const std::chrono::duration<float> elapsed = Clock::now() - start;
                const uint32_t index = swapChain_->currentBackBufferIndex();
                const gpu::ResourcePtr& target = swapChain_->backBuffer(index);
                list_.reset();
                list_.resourceBarrier(target, gpu::ResourceState::Common,
                                      gpu::ResourceState::RenderTarget);
                scene_.record(list_, *rtvs_, index, elapsed.count());
                list_.resourceBarrier(target, gpu::ResourceState::RenderTarget,
                                      gpu::ResourceState::Common);
                list_.close();
                queue_->execute(list_);
                swapChain_->present(true);
            }
        } catch (const std::exception& error) {
            log(LogChannel::Gpu, LogLevel::Error, error.what());
        }
        swapChain_.reset();
        finished_ = true;
        surface_.reset(); // Last: the guest may be waiting for it.
    }

    app::Viewport& viewport_;
    std::shared_ptr<void> surface_;
    std::unique_ptr<gpu::CommandQueue> queue_;
    std::unique_ptr<gpu::SwapChain> swapChain_;
    gpu::DescriptorHeapPtr rtvs_;
    gpu::TestScene scene_;
    gpu::CommandList list_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> finished_{false};
    std::thread thread_;
};

} // namespace

@implementation MXLogEntry
- (instancetype)initWithEntry:(const app::LogEntry&)entry {
    if ((self = [super init])) {
        _sequence = entry.sequence;
        _channel = static_cast<MXLogChannel>(entry.channel);
        _level = static_cast<MXLogLevel>(entry.level);
        _text = toNSString(entry.text);
    }
    return self;
}
@end

static_assert(static_cast<int>(LogChannel::Guest) == MXLogChannelGuest);
static_assert(static_cast<int>(LogLevel::Error) == MXLogLevelError);
static_assert(static_cast<int>(app::EmulatorSession::State::Finished) == MXRunStateFinished);

@implementation MXSnapshot {
    cpu::CpuState _cpu;
}
- (instancetype)initWithSnapshot:(const app::EmulatorSession::Snapshot&)snapshot {
    if ((self = [super init])) {
        _cpu = snapshot.cpu;
        _state = static_cast<MXRunState>(snapshot.state);
        _instructionCount = snapshot.instructions;
        _status = toNSString(snapshot.status);
        _nextInstruction = toNSString(snapshot.nextInstruction);
    }
    return self;
}
- (uint64_t)rip {
    return _cpu.rip;
}
- (uint64_t)rflags {
    return _cpu.rflags;
}
- (uint64_t)generalRegisterAtIndex:(NSInteger)index {
    return _cpu.gpr.at(static_cast<size_t>(index));
}
@end

@implementation MXEmulator {
    std::shared_ptr<app::LogBuffer> _log;
    std::shared_ptr<input::XInputBridge> _controllers;
    std::shared_ptr<gpu::Device> _device;
    std::shared_ptr<app::Viewport> _viewport;
    std::unique_ptr<audio::AudioSink> _audio;
    std::unique_ptr<TestScenePlayer> _testScene;
    std::unique_ptr<app::EmulatorSession> _session;
    std::shared_ptr<os::InputQueue> _input;
    CGVector _scrolled; // Wheel units too small to report yet.
}

- (instancetype)init {
    if ((self = [super init])) {
        _log = std::make_shared<app::LogBuffer>(20000);
        setLogSink([buffer = _log](LogChannel channel, LogLevel level, std::string_view text) {
            buffer->append(channel, level, text);
        });
        _controllers = std::make_shared<input::XInputBridge>();
        _device = app::openMetalDevice();
        _viewport = std::make_shared<app::Viewport>();
        _input = std::make_shared<os::InputQueue>();
        _session = std::make_unique<app::EmulatorSession>(
            [controllers = _controllers, device = _device, viewport = _viewport,
             input = _input](os::GuestProcess& process) {
                app::addHostDevices(
                    process, device,
                    [viewport](uint32_t, uint32_t) { return viewport->acquireForGuest(); }, input);
                os::registerXInput(process.hle(),
                                   [controllers](uint32_t user, input::XINPUT_STATE& state) {
                                       return controllers->getState(user, state);
                                   });
            });
    }
    return self;
}

- (void)dealloc {
    // Stop every thread that can log before removing the sink.
    _testScene.reset();
    _session.reset();
    _audio.reset();
    _controllers.reset();
    setLogSink({});
}

- (MXSnapshot*)snapshot {
    return [[MXSnapshot alloc] initWithSnapshot:_session->snapshot()];
}

- (void)setTracesCpu:(BOOL)enabled {
    _tracesCpu = enabled;
    _session->setTracing(enabled);
}

- (void)setLogsGpuCommands:(BOOL)enabled {
    _logsGpuCommands = enabled;
    if (_device) {
        _device->setCommandLogging(enabled);
    }
}

- (id<MTLDevice>)metalDevice {
    return _device ? (__bridge id<MTLDevice>)_device->nativeDevice() : nil;
}

- (void)setViewportLayer:(CAMetalLayer*)layer {
    _viewportLayer = layer;
    _viewport->setLayer(layer == nil
                            ? nullptr
                            : std::shared_ptr<void>(const_cast<void*>(CFBridgingRetain(layer)),
                                                    [](void* object) { CFRelease(object); }));
}

- (BOOL)isGuestPresenting {
    return _viewport->guestWantsIt();
}

- (BOOL)loadExecutableAtURL:(NSURL*)url error:(NSError**)error {
    return guarded(error, [&] { _session->load(std::string(url.fileSystemRepresentation)); });
}

- (BOOL)resetAndReturnError:(NSError**)error {
    return guarded(error, [&] { _session->reset(); });
}

- (void)run {
    _session->run();
}

- (void)pause {
    _session->pause();
}

- (void)step {
    _session->step();
}

- (NSArray<MXLogEntry*>*)drainLog {
    const std::vector<app::LogEntry> entries = _log->drain();
    NSMutableArray<MXLogEntry*>* out = [NSMutableArray arrayWithCapacity:entries.size()];
    for (const app::LogEntry& entry : entries) {
        [out addObject:[[MXLogEntry alloc] initWithEntry:entry]];
    }
    return out;
}

- (BOOL)takesInput {
    return _session->snapshot().state == app::EmulatorSession::State::Running;
}

- (BOOL)pressKey:(unsigned short)keyCode characters:(NSString*)characters {
    const auto key = app::windowsKey(keyCode);
    if (!key || ![self takesInput]) {
        return NO;
    }
    // Windows would send a longer text as several messages. No single key types one here.
    const auto typed =
        static_cast<char16_t>(characters.length == 1 ? [characters characterAtIndex:0] : 0);
    _input->keyDown(*key, app::windowsCharacter(typed));
    return YES;
}

- (void)releaseKey:(unsigned short)keyCode {
    if (const auto key = app::windowsKey(keyCode)) {
        _input->keyUp(*key);
    }
}

- (void)changeModifierKey:(unsigned short)keyCode flags:(NSUInteger)modifierFlags {
    if (keyCode == app::kMacCapsLock) { // Reported when it turns on or off, not when released.
        [self pressKey:keyCode characters:nil];
        [self releaseKey:keyCode];
    } else if (const auto down = app::isModifierDown(keyCode, modifierFlags)) {
        if (*down) {
            [self pressKey:keyCode characters:nil];
        } else {
            [self releaseKey:keyCode];
        }
    }
}

- (void)moveMouseTo:(CGPoint)position {
    if ([self takesInput]) {
        _input->mouseMove({position.x, position.y});
    }
}

- (void)pressMouseButton:(NSInteger)button at:(CGPoint)position {
    if (button >= 0 && button <= static_cast<NSInteger>(os::MouseButton::X2) && [self takesInput]) {
        _input->buttonDown(static_cast<os::MouseButton>(button), {position.x, position.y});
    }
}

- (void)releaseMouseButton:(NSInteger)button at:(CGPoint)position {
    if (button >= 0 && button <= static_cast<NSInteger>(os::MouseButton::X2)) {
        _input->buttonUp(static_cast<os::MouseButton>(button), {position.x, position.y});
    }
}

- (void)scrollBy:(CGVector)lines at:(CGPoint)position {
    if (![self takesInput]) {
        return;
    }
    constexpr CGFloat kNotch = 120;
    const auto report = [&](CGFloat& pending, CGFloat units, bool horizontal) {
        pending += units;
        const CGFloat whole = std::clamp(std::trunc(pending), CGFloat{-32767}, CGFloat{32767});
        if (whole != 0) {
            pending -= whole;
            _input->wheel(static_cast<int16_t>(whole), horizontal, {position.x, position.y});
        }
    };
    report(_scrolled.dy, lines.dy * kNotch, false);
    report(_scrolled.dx, -lines.dx * kNotch, true); // AppKit counts leftward scrolling as positive.
}

- (void)releaseAllInput {
    _input->releaseAll();
}

- (BOOL)isRenderingTestScene {
    return _testScene != nullptr && !_testScene->finished();
}

- (BOOL)startTestSceneAndReturnError:(NSError**)error {
    return guarded(error, [&] {
        if (!_device) {
            throw gpu::GpuError("no supported Metal device");
        }
        _testScene.reset();
        _testScene = std::make_unique<TestScenePlayer>(*_device, *_viewport);
    });
}

- (void)stopTestScene {
    _testScene.reset();
}

- (BOOL)playTestToneAndReturnError:(NSError**)error {
    return guarded(error, [&] {
        constexpr size_t kRate = 48000;
        constexpr size_t kFrames = kRate / 2;
        if (!_audio) {
            auto sink = std::make_unique<audio::AudioSink>(
                audio::AudioSink::Options{.bufferFrames = kFrames});
            sink->start();
            _audio = std::move(sink);
        }
        // Half a second of 440 Hz, faded in and out to avoid clicks.
        std::vector<float> samples(kFrames * 2);
        for (size_t i = 0; i < kFrames; ++i) {
            const double seconds = static_cast<double>(i) / kRate;
            const double toEdge = static_cast<double>(std::min(i, kFrames - i)) / kRate;
            const double envelope = 0.2 * std::min(toEdge / 0.01, 1.0);
            const double value = envelope * std::sin(2 * M_PI * 440 * seconds);
            samples[i * 2] = samples[i * 2 + 1] = static_cast<float>(value);
        }
        _audio->write(samples.data(), kFrames);
        log(LogChannel::Audio, LogLevel::Info, "queued a 440 Hz test tone");
    });
}

@end
