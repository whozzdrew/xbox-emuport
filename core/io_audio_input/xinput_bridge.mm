#include "io_audio_input/xinput_bridge.hpp"

#include "common/log.hpp"
#include "io_audio_input/gamepad_mapping.hpp"

#import <Foundation/Foundation.h>
#import <GameController/GameController.h>

#include <algorithm>
#include <array>
#include <mutex>

#if !__has_feature(objc_arc)
#error "xinput_bridge.mm requires ARC (-fobjc-arc)"
#endif

namespace macx::input {
namespace {

GamepadSample sampleGamepad(GCExtendedGamepad* pad) {
    GamepadSample s;
    s.a = pad.buttonA.pressed;
    s.b = pad.buttonB.pressed;
    s.x = pad.buttonX.pressed;
    s.y = pad.buttonY.pressed;
    s.dpadUp = pad.dpad.up.pressed;
    s.dpadDown = pad.dpad.down.pressed;
    s.dpadLeft = pad.dpad.left.pressed;
    s.dpadRight = pad.dpad.right.pressed;
    s.leftShoulder = pad.leftShoulder.pressed;
    s.rightShoulder = pad.rightShoulder.pressed;
    s.leftTrigger = pad.leftTrigger.value;
    s.rightTrigger = pad.rightTrigger.value;
    s.leftX = pad.leftThumbstick.xAxis.value;
    s.leftY = pad.leftThumbstick.yAxis.value;
    s.rightX = pad.rightThumbstick.xAxis.value;
    s.rightY = pad.rightThumbstick.yAxis.value;
    s.menu = pad.buttonMenu.pressed;
    // Nil on controllers without these buttons, for which `pressed` reads as NO.
    s.view = pad.buttonOptions.pressed;
    s.leftThumb = pad.leftThumbstickButton.pressed;
    s.rightThumb = pad.rightThumbstickButton.pressed;
    return s;
}

} // namespace

// Slots are owned by `queue`; `published` is what readers see, under `mutex`. Blocks hold the Impl
// weakly, so one already in flight when the bridge is destroyed does nothing.
struct XInputBridge::Impl : std::enable_shared_from_this<XInputBridge::Impl> {
    struct Published {
        bool connected = false;
        XINPUT_STATE xinput{};
        GameInputGamepadState gameInput{};
    };

    dispatch_queue_t queue = nil;
    dispatch_source_t timer = nil;
    id connectObserver = nil;
    id disconnectObserver = nil;
    std::array<GCController* __strong, kXInputMaxUsers> slots{};

    mutable std::mutex mutex;
    std::array<Published, kXInputMaxUsers> published;

    void start(const Options& options) {
        queue = dispatch_queue_create(
            "org.macx.xinput",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INTERACTIVE, 0));
        GCController.shouldMonitorBackgroundEvents = options.monitorInBackground;

        const std::weak_ptr<Impl> weak = weak_from_this();
        NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
        // Observe before enumerating, so no controller can slip in between; attach() ignores
        // duplicates.
        connectObserver = [center addObserverForName:GCControllerDidConnectNotification
                                              object:nil
                                               queue:nil
                                          usingBlock:^(NSNotification* note) {
                                            if (const auto self = weak.lock()) {
                                                self->post(note.object, true);
                                            }
                                          }];
        disconnectObserver = [center addObserverForName:GCControllerDidDisconnectNotification
                                                 object:nil
                                                  queue:nil
                                             usingBlock:^(NSNotification* note) {
                                               if (const auto self = weak.lock()) {
                                                   self->post(note.object, false);
                                               }
                                             }];
        for (GCController* controller in GCController.controllers) {
            post(controller, true);
        }

