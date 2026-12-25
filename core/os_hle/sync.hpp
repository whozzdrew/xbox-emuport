// Waiting and waking. The guest has one thread, but the GPU and the host's user interface signal it
// from threads of their own.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace macx::os {

// Wakes the guest thread. Take the epoch, check whether there is something to do, and if not wait
// with that epoch: a notification in between is then never lost. Thread-safe.
class Wakeup {
public:
    uint64_t epoch() const {
        const std::lock_guard lock(mutex_);
        return epoch_;
    }
    void notify() {
        {
            const std::lock_guard lock(mutex_);
            ++epoch_;
        }
        changed_.notify_all();
    }
    // Returns after a notification later than `epoch`, or at the deadline.
    void wait(uint64_t epoch, std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        changed_.wait_until(lock, deadline, [&] { return epoch_ != epoch; });
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    uint64_t epoch_ = 0;
};

// A Win32 event. Any thread may set it; only the guest thread resets it or waits for it.
class Event {
public:
    Event(std::shared_ptr<Wakeup> wakeup, bool manualReset, bool signaled)
        : wakeup_(std::move(wakeup)), manualReset_(manualReset), signaled_(signaled) {}

    void set() {
        signaled_ = true;
        wakeup_->notify();
    }
    void reset() { signaled_ = false; }
    bool signaled() const { return signaled_; }
    // What a satisfied wait does to the event.
    void consume() {
        if (!manualReset_) {
            signaled_ = false;
        }
    }

    // Announces that the host will call fulfil() later, so that waiting is not pointless.
    void expect() { ++expected_; }
    void fulfil() {
        signaled_ = true; // First: see expected().
        --expected_;
        wakeup_->notify();
    }
    // Whether the host is still going to set the event. Read it before signaled(): if both are
    // false in that order, the event was not set in between.
    bool expected() const { return expected_ != 0; }

private:
    std::shared_ptr<Wakeup> wakeup_;
    const bool manualReset_;
    std::atomic<bool> signaled_;
    std::atomic<uint32_t> expected_{0};
};

// The process's event handles. Used by the guest thread only.
class EventTable {
public:
    explicit EventTable(std::shared_ptr<Wakeup> wakeup) : wakeup_(std::move(wakeup)) {}

    struct Created {
        uint64_t handle;
        bool existed; // Another handle to an event of the same name.
    };
    // An empty name makes an anonymous event.
    Created create(const std::string& name, bool manualReset, bool signaled) {
        std::shared_ptr<Event> event;
        if (!name.empty()) {
            event = names_[name].lock();
        }
        const bool existed = event != nullptr;
        if (!existed) {
            event = std::make_shared<Event>(wakeup_, manualReset, signaled);
            if (!name.empty()) {
                names_[name] = event;
            }
        }
        const uint64_t handle = next_;
        next_ += 4;
        events_[handle] = std::move(event);
        return {handle, existed};
    }
    std::shared_ptr<Event> find(uint64_t handle) const {
        const auto it = events_.find(handle);
        return it != events_.end() ? it->second : nullptr;
    }
    bool close(uint64_t handle) { return events_.erase(handle) != 0; }

private:
    std::shared_ptr<Wakeup> wakeup_;
    std::map<uint64_t, std::shared_ptr<Event>> events_;
    std::map<std::string, std::weak_ptr<Event>> names_;
    uint64_t next_ = 0x100;
};

} // namespace macx::os
