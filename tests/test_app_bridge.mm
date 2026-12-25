// Runs guest programs through the app's bridge, as MacX.app does: one with a swap chain, and one
// that receives AppKit events from the app's view.
// Usage: test_app_bridge dxgi_window.exe window_input.exe
#import "app/bridge/MXEmulator.h"
#import "app/bridge/MXViewportView.h"

#include "tests/check.hpp"
#include "tests/recording_layer.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {

NSEvent* key(NSEventType type, unsigned short code, NSString* characters,
             NSEventModifierFlags flags = 0) {
    return [NSEvent keyEventWithType:type
                            location:NSZeroPoint
                       modifierFlags:flags
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:characters
         charactersIgnoringModifiers:characters
                           isARepeat:NO
                             keyCode:code];
}

NSEvent* mouse(NSEventType type, CGFloat x, CGFloat y) {
    return [NSEvent mouseEventWithType:type
                              location:NSMakePoint(x, y)
                         modifierFlags:0
                             timestamp:0
                          windowNumber:0
                               context:nil
                           eventNumber:0
                            clickCount:1
                              pressure:1];
}

NSEvent* scroll(int lines) {
    CGEventRef event = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 1, lines);
    NSEvent* out = [NSEvent eventWithCGEvent:event];
    CFRelease(event);
    return out;
}

void testInput(const char* path) {
    [NSApplication sharedApplication];
    MXEmulator* emulator = [[MXEmulator alloc] init];
    MXViewportView* view = [[MXViewportView alloc] initWithEmulator:emulator];
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 180)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:YES];
    window.releasedWhenClosed = NO;
    window.contentView = view;
    CHECK([window makeFirstResponder:view]);

    [view mouseDown:mouse(NSEventTypeLeftMouseDown, 1, 1)]; // Not running: ignored.
    NSError* error = nil;
    CHECK([emulator loadExecutableAtURL:[NSURL fileURLWithPath:@(path)] error:&error]);
    [emulator run];

    std::string output;
    const auto waitFor = [&](const char* text) {
        for (int i = 0; i < 2000; ++i) {
            for (MXLogEntry* entry in [emulator drainLog]) {
                if (entry.channel == MXLogChannelGuest) {
                    output += std::string(entry.text.UTF8String) + "\n";
                }
            }
            if (output.find(text) != std::string::npos) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    CHECK(waitFor("ready"));
    output.clear();

    // The guest's window is 640 by 360, twice the view, and AppKit's origin is at the bottom.
    [view mouseMoved:mouse(NSEventTypeMouseMoved, 80, 135)];
    CHECK(waitFor("move at 160,90")); // Moves in a row could merge.
    [view mouseDown:mouse(NSEventTypeLeftMouseDown, 80, 135)];
    [view mouseDragged:mouse(NSEventTypeLeftMouseDragged, 160, 90)];
    [view mouseUp:mouse(NSEventTypeLeftMouseUp, 160, 90)];
    [view scrollWheel:scroll(1)];
    [view flagsChanged:key(NSEventTypeFlagsChanged, 0x38, @"", NSEventModifierFlagShift | 0x2)];
    [view keyDown:key(NSEventTypeKeyDown, 0x0D, @"W", NSEventModifierFlagShift | 0x2)];
    [view keyUp:key(NSEventTypeKeyUp, 0x0D, @"W", NSEventModifierFlagShift | 0x2)];
    [view flagsChanged:key(NSEventTypeFlagsChanged, 0x38, @"")];
    [view rightMouseDown:mouse(NSEventTypeRightMouseDown, 0, 180)];
    CHECK([window makeFirstResponder:nil]); // Losing the focus releases the button.
    [view keyDown:key(NSEventTypeKeyDown, 0x35, @"\x1b")];
    CHECK(waitFor("closed"));

    // How AppKit scales a synthetic scroll event is its own business, so only its sign counts.
    const size_t wheel = output.find("wheel ");
    CHECK(wheel != std::string::npos && output[wheel + 6] != '-');
    if (wheel != std::string::npos) {
        output.erase(wheel, output.find('\n', wheel) + 1 - wheel);
    }
    const std::string expected = "move at 160,90\nleft button down at 160,90\ndrag at 320,180\n"
                                 "left button up at 320,180\n"
                                 "key down 0x00000010 with shift\n"
                                 "key down 0x00000057 with shift\ntyped W\n"
                                 "key up 0x00000057 with shift\nkey up 0x00000010\n"
                                 "right button down at 0,0\nright button up at 0,0\n"
                                 "key down 0x0000001b\nclosed\n";
    CHECK(output == expected);
    if (output != expected) {
        std::fprintf(stderr, "%s", output.c_str());
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: test_app_bridge dxgi_window.exe window_input.exe\n");
        return 2;
    }
    @autoreleasepool {
        MXRecordingLayer* layer = [MXRecordingLayer layer];
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(640, 360);
        MXEmulator* emulator = [[MXEmulator alloc] init];
        emulator.viewportLayer = layer;
        CHECK(!emulator.isGuestPresenting);

        // The self-test has the viewport first, and must give way to the guest.
        NSError* error = nil;
        CHECK([emulator startTestSceneAndReturnError:&error]);
        CHECK(emulator.isRenderingTestScene);
        NSURL* program = [NSURL fileURLWithPath:@(argv[1])];
        CHECK([emulator loadExecutableAtURL:program error:&error]);
        if (error != nil) {
            std::fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        [emulator run];

        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::seconds(60);
        bool presented = false;
        while (emulator.snapshot.state == MXRunStateRunning && Clock::now() < deadline) {
            if (emulator.isGuestPresenting && !presented) {
                presented = true;
                CHECK(![emulator startTestSceneAndReturnError:&error]);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::string output;
        for (MXLogEntry* entry in [emulator drainLog]) {
            output += std::string(entry.text.UTF8String) + "\n";
        }
        CHECK(emulator.snapshot.state == MXRunStateFinished);
        CHECK(presented && !emulator.isRenderingTestScene);
        CHECK(output.find("presented every frame") != std::string::npos);
        if (output.find("presented every frame") == std::string::npos) {
            std::fprintf(stderr, "%s", output.c_str());
        }

        // The last frames are magenta. The program waited for the GPU before it exited.
        const std::vector<uint8_t> pixels = MXReadBack(layer.lastDrawable.texture);
        CHECK(pixels.size() == 640 * 360 * 4);
        for (const size_t pixel : {size_t{0}, size_t{180 * 640 + 320}, size_t{360 * 640 - 1}}) {
            const uint8_t* bgra = pixels.data() + pixel * 4;
            CHECK(bgra[0] == 255 && bgra[1] == 0 && bgra[2] == 255 && bgra[3] == 255);
        }

        // The guest released its swap chain, so the viewport is free.
        CHECK(!emulator.isGuestPresenting);
        CHECK([emulator startTestSceneAndReturnError:&error]);
        [emulator stopTestScene];
        CHECK([emulator resetAndReturnError:&error]);
        CHECK(emulator.snapshot.state == MXRunStatePaused);
    }
    @autoreleasepool {
        testInput(argv[2]);
    }
    return macx::test::testResult();
}
