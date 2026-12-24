// The Direct3D 12 guest interfaces on the CPU-backed test device.
#include "tests/d3d12_guest_suite.hpp"
#include "tests/host_device.hpp"

using namespace macx;

int main() {
    const auto device = std::make_shared<test::HostDevice>();
    test::D3D12GuestSuite suite(device);
    suite.run();
    CHECK(device->draws.empty());
    suite.testDraw(false);
    CHECK(device->draws.size() == 1);
    if (!device->draws.empty()) {
        const gpu::DrawCall& draw = device->draws.back();
        CHECK(draw.elementCount == 6 && draw.instanceCount == 1 && !draw.indexBuffer);
        CHECK(draw.topology == gpu::PrimitiveTopology::TriangleList);
        const auto& constants = std::get<gpu::RootConstants>(draw.rootArguments.at(0)).values;
        CHECK(constants == (std::vector<uint32_t>{0x3F800000, 0, 0, 0x3F800000}));
        CHECK(draw.pipeline->desc().cullMode == gpu::CullMode::None);
        CHECK(draw.pipeline->desc().vs.entryPoint == "leftHalf");
    }
    return test::testResult();
}
