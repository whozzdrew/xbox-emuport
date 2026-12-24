// Bounded, thread-safe queue of log entries between the emulator's threads and the debug console.
#pragma once

#include "common/log.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace macx::app {

struct LogEntry {
    uint64_t sequence = 0; // Consecutive, so a gap means entries were dropped.
    LogChannel channel = LogChannel::Loader;
    LogLevel level = LogLevel::Info;
    std::string text;
};

class LogBuffer {
public:
    explicit LogBuffer(size_t capacity) : capacity_(capacity) {}

    void append(LogChannel channel, LogLevel level, std::string_view text) {
        std::lock_guard lock(mutex_);
        if (entries_.size() == capacity_) {
            entries_.pop_front(); // Under a full CPU trace, the newest lines matter most.
        }
        entries_.push_back({next_++, channel, level, std::string(text)});
    }

    // Removes and returns everything queued, oldest first.
    std::vector<LogEntry> drain() {
        std::deque<LogEntry> taken;
        {
            std::lock_guard lock(mutex_);
            taken.swap(entries_);
        }
        return {std::make_move_iterator(taken.begin()), std::make_move_iterator(taken.end())};
    }

private:
    std::mutex mutex_;
    std::deque<LogEntry> entries_;
    size_t capacity_;
    uint64_t next_ = 0;
};

} // namespace macx::app
