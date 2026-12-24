// Channel-tagged logging. The host frontend installs a sink to feed its debug console.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace macx {

enum class LogChannel { Loader, Cpu, Hle, Gpu, Input, Audio, Guest }; // Guest: console output.
enum class LogLevel { Debug, Info, Warning, Error };

using LogSink = std::function<void(LogChannel, LogLevel, std::string_view)>;

// Replaces the process-wide sink. The default sink writes Info and above to stderr.
// Sinks are invoked under a lock, so a sink must not log.
void setLogSink(LogSink sink);
void log(LogChannel channel, LogLevel level, std::string_view message);

const char* toString(LogChannel channel);
const char* toString(LogLevel level);

// printf-style formatting into a std::string.
[[gnu::format(printf, 1, 2)]] std::string strf(const char* format, ...);

} // namespace macx
