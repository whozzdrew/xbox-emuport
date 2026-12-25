// kernel32.dll events and waits. Events are the only objects that can be waited for: the process
// has one thread, and no files, mutexes or semaphores.
#include "common/log.hpp"
#include "os_hle/guest_process.hpp"
#include "os_hle/win32_constants.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace macx::os {
namespace {

using namespace win32;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kInfinite = 0xFFFFFFFF;
constexpr uint32_t kWaitTimeout = 0x102;
constexpr uint32_t kWaitFailed = 0xFFFFFFFF;

bool isPseudoHandle(uint64_t handle) { // GetCurrentProcess and GetCurrentThread
    return handle == ~uint64_t{0} || handle == ~uint64_t{1};
}

std::string readName(GuestMemory& memory, GuestAddr address, bool wide) {
    if (address == 0) {
        return {};
    }
    if (!wide) {
        return memory.readCString(address, 260);
    }
    std::string name; // Only compared, so any encoding does as long as it keeps names distinct.
    for (size_t i = 0; i < 260; ++i) {
        const auto c = memory.read<uint16_t>(address + i * 2);
        if (c == 0) {
            break;
        }
        if (c < 0x80) {
            name += static_cast<char>(c);
        } else {
            name += strf("\\u%04x", c);
        }
    }
    return name;
}

void createEvent(GuestProcess& process, HleCall& call, const std::string& name, bool manualReset,
                 bool signaled) {
    const EventTable::Created created = process.events().create(name, manualReset, signaled);
    process.setLastError(created.existed ? kErrorAlreadyExists : kErrorSuccess);
    call.setReturn(created.handle);
}

// SetEvent and ResetEvent
void changeEvent(GuestProcess& process, HleCall& call, void (Event::*change)()) {
    const std::shared_ptr<Event> event = process.events().find(call.arg(0));
    if (!event) {
        process.setLastError(kErrorInvalidHandle);
        call.setReturn(0);
        return;
    }
    (event.get()->*change)();
    call.setReturn(1);
}

void closeHandle(GuestProcess& process, HleCall& call) {
    const uint64_t handle = call.arg(0);
    if (handle == kStdinHandle || handle == kStdoutHandle || handle == kStderrHandle) {
        throw UnimplementedSyscallException("closing a standard handle");
    }
    const bool closed = isPseudoHandle(handle) || process.events().close(handle);
    if (!closed) {
        process.setLastError(kErrorInvalidHandle);
    }
    call.setReturn(closed ? 1 : 0);
}

// The end of a wait that began when the guest made this call. Null for INFINITE.
std::optional<Clock::time_point> deadlineOf(const HleCall& call, uint32_t milliseconds) {
    if (milliseconds == kInfinite) {
        return std::nullopt;
    }
    return call.startedAt() + std::chrono::milliseconds(milliseconds);
}

void wait(GuestProcess& process, HleCall& call, const std::vector<uint64_t>& handles, bool all,
          uint32_t milliseconds) {
    const uint64_t epoch = process.wakeup()->epoch(); // Before looking at any event.
    std::vector<std::shared_ptr<Event>> events;
    for (const uint64_t handle : handles) {
        if (isPseudoHandle(handle)) {
            throw UnimplementedSyscallException("waiting for the current process or thread");
        }
        events.push_back(process.events().find(handle));
        if (!events.back()) {
            process.setLastError(kErrorInvalidHandle);
            call.setReturn(kWaitFailed);
            return;
        }
    }

    // One event decides whether waiting is pointless: for "all", any that nobody will set.
    std::vector<bool> hopeless;
    for (const auto& event : events) {
        const bool expected = event->expected(); // In this order: see Event::expected.
        hopeless.push_back(!expected && !event->signaled());
    }
    const auto signaled = [](const std::shared_ptr<Event>& event) { return event->signaled(); };
    if (all) {
        if (std::all_of(events.begin(), events.end(), signaled)) {
            for (const auto& event : events) {
                event->consume();
            }
            call.setReturn(0);
            return;
        }
    } else if (const auto it = std::find_if(events.begin(), events.end(), signaled);
               it != events.end()) {
        (*it)->consume();
        call.setReturn(static_cast<uint64_t>(it - events.begin()));
        return;
    }

    const auto deadline = deadlineOf(call, milliseconds);
    if (deadline && Clock::now() >= *deadline) {
        call.setReturn(kWaitTimeout);
        return;
    }
    const auto isTrue = [](bool value) { return value; };
    const bool deadlock = all ? std::any_of(hopeless.begin(), hopeless.end(), isTrue)
                              : std::all_of(hopeless.begin(), hopeless.end(), isTrue);
    if (!deadline && deadlock) {
        throw UnimplementedSyscallException(
            "waiting forever for an event that nothing will set: the only guest thread is here");
    }
    process.block(call, epoch, deadline);
}

// (count, handles, waitAll, milliseconds)
void waitForMultipleObjects(GuestProcess& process, HleCall& call) {
    constexpr uint32_t kMaximumWaitObjects = 64;
    const uint32_t count = call.arg32(0);
    std::vector<uint64_t> handles;
    if (count != 0 && count <= kMaximumWaitObjects) {
        for (uint32_t i = 0; i < count; ++i) {
            handles.push_back(call.memory().read<uint64_t>(call.arg(1) + uint64_t{i} * 8));
        }
    }
    const bool all = call.arg32(2) != 0;
    std::vector<uint64_t> sorted = handles;
    std::sort(sorted.begin(), sorted.end());
    const bool repeated = std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end();
    if (handles.empty() || (all && repeated)) {
        process.setLastError(kErrorInvalidParameter);
        call.setReturn(kWaitFailed);
        return;
    }
    wait(process, call, handles, all, call.arg32(3));
}

void sleep(GuestProcess& process, HleCall& call) {
    const uint64_t epoch = process.wakeup()->epoch();
    const auto deadline = deadlineOf(call, call.arg32(0));
    if (!deadline) {
        throw UnimplementedSyscallException("the only guest thread sleeping forever");
    }
    if (Clock::now() < *deadline) {
        process.block(call, epoch, deadline);
    }
}

} // namespace

