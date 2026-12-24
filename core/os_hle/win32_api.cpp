// Clean-room implementations of the kernel32 and ntdll functions minimal homebrew needs, written
// from the public Win32 documentation. xgameruntime.dll has no implementations yet, so its imports
// bind normally and raise UnimplementedSyscallException, with arguments logged, when called.
#include "os_hle/guest_process.hpp"
#include "os_hle/win32_constants.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <new>
#include <optional>
#include <vector>

namespace macx::os {
namespace {

using namespace win32;

constexpr uint64_t kTebLastError = 0x68;

void setLastError(GuestProcess& process, uint32_t error) {
    process.memory().write<uint32_t>(process.teb() + kTebLastError, error);
}

std::optional<Prot> protFromPage(uint32_t page) {
    switch (page) {
    case kPageNoAccess: return Prot::None;
    case kPageReadOnly: return Prot::Read;
    case kPageReadWrite: return Prot::Read | Prot::Write;
    case kPageExecute: return Prot::Exec;
    case kPageExecuteRead: return Prot::Read | Prot::Exec;
    case kPageExecuteReadWrite: return Prot::Read | Prot::Write | Prot::Exec;
    default: return std::nullopt; // Includes PAGE_GUARD and copy-on-write.
    }
}

uint32_t pageFromProt(Prot prot) {
    const bool write = any(prot, Prot::Write);
    if (any(prot, Prot::Exec)) {
        return write                    ? kPageExecuteReadWrite
               : any(prot, Prot::Read) ? kPageExecuteRead
                                        : kPageExecute;
    }
    return write ? kPageReadWrite : any(prot, Prot::Read) ? kPageReadOnly : kPageNoAccess;
}

bool isConsoleOutput(uint64_t handle) {
    return handle == kStdoutHandle || handle == kStderrHandle;
}

std::string readText(GuestMemory& memory, GuestAddr address, uint32_t size) {
    // Copy in chunks so that a bogus length faults instead of allocating gigabytes.
    std::string text;
    while (text.size() < size) {
        const size_t chunk = std::min<size_t>(size - text.size(), 65536);
        const size_t done = text.size();
        text.resize(done + chunk);
        memory.readBytes(address + done, text.data() + done, chunk);
    }
    return text;
}

// --- Console and files ------------------------------------------------------------------------

void getStdHandle(GuestProcess& process, HleCall& call) {
    switch (static_cast<int32_t>(call.arg32(0))) {
    case -10: call.setReturn(kStdinHandle); return;
    case -11: call.setReturn(kStdoutHandle); return;
    case -12: call.setReturn(kStderrHandle); return;
    default:
        setLastError(process, kErrorInvalidHandle);
        call.setReturn(kInvalidHandle);
    }
}

// WriteFile(hFile, lpBuffer, nNumberOfBytesToWrite, lpNumberOfBytesWritten, lpOverlapped) and
// WriteConsoleA(hConsole, lpBuffer, nNumberOfCharsToWrite, lpNumberOfCharsWritten, lpReserved).
void writeOutput(GuestProcess& process, HleCall& call) {
    GuestMemory& memory = call.memory();
    const GuestAddr written = call.arg(3);
    if (call.arg(4) != 0) {
        throw UnimplementedSyscallException("overlapped console output");
    }
    if (!isConsoleOutput(call.arg(0))) {
        setLastError(process, kErrorInvalidHandle);
        call.setReturn(0);
        return;
    }
    const std::string text = readText(memory, call.arg(1), call.arg32(2));
    if (written != 0) {
        memory.write<uint32_t>(written, static_cast<uint32_t>(text.size()));
    }
    process.writeConsole(text);
    call.setReturn(1);
}

// --- Heap -------------------------------------------------------------------------------------

void heapAlloc(GuestProcess& process, HleCall& call) {
    if (call.arg(0) != kProcessHeapHandle) {
        throw UnimplementedSyscallException("HeapAlloc on a heap other than the process heap");
    }
    // HeapAlloc reports failure through its return value only, not GetLastError.
    call.setReturn(process.heap().allocate(call.arg(2), (call.arg32(1) & kHeapZeroMemory) != 0));
}

void heapFree(GuestProcess& process, HleCall& call) {
    const GuestAddr block = call.arg(2);
    if (block != 0 && !process.heap().release(block)) {
        log(LogChannel::Hle, LogLevel::Warning,
            strf("HeapFree of 0x%" PRIx64 ", which is not a live block", block));
        setLastError(process, kErrorInvalidParameter);
        call.setReturn(0);
        return;
    }
    call.setReturn(1);
}

void heapSize(GuestProcess& process, HleCall& call) {
    call.setReturn(process.heap().sizeOf(call.arg(2)).value_or(~uint64_t{0}));
}

// --- Virtual memory ---------------------------------------------------------------------------

// True if [address, address + size) lies in one VirtualAlloc reservation.
bool inReservation(GuestProcess& process, GuestAddr address, uint64_t size) {
    const auto region = process.memory().regionAt(address);
    return region && process.virtualAllocations().contains(region->base) &&
           size <= region->size - (address - region->base);
}

void virtualAlloc(GuestProcess& process, HleCall& call) {
    GuestMemory& memory = process.memory();
    const GuestAddr address = call.arg(0);
    const uint64_t size = call.arg(1);
    const uint32_t type = call.arg32(2);
    const auto prot = protFromPage(call.arg32(3));
    if ((type & ~(kMemCommit | kMemReserve)) != 0) {
        throw UnimplementedSyscallException(strf("VirtualAlloc type 0x%x", type));
    }
    const auto fail = [&](uint32_t error) {
        setLastError(process, error);
        call.setReturn(0);
    };
    if (size == 0 || type == 0 || !prot || size > GuestMemory::kHighestAddress) {
        return fail(kErrorInvalidParameter);
    }

    const Prot initial = (type & kMemCommit) ? *prot : Prot::None;
    if ((type & kMemReserve) != 0 || address == 0) {
        GuestAddr base = address & ~(GuestMemory::kAllocationGranularity - 1);
        if (address == 0) {
            try {
                base = memory.allocate(size, initial, "VirtualAlloc");
            } catch (const std::bad_alloc&) {
                return fail(kErrorNotEnoughMemory);
            }
        } else if (!memory.map(base, size + (address - base), initial, "VirtualAlloc")) {
            return fail(kErrorInvalidAddress);
        }
        process.virtualAllocations().insert(base);
        call.setReturn(base);
        return;
    }
    // Commit within an existing reservation. Its pages are zero until first written.
    const GuestAddr first = address & ~(GuestMemory::kPageSize - 1);
    if (!inReservation(process, first, size + (address - first))) {
        return fail(kErrorInvalidAddress);
    }
    memory.protect(first, size + (address - first), *prot);
    call.setReturn(first);
}

void virtualFree(GuestProcess& process, HleCall& call) {
    const GuestAddr address = call.arg(0);
    const uint64_t size = call.arg(1);
    const uint32_t type = call.arg32(2);
    if (type == kMemDecommit) {
        throw UnimplementedSyscallException("VirtualFree(MEM_DECOMMIT)");
    }
    if (type != kMemRelease || size != 0 || process.virtualAllocations().erase(address) == 0) {
        setLastError(process, type == kMemRelease && size == 0 ? kErrorInvalidAddress
                                                              : kErrorInvalidParameter);
        call.setReturn(0);
        return;
    }
    process.memory().unmap(address);
    call.setReturn(1);
}

void virtualProtect(GuestProcess& process, HleCall& call) {
    GuestMemory& memory = process.memory();
    const GuestAddr address = call.arg(0);
    const GuestAddr oldProtect = call.arg(3);
    const auto prot = protFromPage(call.arg32(2));
    const auto previous = memory.query(address);
    if (!prot || !previous) {
        setLastError(process, !prot ? kErrorInvalidParameter : kErrorInvalidAddress);
        call.setReturn(0);
        return;
    }
    memory.write<uint32_t>(oldProtect, pageFromProt(*previous)); // Required to be valid.
    if (!memory.protect(address, call.arg(1), *prot)) {
        setLastError(process, kErrorInvalidAddress);
        call.setReturn(0);
        return;
    }
    call.setReturn(1);
}

// --- Time -------------------------------------------------------------------------------------

constexpr int64_t kCounterFrequency = 10'000'000; // 100 ns ticks, as on current Windows.

void queryPerformanceCounter(HleCall& call) {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, kCounterFrequency>>;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    call.memory().write<int64_t>(call.arg(0), std::chrono::duration_cast<Ticks>(now).count());
    call.setReturn(1);
}

void getSystemTimeAsFileTime(HleCall& call) {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    constexpr int64_t kUnixEpochAsFileTime = 116'444'736'000'000'000; // From 1601-01-01.
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const int64_t ticks = std::chrono::duration_cast<Ticks>(now).count() + kUnixEpochAsFileTime;
    // FILETIME is only 4-byte aligned; guest accesses have no alignment requirement.
    call.memory().write<int64_t>(call.arg(0), ticks);
}

} // namespace

void registerWin32(GuestProcess& process) {
    HleDispatcher& hle = process.hle();
    GuestProcess* p = &process; // The dispatch table is owned by, and so outlived by, the process.
    const auto kernel32 = [&](const char* name, HleFunction function) {
        hle.add("kernel32.dll", name, std::move(function));
    };

    const auto exitProcess = [p](HleCall& call) {
        p->exit(call.arg32(0));
        call.stop();
    };
    kernel32("ExitProcess", exitProcess);
    hle.add("ntdll.dll", "RtlExitUserProcess", exitProcess);

    kernel32("GetCurrentProcess", [](HleCall& call) { call.setReturn(~uint64_t{0}); });
    kernel32("GetCurrentThread", [](HleCall& call) { call.setReturn(~uint64_t{1}); });
    kernel32("GetCurrentProcessId",
             [](HleCall& call) { call.setReturn(GuestProcess::kProcessId); });
    kernel32("GetCurrentThreadId", [](HleCall& call) { call.setReturn(GuestProcess::kThreadId); });
    kernel32("IsDebuggerPresent", [](HleCall& call) { call.setReturn(0); });
    kernel32("GetLastError", [p](HleCall& call) {
        call.setReturn(call.memory().read<uint32_t>(p->teb() + kTebLastError));
    });
    kernel32("SetLastError", [p](HleCall& call) { setLastError(*p, call.arg32(0)); });
    const auto getModuleHandle = [p](HleCall& call) {
        if (call.arg(0) != 0) {
            throw UnimplementedSyscallException("GetModuleHandle with a module name");
        }
        call.setReturn(p->image().base);
    };
    kernel32("GetModuleHandleA", getModuleHandle);
    kernel32("GetModuleHandleW", getModuleHandle);

    kernel32("GetStdHandle", [p](HleCall& call) { getStdHandle(*p, call); });
    kernel32("WriteFile", [p](HleCall& call) { writeOutput(*p, call); });
    kernel32("WriteConsoleA", [p](HleCall& call) { writeOutput(*p, call); });

    kernel32("GetProcessHeap", [](HleCall& call) { call.setReturn(kProcessHeapHandle); });
    kernel32("HeapAlloc", [p](HleCall& call) { heapAlloc(*p, call); });
    kernel32("HeapFree", [p](HleCall& call) { heapFree(*p, call); });
    kernel32("HeapSize", [p](HleCall& call) { heapSize(*p, call); });
    // On NT, these kernel32 exports forward to ntdll functions with the same signatures.
    hle.add("ntdll.dll", "RtlAllocateHeap", [p](HleCall& call) { heapAlloc(*p, call); });
    hle.add("ntdll.dll", "RtlFreeHeap", [p](HleCall& call) { heapFree(*p, call); });
    hle.add("ntdll.dll", "RtlSizeHeap", [p](HleCall& call) { heapSize(*p, call); });

    kernel32("VirtualAlloc", [p](HleCall& call) { virtualAlloc(*p, call); });
    kernel32("VirtualFree", [p](HleCall& call) { virtualFree(*p, call); });
    kernel32("VirtualProtect", [p](HleCall& call) { virtualProtect(*p, call); });

    kernel32("QueryPerformanceCounter", queryPerformanceCounter);
    kernel32("QueryPerformanceFrequency", [](HleCall& call) {
        call.memory().write<int64_t>(call.arg(0), kCounterFrequency);
        call.setReturn(1);
    });
    kernel32("GetSystemTimeAsFileTime", getSystemTimeAsFileTime);
}

} // namespace macx::os
