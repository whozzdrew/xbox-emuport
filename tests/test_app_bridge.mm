// Runs a guest program with a swap chain through the app's bridge, as MacX.app does.
// Usage: test_app_bridge dxgi_window.exe
#import "app/bridge/MXEmulator.h"

#include "tests/check.hpp"
#include "tests/recording_layer.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: test_app_bridge dxgi_window.exe\n");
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
    return macx::test::testResult();
}
