#include "os_hle/guest_process.hpp"

#include "common/log.hpp"
#include "os_hle/win32_constants.hpp"

#include <algorithm>
#include <cinttypes>
#include <vector>

namespace macx::os {
namespace {

constexpr Prot kReadWrite = Prot::Read | Prot::Write;

// Field offsets of the x64 TEB, PEB and related structures, from public debugging documentation.
namespace teb {
constexpr uint64_t kStackBase = 0x08;
constexpr uint64_t kStackLimit = 0x10;
constexpr uint64_t kSelf = 0x30;
constexpr uint64_t kProcessId = 0x40;
constexpr uint64_t kThreadId = 0x48;
constexpr uint64_t kTlsPointer = 0x58;
constexpr uint64_t kPeb = 0x60;
constexpr uint64_t kLastError = 0x68;
constexpr uint64_t kDeallocationStack = 0x1478;
constexpr uint64_t kSize = 0x2000;
} // namespace teb
namespace peb {
constexpr uint64_t kImageBase = 0x10;
constexpr uint64_t kLdr = 0x18;
constexpr uint64_t kProcessParameters = 0x20;
constexpr uint64_t kProcessHeap = 0x30;
constexpr uint64_t kNumberOfProcessors = 0xB8;
constexpr uint64_t kOsMajorVersion = 0x118;
constexpr uint64_t kOsMinorVersion = 0x11C;
constexpr uint64_t kOsBuildNumber = 0x120;
constexpr uint64_t kOsPlatformId = 0x124;
} // namespace peb
namespace params { // RTL_USER_PROCESS_PARAMETERS
constexpr uint64_t kMaximumLength = 0x00;
constexpr uint64_t kLength = 0x04;
constexpr uint64_t kFlags = 0x08;
constexpr uint64_t kStandardInput = 0x20;
constexpr uint64_t kStandardOutput = 0x28;
constexpr uint64_t kStandardError = 0x30;
constexpr uint64_t kImagePathName = 0x60;
constexpr uint64_t kCommandLine = 0x70;
constexpr uint64_t kEnvironment = 0x80;
constexpr uint64_t kSize = 0x440;
} // namespace params

// Page offsets of the structures sharing the PEB allocation.
constexpr uint64_t kLdrOffset = 0x1000;
constexpr uint64_t kParamsOffset = 0x2000;
constexpr uint64_t kPebAllocation = 0x10000;
constexpr uint64_t kStringsOffset = kParamsOffset + params::kSize;

constexpr uint64_t kMinStack = 0x10000;
constexpr uint64_t kMaxStack = 0x1000'0000;

} // namespace

GuestProcess::GuestProcess(const BackendFactory& makeBackend)
    : cpu_(makeBackend(memory_)), hle_(memory_), heap_(memory_) {
    registerWin32(*this);
    hle_.attach(*cpu_);
}

void GuestProcess::load(const PeFile& file, const std::string& commandLine) {
    if (image_.base != 0) {
        throw std::logic_error("GuestProcess::load called twice");
    }
    if (file.isDll()) {
        throw PeFormatError("cannot run a DLL as the main image");
    }
    image_ = PeLoader(memory_).load(file, [this](const ImportRef& i) { return hle_.resolve(i); });
    if (image_.entryPoint == 0) {
        throw PeFormatError("the image has no entry point");
    }
    createEnvironment(commandLine.empty() ? "\"" + file.name() + "\"" : commandLine);
    createStaticTls();
}

void GuestProcess::createEnvironment(const std::string& commandLine) {
    // Stack, with an inaccessible guard page below it.
    const uint64_t stackSize =
        std::clamp(image_.stackReserve, kMinStack, kMaxStack) & ~(GuestMemory::kPageSize - 1);
    const GuestAddr stackAllocation =
        memory_.allocate(stackSize + GuestMemory::kPageSize, kReadWrite, "stack");
    const GuestAddr stackLimit = stackAllocation + GuestMemory::kPageSize;
    const GuestAddr stackBase = stackLimit + stackSize;
    memory_.protect(stackAllocation, GuestMemory::kPageSize, Prot::None);

    peb_ = memory_.allocate(kPebAllocation, kReadWrite, "peb");
    teb_ = memory_.allocate(teb::kSize, kReadWrite, "teb");

    memory_.write<uint64_t>(teb_ + teb::kStackBase, stackBase);
    memory_.write<uint64_t>(teb_ + teb::kStackLimit, stackLimit);
    memory_.write<uint64_t>(teb_ + teb::kDeallocationStack, stackAllocation);
    memory_.write<uint64_t>(teb_ + teb::kSelf, teb_);
    memory_.write<uint64_t>(teb_ + teb::kProcessId, kProcessId);
    memory_.write<uint64_t>(teb_ + teb::kThreadId, kThreadId);
    memory_.write<uint64_t>(teb_ + teb::kPeb, peb_);

    memory_.write<uint64_t>(peb_ + peb::kImageBase, image_.base);
    memory_.write<uint64_t>(peb_ + peb::kProcessHeap, win32::kProcessHeapHandle);
    memory_.write<uint32_t>(peb_ + peb::kNumberOfProcessors, 1); // One guest thread, for now.
    memory_.write<uint32_t>(peb_ + peb::kOsMajorVersion, 10);
    memory_.write<uint32_t>(peb_ + peb::kOsMinorVersion, 0);
    memory_.write<uint16_t>(peb_ + peb::kOsBuildNumber, 19041);
    memory_.write<uint32_t>(peb_ + peb::kOsPlatformId, 2); // VER_PLATFORM_WIN32_NT

    // PEB_LDR_DATA with three empty module lists: loaded-module enumeration finds nothing.
    const GuestAddr ldr = peb_ + kLdrOffset;
    memory_.write<uint64_t>(peb_ + peb::kLdr, ldr);
    memory_.write<uint32_t>(ldr, 0x58); // Length
    memory_.write<uint8_t>(ldr + 4, 1); // Initialized
    for (GuestAddr list = 0x10; list <= 0x30; list += 0x10) {
        memory_.write<uint64_t>(ldr + list, ldr + list);     // Flink
        memory_.write<uint64_t>(ldr + list + 8, ldr + list); // Blink
    }

    const GuestAddr parameters = peb_ + kParamsOffset;
    memory_.write<uint64_t>(peb_ + peb::kProcessParameters, parameters);
    memory_.write<uint32_t>(parameters + params::kMaximumLength, params::kSize);
    memory_.write<uint32_t>(parameters + params::kLength, params::kSize);
    memory_.write<uint32_t>(parameters + params::kFlags, 1); // Normalized: pointers, not offsets.
    memory_.write<uint64_t>(parameters + params::kStandardInput, win32::kStdinHandle);
    memory_.write<uint64_t>(parameters + params::kStandardOutput, win32::kStdoutHandle);
    memory_.write<uint64_t>(parameters + params::kStandardError, win32::kStderrHandle);

    GuestAddr strings = peb_ + kStringsOffset;
    const auto writeUnicodeString = [&](uint64_t field, const std::string& text) {
        // Host strings here are ASCII paths and arguments; reject others rather than garble them.
        const uint64_t bytes = (text.size() + 1) * 2;
        if (std::any_of(text.begin(), text.end(), [](char c) { return (c & 0x80) != 0; })) {
            throw UnimplementedSyscallException("non-ASCII image name or command line");
        }
        if (strings + bytes > peb_ + kPebAllocation - 4 || bytes > 0xFFFE) {
            throw std::length_error("command line is too long");
        }
        for (size_t i = 0; i < text.size(); ++i) {
            memory_.write<uint16_t>(strings + i * 2, static_cast<uint16_t>(text[i]));
        }
        memory_.write<uint16_t>(parameters + field, static_cast<uint16_t>(bytes - 2));
        memory_.write<uint16_t>(parameters + field + 2, static_cast<uint16_t>(bytes));
        memory_.write<uint64_t>(parameters + field + 8, strings);
        strings += bytes;
    };
    writeUnicodeString(params::kImagePathName, image_.name);
    writeUnicodeString(params::kCommandLine, commandLine);
    memory_.write<uint64_t>(parameters + params::kEnvironment, strings); // Empty: two zero WCHARs.

    // Returning from the entry point ends the process with its return value, as under Windows.
    hle_.add("macx", "EntryPointReturn", [this](HleCall& call) {
        exit(static_cast<uint32_t>(call.cpu().gpr[cpu::RAX]));
        call.stop();
    });
    // Entry state: 32 bytes of home space above the return address, and RSP + 8 16-byte aligned.
    // The word above it stands in for the return address when EntryPointReturn is dispatched.
    const GuestAddr rsp = stackBase - 0x48;
    memory_.write<uint64_t>(rsp, hle_.resolve("macx", "EntryPointReturn"));
    state_.gpr[cpu::RSP] = rsp;
    state_.gpr[cpu::RCX] = peb_;
    state_.rip = image_.entryPoint;
    state_.gsBase = teb_;

    log(LogChannel::Hle, LogLevel::Info,
        strf("TEB 0x%" PRIx64 ", PEB 0x%" PRIx64 ", stack 0x%" PRIx64 "-0x%" PRIx64, teb_, peb_,
             stackLimit, stackBase));
}

cpu::StopInfo GuestProcess::run(uint64_t maxInstructions) {
    uint64_t executed = 0;
    for (;;) {
        cpu::StopInfo stop = runSlice(maxInstructions - executed);
        executed += stop.instructions;
        if (stop.reason != cpu::StopReason::Blocked) {
            stop.instructions = executed;
            return stop;
        }
    }
}

void GuestProcess::block(HleCall& call, uint64_t epoch,
                         std::optional<std::chrono::steady_clock::time_point> deadline) {
    // Short enough for the debugger's pause to feel immediate.
    constexpr std::chrono::milliseconds kLongest{10};
    const auto soon = std::chrono::steady_clock::now() + kLongest;
    wakeup_->wait(epoch, deadline ? std::min(*deadline, soon) : soon);
    call.retryLater();
}

void GuestProcess::setLastError(uint32_t error) {
    memory_.write<uint32_t>(teb_ + teb::kLastError, error);
}

void GuestProcess::createStaticTls() {
    if (!image_.tls) {
        return;
    }
    const pe::TlsDirectory64& tls = *image_.tls;
    if (tls.AddressOfCallBacks != 0 && memory_.read<uint64_t>(tls.AddressOfCallBacks) != 0) {
        throw UnimplementedSyscallException("TLS callbacks before the entry point");
    }
    if (tls.EndAddressOfRawData < tls.StartAddressOfRawData ||
        tls.EndAddressOfRawData - tls.StartAddressOfRawData > image_.size) {
        throw PeFormatError("corrupt TLS directory");
    }
    // Block layout: the slot array (only index 0 is used), then the data at a 16-byte boundary.
    const uint64_t templateSize = tls.EndAddressOfRawData - tls.StartAddressOfRawData;
    const GuestAddr block = memory_.allocate(
        GuestMemory::kPageSize + templateSize + tls.SizeOfZeroFill, kReadWrite, "static-tls");
    const GuestAddr data = block + GuestMemory::kPageSize;
    std::vector<uint8_t> bytes(static_cast<size_t>(templateSize));
    memory_.readBytes(tls.StartAddressOfRawData, bytes.data(), bytes.size());
    memory_.writeBytes(data, bytes.data(), bytes.size());
    memory_.write<uint64_t>(block, data);
    memory_.write<uint64_t>(teb_ + teb::kTlsPointer, block);
    memory_.write<uint32_t>(tls.AddressOfIndex, 0);
}

} // namespace macx::os
