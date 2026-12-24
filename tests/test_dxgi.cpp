// The guest DXGI interfaces on the CPU-backed test device.
#include "tests/dxgi_guest_suite.hpp"
#include "tests/host_device.hpp"

#include <cmath>

using namespace macx;

int main() {
    const auto device = std::make_shared<test::HostDevice>();
    int surfaces = 0; // Open now
    int shown = 0;
    const auto openSurface = [&](uint32_t width, uint32_t height) {
        CHECK(width == 320 && height == 180 && surfaces == 0);
        ++surfaces;
        return std::shared_ptr<void>(&surfaces, [](void* count) { --*static_cast<int*>(count); });
    };
    test::DxgiGuestSuite suite(device, openSurface, [&](const std::array<float, 4>& color) {
        ++shown;
        const std::vector<uint8_t>& pixels = device->screen->pixels;
        CHECK(pixels.size() == size_t{device->screen->width} * device->screen->height * 4);
        bool right = !pixels.empty();
        for (size_t i = 0; i < pixels.size(); ++i) {
            right = right && pixels[i] == static_cast<uint8_t>(std::lround(color[i % 4] * 255));
        }
        CHECK(right);
    });
    suite.run();
    CHECK(shown == 7 && surfaces == 0);
    return test::testResult();
}