        const uint64_t interval = NSEC_PER_SEC / std::clamp<uint32_t>(options.pollHz, 1, 1000);
        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, interval, interval / 10);
        dispatch_source_set_event_handler(timer, ^{
          if (const auto self = weak.lock()) {
              self->poll();
          }
        });
        dispatch_resume(timer);
    }

    void stop() {
        NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
        [center removeObserver:connectObserver];
        [center removeObserver:disconnectObserver];
        dispatch_source_cancel(timer);
    }

    void post(GCController* controller, bool connected) {
        const std::weak_ptr<Impl> weak = weak_from_this();
        dispatch_async(queue, ^{
          if (const auto self = weak.lock()) {
              if (connected) {
                  self->attach(controller);
              } else {
                  self->detach(controller);
              }
          }
        });
    }

    void attach(GCController* controller) {
        NSString* name = controller.vendorName != nil ? controller.vendorName : @"controller";
        if (controller.extendedGamepad == nil) {
            log(LogChannel::Input, LogLevel::Warning,
                strf("%s ignored: it has no extended gamepad profile", name.UTF8String));
            return;
        }
        if (std::find(slots.begin(), slots.end(), controller) != slots.end()) {
            return;
        }
        // The lowest free slot, and it keeps that slot until unplugged, as with XInput.
        const auto free = std::find(slots.begin(), slots.end(), static_cast<GCController*>(nil));
        if (free == slots.end()) {
            log(LogChannel::Input, LogLevel::Warning,
                strf("%s ignored: all %u XInput slots are in use", name.UTF8String,
                     kXInputMaxUsers));
            return;
        }
        *free = controller;
        const auto index = static_cast<size_t>(free - slots.begin());
        controller.playerIndex = static_cast<GCControllerPlayerIndex>(index);
        log(LogChannel::Input, LogLevel::Info,
            strf("%s connected as XInput user %zu", name.UTF8String, index));
    }

    void detach(GCController* controller) {
        const auto slot = std::find(slots.begin(), slots.end(), controller);
        if (slot == slots.end()) {
            return;
        }
        *slot = nil;
        const auto index = static_cast<size_t>(slot - slots.begin());
        {
            std::lock_guard lock(mutex);
            published[index].connected = false;
        }
        log(LogChannel::Input, LogLevel::Info, strf("XInput user %zu disconnected", index));
    }

    void poll() {
        @autoreleasepool {
            for (size_t i = 0; i < slots.size(); ++i) {
                if (slots[i] == nil) {
                    continue;
                }
                // capture gives a snapshot, so one sample never mixes two hardware reports.
                GCExtendedGamepad* pad = [slots[i] capture].extendedGamepad;
                if (pad == nil) {
                    continue;
                }
                const GamepadSample sample = sampleGamepad(pad);
                const XINPUT_GAMEPAD gamepad = toXInput(sample);
                std::lock_guard lock(mutex);
                Published& out = published[i];
                if (!out.connected || out.xinput.Gamepad != gamepad) {
                    ++out.xinput.dwPacketNumber;
                    out.xinput.Gamepad = gamepad;
                }
                out.gameInput = toGameInput(sample);
                out.connected = true;
            }
        }
    }
};

XInputBridge::XInputBridge(const Options& options) : impl_(std::make_shared<Impl>()) {
    impl_->start(options);
}

XInputBridge::~XInputBridge() {
    impl_->stop();
}

uint32_t XInputBridge::getState(uint32_t userIndex, XINPUT_STATE& state) const {
    if (userIndex >= kXInputMaxUsers) {
        return kErrorBadArguments;
    }
    std::lock_guard lock(impl_->mutex);
    const Impl::Published& slot = impl_->published[userIndex];
    if (!slot.connected) {
        return kErrorDeviceNotConnected;
    }
    state = slot.xinput;
    return kErrorSuccess;
}

uint32_t XInputBridge::getGameInputState(uint32_t userIndex, GameInputGamepadState& state) const {
    if (userIndex >= kXInputMaxUsers) {
        return kErrorBadArguments;
    }
    std::lock_guard lock(impl_->mutex);
    const Impl::Published& slot = impl_->published[userIndex];
    if (!slot.connected) {
        return kErrorDeviceNotConnected;
    }
    state = slot.gameInput;
    return kErrorSuccess;
}

} // namespace macx::input
