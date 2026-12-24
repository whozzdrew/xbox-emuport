// The app's one on-screen surface, which a guest swap chain and the graphics self-test share.
#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace macx::app {

class Viewport {
public:
    // The CAMetalLayer* to draw to. Set it before anyone acquires it.
    void setLayer(std::shared_ptr<void> layer) {
        const std::lock_guard lock(state_->mutex);
        state_->layer = std::move(layer);
    }

    // The layer, for exclusive use until the result is destroyed. The guest has priority: it waits
    // until the self-test has given way. Null if the guest has it already or there is no layer.
    std::shared_ptr<void> acquireForGuest() {
        std::unique_lock lock(state_->mutex);
        if (!state_->layer || state_->guest) {
            return nullptr;
        }
        state_->guest = true;
        state_->changed.wait(lock, [this] { return !state_->selfTest; });
        return lease(&State::guest);
    }
    // Null if anyone has it already or there is no layer.
    std::shared_ptr<void> acquireForSelfTest() {
        const std::lock_guard lock(state_->mutex);
        if (!state_->layer || state_->guest || state_->selfTest) {
            return nullptr;
        }
        state_->selfTest = true;
        return lease(&State::selfTest);
    }

    // True while the guest has the layer or waits for it. The self-test must then stop.
    bool guestWantsIt() const {
        const std::lock_guard lock(state_->mutex);
        return state_->guest;
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        std::shared_ptr<void> layer;
        bool guest = false;
        bool selfTest = false;
    };

    std::shared_ptr<void> lease(bool State::*owner) const {
        // Keeps the state and the layer alive, so a lease may outlive the viewport.
        return {state_->layer.get(), [state = state_, layer = state_->layer, owner](void*) {
                    {
                        const std::lock_guard lock(state->mutex);
                        (*state).*owner = false;
                    }
                    state->changed.notify_all();
                }};
    }

    std::shared_ptr<State> state_ = std::make_shared<State>();
};

} // namespace macx::app