void registerSync(GuestProcess& process) {
    GuestProcess* p = &process; // Outlives the dispatch table, which it owns.
    const auto add = [&](const std::string& name, HleFunction function) {
        process.hle().add("kernel32.dll", name, std::move(function));
    };
    for (const bool wide : {false, true}) {
        const char* suffix = wide ? "W" : "A";
        // (attributes, manualReset, initialState, name)
        add(std::string("CreateEvent") + suffix, [p, wide](HleCall& call) {
            createEvent(*p, call, readName(call.memory(), call.arg(3), wide), call.arg32(1) != 0,
                        call.arg32(2) != 0);
        });
        // (attributes, name, flags, access)
        add(std::string("CreateEventEx") + suffix, [p, wide](HleCall& call) {
            constexpr uint32_t kManualReset = 1;
            constexpr uint32_t kInitialSet = 2;
            createEvent(*p, call, readName(call.memory(), call.arg(1), wide),
                        (call.arg32(2) & kManualReset) != 0, (call.arg32(2) & kInitialSet) != 0);
        });
    }
    add("SetEvent", [p](HleCall& call) { changeEvent(*p, call, &Event::set); });
    add("ResetEvent", [p](HleCall& call) { changeEvent(*p, call, &Event::reset); });
    add("CloseHandle", [p](HleCall& call) { closeHandle(*p, call); });
    // The Ex versions can also return early to run queued APCs. No function here queues any.
    for (const char* name : {"WaitForSingleObject", "WaitForSingleObjectEx"}) {
        add(name, [p](HleCall& call) { wait(*p, call, {call.arg(0)}, false, call.arg32(1)); });
    }
    for (const char* name : {"WaitForMultipleObjects", "WaitForMultipleObjectsEx"}) {
        add(name, [p](HleCall& call) { waitForMultipleObjects(*p, call); });
    }
    add("Sleep", [p](HleCall& call) { sleep(*p, call); });
}

} // namespace macx::os
