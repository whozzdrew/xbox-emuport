// Keyboard and mouse input on its way from the host's user interface to user32.dll.
#pragma once

#include "os_hle/sync.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace macx::os {

struct KeyIdentity {
    uint8_t virtualKey = 0; // VK_*, telling left and right modifiers apart. Never 0 for a key.
    uint8_t scanCode = 0;   // PC/AT set 1
    bool extended = false;
};

enum class MouseButton : uint8_t { Left, Right, Middle, X1, X2 };

// Where the pointer is in the client area: 0 to 1 from left to right and from top to bottom, and
// beyond that while a button that was pressed inside is held outside.
struct PointerPosition {
    double x = 0;
    double y = 0;
};

struct InputEvent {
    enum class Kind { KeyDown, KeyUp, MouseMove, ButtonDown, ButtonUp, Wheel, HorizontalWheel };
    Kind kind = Kind::KeyDown;
    KeyIdentity key{};
    char16_t character = 0; // What a KeyDown types, or 0.
    MouseButton button = MouseButton::Left;
    PointerPosition position{};
    int16_t wheelDelta = 0; // 120 for each notch, away from the user or to the right.
    std::chrono::steady_clock::time_point time = std::chrono::steady_clock::now();
};

// Any thread may add input. The guest thread takes it.
//
// Every accepted press is followed by one release, even if the guest is slow or the host loses
// focus: releases are never dropped, and those without an accepted press are ignored.
class InputQueue {
public:
    static constexpr size_t kCapacity = 1024; // Presses, moves and wheel steps beyond it are lost.

    // Starts afresh for a new process, waking it when there is input.
    void attach(std::shared_ptr<Wakeup> wakeup) {
        const std::lock_guard lock(mutex_);
        wakeup_ = std::move(wakeup);
        events_.clear();
        keys_ = {};
        buttons_ = {};
    }

    // Pressing a key that is down already is a repeat.
    void keyDown(const KeyIdentity& key, char16_t character = 0) {
        InputEvent event{.kind = InputEvent::Kind::KeyDown, .key = key, .character = character};
        const std::lock_guard lock(mutex_);
        if (events_.size() < kCapacity) {
            keys_[key.virtualKey] = key;
            push(event);
        }
    }
    void keyUp(const KeyIdentity& key) {
        const std::lock_guard lock(mutex_);
        releaseKey(key.virtualKey);
    }
    void mouseMove(PointerPosition position) {
        InputEvent event{.kind = InputEvent::Kind::MouseMove, .position = position};
        const std::lock_guard lock(mutex_);
        position_ = position;
        if (!events_.empty() && events_.back().kind == InputEvent::Kind::MouseMove) {
            events_.back() = event;
        } else if (events_.size() < kCapacity) {
            push(event);
        }
    }
    void buttonDown(MouseButton button, PointerPosition position) {
        InputEvent event{.kind = InputEvent::Kind::ButtonDown, .button = button,
                         .position = position};
        const std::lock_guard lock(mutex_);
        position_ = position;
        if (events_.size() < kCapacity) {
            buttons_[static_cast<size_t>(button)] = true;
            push(event);
        }
    }
    void buttonUp(MouseButton button, PointerPosition position) {
        const std::lock_guard lock(mutex_);
        position_ = position;
        releaseButton(static_cast<size_t>(button));
    }
    void wheel(int16_t delta, bool horizontal, PointerPosition position) {
        InputEvent event{.kind = horizontal ? InputEvent::Kind::HorizontalWheel
                                            : InputEvent::Kind::Wheel,
                         .position = position, .wheelDelta = delta};
        const std::lock_guard lock(mutex_);
        position_ = position;
        if (events_.size() < kCapacity) {
            push(event);
        }
    }
    // For when the host stops seeing releases, as when its window loses the focus.
    void releaseAll() {
        const std::lock_guard lock(mutex_);
        for (size_t key = 0; key < keys_.size(); ++key) {
            releaseKey(key);
        }
        for (size_t button = 0; button < buttons_.size(); ++button) {
            releaseButton(button);
        }
    }

    std::optional<InputEvent> take() {
        const std::lock_guard lock(mutex_);
        if (events_.empty()) {
            return std::nullopt;
        }
        const InputEvent event = events_.front();
        events_.pop_front();
        return event;
    }

private:
    void push(const InputEvent& event) {
        events_.push_back(event);
        if (wakeup_) {
            wakeup_->notify();
        }
    }
    void releaseKey(size_t virtualKey) {
        if (keys_[virtualKey]) {
            push({.kind = InputEvent::Kind::KeyUp, .key = *keys_[virtualKey]});
            keys_[virtualKey].reset();
        }
    }
    void releaseButton(size_t button) {
        if (std::exchange(buttons_[button], false)) {
            push({.kind = InputEvent::Kind::ButtonUp, .button = static_cast<MouseButton>(button),
                  .position = position_});
        }
    }

    std::mutex mutex_;
    std::shared_ptr<Wakeup> wakeup_;
    std::deque<InputEvent> events_;
    std::array<std::optional<KeyIdentity>, 256> keys_{}; // Those that are down
    std::array<bool, 5> buttons_{};
    PointerPosition position_; // The latest
};

} // namespace macx::os
