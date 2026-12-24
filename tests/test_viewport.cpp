// Sharing the viewport between the guest and the self-test.
#include "app/session/viewport.hpp"
#include "tests/check.hpp"

#include <atomic>
#include <chrono>
#include <thread>

using namespace macx;

int main() {
    int layer = 0;
    app::Viewport viewport;
    CHECK(viewport.acquireForGuest() == nullptr && viewport.acquireForSelfTest() == nullptr);
    CHECK(!viewport.guestWantsIt());
    viewport.setLayer(std::shared_ptr<void>(&layer, [](void*) {}));

    auto guest = viewport.acquireForGuest();
    CHECK(guest.get() == &layer && viewport.guestWantsIt());
    CHECK(viewport.acquireForGuest() == nullptr && viewport.acquireForSelfTest() == nullptr);
    guest.reset();
    CHECK(!viewport.guestWantsIt());

    // The guest waits for a running self-test, which stops because the guest wants the layer.
    std::atomic<bool> drawing{true};
    auto selfTest = viewport.acquireForSelfTest();
    CHECK(selfTest.get() == &layer && viewport.acquireForSelfTest() == nullptr);
    std::thread player([&, lease = std::move(selfTest)]() mutable {
        while (!viewport.guestWantsIt()) {
            std::this_thread::yield();
        }
        drawing = false;
        lease.reset();
    });
    guest = viewport.acquireForGuest();
    CHECK(guest != nullptr && !drawing);
    player.join();
    CHECK(viewport.acquireForSelfTest() == nullptr);
    guest.reset();
    CHECK(viewport.acquireForSelfTest() != nullptr);

    auto outliving = [] {
        app::Viewport temporary;
        temporary.setLayer(std::make_shared<int>(5));
        return temporary.acquireForGuest();
    }();
    CHECK(*static_cast<int*>(outliving.get()) == 5);
    return test::testResult();
}
