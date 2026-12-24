#include "common/log.hpp"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <utility>

namespace macx {
namespace {

void defaultSink(LogChannel channel, LogLevel level, std::string_view message) {
    if (level == LogLevel::Debug) {
        return;
    }
    std::fprintf(stderr, "[%s/%s] %.*s\n", toString(channel), toString(level),
                 static_cast<int>(message.size()), message.data());
}

std::mutex& sinkMutex() {
    static std::mutex mutex;
    return mutex;
}

LogSink& currentSink() {
    static LogSink sink = defaultSink;
    return sink;
}

} // namespace

void setLogSink(LogSink sink) {
    std::lock_guard lock(sinkMutex());
    currentSink() = sink ? std::move(sink) : LogSink(defaultSink);
}

void log(LogChannel channel, LogLevel level, std::string_view message) {
    std::lock_guard lock(sinkMutex());
    currentSink()(channel, level, message);
}

const char* toString(LogChannel channel) {
    switch (channel) {
    case LogChannel::Loader: return "loader";
    case LogChannel::Cpu: return "cpu";
    case LogChannel::Hle: return "hle";
    case LogChannel::Gpu: return "gpu";
    case LogChannel::Input: return "input";
    case LogChannel::Audio: return "audio";
    case LogChannel::Guest: return "guest";
    }
    return "?";
}

const char* toString(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return "debug";
    case LogLevel::Info: return "info";
    case LogLevel::Warning: return "warn";
    case LogLevel::Error: return "error";
    }
    return "?";
}

std::string strf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    va_list copy;
    va_copy(copy, args);
    const int length = std::vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    std::string out;
    if (length > 0) {
        out.resize(static_cast<size_t>(length));
        std::vsnprintf(out.data(), out.size() + 1, format, args);
    }
    va_end(args);
    return out;
}

} // namespace macx
